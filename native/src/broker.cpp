#include "xenon/broker.hpp"
#include "xenon/developer_trace.hpp"
#include "xenon/file_chooser.hpp"
#include "xenon/local_security.hpp"
#include "xenon/operation_journal.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace xenon {
namespace {
std::string identifier(const char* prefix) { return std::string(prefix) + local_security::random_hex(16); }
std::string field(const Json& value, const char* key) {
  auto it = value.find(key); return it != value.end() && it->is_string() ? it->get<std::string>() : std::string{};
}
using Delivery = std::pair<Reply, Json>;
void deliver(std::vector<Delivery> items) { for (auto& [reply, value] : items) if (reply) { try { reply(std::move(value)); } catch (...) {} } }
const std::set<std::string> read_commands{"page.observe", "page.screenshot", "page.inspect", "files.downloads", "auth.accounts"};
bool valid_handle(const Json& value) {
  if (!value.is_string()) return false;
  const auto& id = value.get_ref<const std::string&>();
  return !id.empty() && id.size() <= 256 && std::all_of(id.begin(), id.end(), [](unsigned char ch) { return ch > 32 && ch != 127; });
}
double elapsed_ms(std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point end) {
  return std::chrono::duration<double, std::milli>(end - start).count();
}
const std::set<std::string> write_commands{"tabs.close", "page.navigate", "page.back", "page.forward", "page.reload", "page.click", "page.fill", "page.type", "page.select", "page.check", "page.key", "page.scroll", "page.drag", "page.hover", "page.batch", "page.dialog", "files.upload", "auth.login"};
const std::set<std::string> target_commands{"page.click", "page.fill", "page.type", "page.select", "page.check", "page.key", "page.scroll", "page.drag", "page.hover", "page.batch", "files.upload", "auth.login"};
bool valid_batch_key(const Json& value) {
  if (!value.is_string()) return false;
  const auto& key = value.get_ref<const std::string&>();
  return !key.empty() && key.size() <= 80 && std::all_of(key.begin(), key.end(), [](unsigned char ch) { return ch > 32 && ch != 127; });
}
bool valid_observe_role(const Json& value) {
  if (!value.is_string()) return false;
  const auto& role = value.get_ref<const std::string&>();
  return !role.empty() && role.size() <= 64 && std::all_of(role.begin(), role.end(), [](unsigned char ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
  });
}
const std::set<std::string> observe_after_commands{
  "page.click", "page.hover", "page.fill", "page.type", "page.select",
  "page.check", "page.key", "page.scroll", "page.drag", "page.batch"
};
bool valid_observe_after(const Json& params) {
  const auto found = params.find("observeAfter");
  if (found == params.end()) return true;
  if (!found->is_object()) return false;
  static const std::set<std::string> allowed_keys{
    "maxNodes", "query", "roles", "interactiveOnly", "compact", "sinceObservationId", "settleMs"
  };
  for (const auto& [key, value] : found->items()) {
    if (!allowed_keys.contains(key)) return false;
    if (key == "maxNodes") {
      if (!value.is_number_integer()) return false;
      const auto n = value.get<int64_t>();
      if (n < 20 || n > 1000) return false;
    } else if (key == "query") {
      if (!value.is_string() || value.get_ref<const std::string&>().size() > 500) return false;
    } else if (key == "roles") {
      if (!value.is_array() || value.empty() || value.size() > 32) return false;
      for (const auto& role : value) if (!valid_observe_role(role)) return false;
    } else if (key == "interactiveOnly" || key == "compact") {
      if (!value.is_boolean()) return false;
    } else if (key == "sinceObservationId") {
      if (!valid_handle(value)) return false;
    } else if (key == "settleMs") {
      if (!value.is_number_integer()) return false;
      const auto ms = value.get<int64_t>();
      if (ms < 0 || ms > 2000) return false;
    }
  }
  return true;
}
std::string operation_key(const std::string& client, const std::string& session, const std::string& operation_id) {
  return std::to_string(client.size()) + ":" + client + "/" +
         std::to_string(session.size()) + ":" + session + "/" + operation_id;
}
// Validate the entire bounded plan before admitting any effects. Nested steps
// cannot override scope, authority, observations or the recovery operation ID.
bool valid_batch(const Json& params) {
  const auto steps = params.find("steps");
  if (steps == params.end() || !steps->is_array() || steps->empty() || steps->size() > 16) return false;
  size_t bytes{};
  for (const auto& step : *steps) {
    if (!step.is_object()) return false;
    bytes += step.dump().size(); if (bytes > 65536) return false;
    const auto action = field(step, "action");
    if (action == "key") {
      if (step.size() != 2 || !step.contains("key") || !valid_batch_key(step["key"])) return false;
      continue;
    }
    if (action == "scroll") {
      const auto dir = step.find("direction");
      if (dir == step.end() || !dir->is_string()) return false;
      const auto& d = dir->get_ref<const std::string&>();
      if (d != "up" && d != "down" && d != "left" && d != "right") return false;
      std::set<std::string> keys{"action", "direction"};
      if (const auto amt = step.find("amount"); amt != step.end()) {
        if (!amt->is_number_integer()) return false;
        const auto n = amt->get<int64_t>();
        if (n < 1 || n > 10000) return false;
        keys.insert("amount");
      }
      if (step.size() != keys.size()) return false;
      for (const auto& [key, value] : step.items()) if (!keys.contains(key)) return false;
      continue;
    }
    if (!step.contains("elementRef") || !valid_handle(step["elementRef"])) return false;
    std::set<std::string> keys{"action", "elementRef"};
    if (action == "fill") {
      keys.insert("text"); const auto text = step.find("text");
      if (text == step.end() || !text->is_string() || text->get_ref<const std::string&>().size() > 65536) return false;
    } else if (action == "select") {
      keys.insert("values"); const auto values = step.find("values");
      if (values == step.end() || !values->is_array() || values->empty() || values->size() > 100) return false;
      for (const auto& value : *values) if (!value.is_string() || value.get_ref<const std::string&>().size() > 10000) return false;
    } else if (action == "check") {
      keys.insert("checked"); if (!step.contains("checked") || !step["checked"].is_boolean()) return false;
    } else if (action != "click" && action != "hover") return false;
    if (step.size() != keys.size()) return false;
    for (const auto& [key, value] : step.items()) if (!keys.contains(key)) return false;
  }
  return true;
}
// An agent's note to the person asking for help: one line of at most 200
// characters. Controls, separators and invisible formatting are refused so
// the note cannot disguise itself as Xenon's own text.
bool valid_attention_reason(const std::string& text) {
  if (text.empty() || text.size() > 800) return false;
  size_t count{}; bool visible{};
  for (size_t index = 0; index < text.size();) {
    const auto lead = static_cast<unsigned char>(text[index]);
    const size_t length = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xe ? 3 : (lead >> 3) == 0x1e ? 4 : 0;
    if (!length || index + length > text.size()) return false;
    uint32_t point = length == 1 ? lead : length == 2 ? lead & 0x1fU : length == 3 ? lead & 0x0fU : lead & 0x07U;
    for (size_t next = 1; next < length; ++next) {
      const auto byte = static_cast<unsigned char>(text[index + next]);
      if ((byte & 0xc0) != 0x80) return false;
      point = (point << 6) | (byte & 0x3fU);
    }
    if ((length == 2 && point < 0x80) || (length == 3 && point < 0x800) || (length == 4 && (point < 0x10000 || point > 0x10ffff)) || (point >= 0xd800 && point <= 0xdfff)) return false;
    if (point < 0x20 || (point >= 0x7f && point <= 0x9f) || point == 0x61c || point == 0x180e || point == 0x200b || point == 0x200e || point == 0x200f ||
        (point >= 0x2028 && point <= 0x202e) || (point >= 0x2060 && point <= 0x206f) || point == 0xfeff || (point >= 0xe0000 && point <= 0xe007f)) return false;
    if (point != ' ') visible = true;
    index += length;
    if (++count > 200) return false;
  }
  return visible;
}
bool safe_web_url(const std::string& url) {
  if (url.size() > 16384 || url.find_first_of("\r\n\t\\") != std::string::npos) return false;
  if (url == "about:blank") return true;
  auto offset = url.rfind("https://", 0) == 0 ? 8U : (url.rfind("http://", 0) == 0 ? 7U : 0U);
  if (!offset) return false;
  auto authority = url.substr(offset, url.find_first_of("/?#", offset) - offset);
  return !authority.empty() && authority.find('@') == std::string::npos;
}
bool exact_https_origin(const std::string& origin) {
  if (origin.rfind("https://", 0) != 0 || !safe_web_url(origin)) return false;
  return origin.find_first_of("/?#", 8) == std::string::npos;
}
Json removed_workspace_result(const Json& value) {
  Json filtered;
  if (value.value("ok", false)) {
    const auto status = field(value.value("result", Json::object()), "status");
    filtered = success({{"status", status == "stopped" || status == "outcome_unknown" ? status : "completed"}, {"resultWithheld", true}});
  }
  else {
    const auto error = value.find("error");
    auto code = error != value.end() && error->is_object() ? field(*error, "code") : std::string{};
    filtered = failure(code.empty() ? "OUTCOME_UNKNOWN" : code, "Operation ended in a removed workspace; page details are withheld. Inspect its recorded dispatch and outcome status before deciding what to do.");
  }
  for (const auto* key : {"operationId", "dispatchStatus"}) if (value.contains(key)) filtered[key] = value[key];
  return filtered;
}
}

struct Broker::Impl : std::enable_shared_from_this<Broker::Impl> {
  DeveloperTrace developer_trace;
  struct Client { std::string name, token_hash; ClientPolicy policy; uint64_t policy_epoch{1}; };
  struct AccountGrant { std::string client, workspace, account, origin; };
  struct Pairing { std::string name, connection; Reply reply; };
  struct Workspace {
    std::set<std::string> clients; bool ready{}, private_mode{};
    bool removing{}, removal_active{}, removal_retry{};
    size_t pending_creates{};
    std::string removal_error;
    std::vector<Reply> removal_waiters;
    std::string display_name, creator;
    std::map<std::string,WorkspaceAccess> access;
    // Native setting for every client here. Off keeps agents from closing tabs,
    // so results meant for the person stay open after the agent finishes.
    bool agents_close_tabs{true};
  };
  struct Worker {
    std::string client, connection, workspace, name;
    bool connected{true}, retiring{};
    uint64_t attachment{1}, inactive_order{};
    size_t callbacks{};
  };
  struct Observation { std::string id; uint64_t generation{}, human_epoch{}; };
  struct Command { std::string operation, session, method; uint64_t generation{}, attachment{}, human_epoch{}; Json params; std::string document; };
  // An owner's request for the person to look at its tab. It lapses when that
  // ownership, the worker's attachment or its interaction permission ends. A
  // persisting request instead outlives its worker retiring, disconnecting or
  // releasing the tab, and ends when anyone else takes control, the client
  // loses interaction permission or the person dismisses it.
  // `seen` is set natively once the person was present with the tab in front.
  struct Attention { std::string session, client, reason, kind{"help"}; uint64_t generation{}, attachment{}, sequence{}; bool seen{}, persist{}; };
  struct PendingChooser {
    std::string chooser_id, mode, owner_session;
    uint64_t generation{};
    Json accept_filters = Json::array();
  };
  struct Tab {
    std::string workspace, owner, document, group;
    uint64_t generation{1}, state_epoch{}, human_epoch{}, human_help_resolved_epoch{}; bool frozen{}, human_busy{}, human_help_hold{}, protected_auth{}, closing{}, passkey_refused{};
    std::optional<int64_t> human_pause_until;
    std::optional<std::string> pending_owner;
    std::optional<Attention> attention;
    std::optional<PendingChooser> pending_chooser;
    std::string active, dialog_active;
    std::vector<std::string> spawned_tabs;
    bool active_post_observe{};
    Json active_post_observe_result;
    uint64_t active_post_observe_policy_epoch{};
    std::deque<Command> queue;
    std::map<std::string, Observation> observations;
  };
  struct ReadyWaiter {
    std::string tab_id, client, workspace, session, connection;
    uint64_t attachment{}, policy_epoch{};
    bool wait_for_help{};
    std::chrono::steady_clock::time_point deadline;
    Reply reply;
  };
  struct Operation : journal::Record {
    std::string method, signature;
    Json result;
    std::vector<Reply> waiters;
    std::chrono::steady_clock::time_point queued_at{std::chrono::steady_clock::now()};
    std::optional<std::chrono::steady_clock::time_point> started_at;
  };
  BrowserEngine& engine;
  std::filesystem::path root;
  mutable std::mutex mutex;
  bool stopping{}, locked{};
  std::map<std::string, Client> clients;
  // Failed durable revocations remain selectable in native UI for retry, while
  // the client and all grants are already absent from live authorization state.
  std::map<std::string, std::string> pending_revocations;
  std::map<std::string, std::string> connections;
  std::map<std::string, Pairing> pairings;
  std::map<std::string, Workspace> workspaces;
  std::set<std::string> removed_workspaces;
  bool removal_check_queued{};
  // Native human closes wait for accepted finite input on their tabs, then
  // reach the engine once. They never cross an MCP method boundary.
  struct CloseRequest { std::set<std::string> tabs; Reply reply; bool active{}; };
  std::vector<std::shared_ptr<CloseRequest>> close_requests;
  std::map<std::string, Worker> workers;
  std::map<std::string, Tab> tabs;
  std::map<std::string, Operation> operations;
  std::vector<AccountGrant> account_grants;
  // Map iterators survive insertion. Eviction removes the iterator first.
  std::deque<decltype(operations)::iterator> operation_order;
  bool completion_save_queued{};
  std::deque<Json> recent_activity;
  uint64_t activity_sequence{};
  std::mutex io_mutex;
  std::condition_variable io_condition;
  std::deque<std::function<void()>> io_jobs;
  bool io_stopped{};
  std::thread io_thread;
  journal::Store recovery;
  journal::Changes changed;
  std::string journal_id;
  int64_t next_sequence{};
  uint64_t snapshot_revision{};
  uint64_t inactive_order{};
  // Distinguishes each new help request, so native UI notifies once per request.
  uint64_t attention_sequence{};
  const Limits limits;
  std::function<void()> ui_state_callback;
  ConnectionEventSink connection_event_sink;
  std::map<std::string, Json> last_pushed_activity;
  std::vector<ReadyWaiter> ready_waiters;
  std::vector<std::string> pending_chooser_cancels;
  std::condition_variable ready_condition;
  bool ready_stopped{};
  std::thread ready_thread;
  AccountDirectory account_directory;
  struct UiChange {
    Impl* self;
    ~UiChange() { try { self->notify_ui(); } catch(...) {} }
  };
  void cancel_chooser_locked(const std::string& tab_id, Tab& tab) {
    if (!tab.pending_chooser) return;
    tab.pending_chooser.reset();
    pending_chooser_cancels.push_back(tab_id);
  }
  Json activity_tabs_locked(const std::string& client) const {
    Json result = Json::array();
    for (const auto& [id, tab] : tabs) {
      const auto owner = workers.find(tab.owner);
      if (owner != workers.end() && owner->second.client == client && owner->second.connected && !owner->second.retiring && granted(client, tab.workspace))
        result.push_back(tab_json(id, tab, tab.owner));
    }
    return result;
  }
  bool ready_satisfied_locked(const Tab& tab, bool wait_for_help) const {
    if (human_paused_locked(tab)) return false;
    if (wait_for_help && attention_active_locked(tab) && tab.attention->kind == "help") return false;
    return true;
  }
  void check_ready_waiters_locked(std::vector<Delivery>& output, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
    for (auto it = ready_waiters.begin(); it != ready_waiters.end();) {
      auto& w = *it;
      Json reply_value;
      if (stopping) reply_value = failure("STOPPED", "Browser control is stopped");
      else if (!clients.contains(w.client) || !granted(w.client, w.workspace)) reply_value = failure("ACCESS_REVOKED", "Workspace access was revoked while waiting");
      else if (clients.at(w.client).policy_epoch != w.policy_epoch) reply_value = failure("PERMISSION_CHANGED", "Native permissions changed while waiting");
      else if (!worker_active_locked(w.session, w.client, w.connection, w.attachment)) reply_value = stale_worker_locked(w.session);
      else {
        auto tab = tabs.find(w.tab_id);
        if (tab == tabs.end() || tab->second.workspace != w.workspace) reply_value = failure("TAB_CLOSED", "Tab closed while waiting");
        else if (ready_satisfied_locked(tab->second, w.wait_for_help)) reply_value = success({{"status", "ready"}, {"control", tab_json(w.tab_id, tab->second, w.session)}});
        else if (now >= w.deadline) reply_value = success({{"status", "timeout"}, {"control", tab_json(w.tab_id, tab->second, w.session)}});
      }
      if (!reply_value.is_null()) {
        output.emplace_back(std::move(w.reply), std::move(reply_value));
        it = ready_waiters.erase(it);
      } else {
        ++it;
      }
    }
  }
  void notify_ui() {
    std::function<void()> callback;
    ConnectionEventSink sink;
    std::vector<std::pair<std::string, Json>> pushes;
    std::vector<Delivery> ready_deliveries;
    std::vector<std::string> chooser_cancels;
    {
      std::lock_guard lock(mutex);
      check_ready_waiters_locked(ready_deliveries);
      chooser_cancels = std::move(pending_chooser_cancels);
      pending_chooser_cancels.clear();
      callback = ui_state_callback;
      sink = connection_event_sink;
      if (sink) {
        for (auto it = last_pushed_activity.begin(); it != last_pushed_activity.end();) {
          if (!connections.contains(it->first)) it = last_pushed_activity.erase(it);
          else ++it;
        }
        for (const auto& [conn_id, client] : connections) {
          if (!clients.contains(client)) continue;
          auto tabs_snapshot = activity_tabs_locked(client);
          auto prev = last_pushed_activity.find(conn_id);
          if (prev == last_pushed_activity.end() || prev->second != tabs_snapshot) {
            last_pushed_activity[conn_id] = tabs_snapshot;
            pushes.emplace_back(conn_id, Json{{"event", "control.activity"}, {"tabs", std::move(tabs_snapshot)}});
          }
        }
      }
    }
    if (!chooser_cancels.empty()) {
      std::set<std::string> seen;
      for (const auto& id : chooser_cancels) {
        if (seen.insert(id).second) execute_safe("files.chooser_cancel", {{"tabId", id}}, [](Json) {});
      }
    }
    deliver(std::move(ready_deliveries));
    if (sink) {
      for (auto& [conn_id, payload] : pushes) {
        try { sink(conn_id, std::move(payload)); } catch (...) {}
      }
    }
    if (callback) callback();
  }
  static constexpr size_t disconnected_cache = 256, max_retained_workers = 1024, max_tabs = 64, max_queue = 16, max_worker_pending = 32, max_journal = journal::capacity, max_ready_waiters = 64;

  Impl(BrowserEngine& target, std::filesystem::path directory, Limits configured) : engine(target), root(std::move(directory)), limits(configured) {
    if(limits.max_connected_workers<1 || limits.max_connected_workers>256)throw std::invalid_argument("Concurrent worker limit must be from 1 through 256");
    std::filesystem::create_directories(root);
    local_security::restrict_path(root);
    const auto path = root / "broker-state.json";
    bool migrate = true;
    bool prune = false;
    const bool existing = std::filesystem::exists(path);
    if (existing) {
      local_security::restrict_path(path);
      std::ifstream file(path); Json saved; file >> saved;
      const auto state_version=saved.value("version",0);
      if (state_version < 1 || state_version > 3) throw std::runtime_error("Unsupported broker state version");
      migrate = state_version < 3;
      if (!migrate) {
        journal_id = field(saved, "journalId");
        recovery.open(root, false);
        saved["operations"] = recovery.read(journal_id);
      }
      for (auto& entry : saved.value("clients", Json::array())) {
        auto id = field(entry, "id"), hash = field(entry, "tokenHash");
        if (!id.empty() && hash.size() == 64) {
          auto policy=state_version==1?ClientPolicy::legacy(limits.max_connected_workers):ClientPolicy::read(entry.value("policy",Json::object()));
          if(!policy.valid())throw std::runtime_error("Invalid saved client policy");
          clients.emplace(id, Client{field(entry, "name"), hash,policy});
        }
      }
      for (auto& entry : saved.value("removedWorkspaces", Json::array()))
        if (entry.is_string() && !entry.get<std::string>().empty() && entry != "native-default") removed_workspaces.insert(entry.get<std::string>());
      for (auto& entry : saved.value("workspaces", Json::array())) {
        auto id = field(entry, "id"); if (id.empty() || removed_workspaces.contains(id)) continue;
        Workspace workspace;
        workspace.display_name=field(entry,"displayName");workspace.creator=field(entry,"createdByClientId");
        if(workspace.display_name.empty())workspace.display_name=id=="native-default"?"Personal":"Workspace";
        // Workspaces saved before this setting existed keep allowing closes.
        workspace.agents_close_tabs=entry.value("agentsCanCloseTabs",true);
        for (auto& client : entry.value("clients", Json::array())) if (client.is_string() && clients.contains(client.get<std::string>())) workspace.clients.insert(client.get<std::string>());
        for(const auto& client:workspace.clients)workspace.access[client]=state_version==1?WorkspaceAccess::legacy():WorkspaceAccess::read(entry.value("access",Json::object()).value(client,Json::object()));
        workspaces.emplace(id, std::move(workspace));
      }
      for (auto& entry : saved.value("accountGrants", Json::array())) {
        AccountGrant grant{field(entry, "clientId"), field(entry, "workspaceId"), field(entry, "accountId"), field(entry, "origin")};
        if (clients.contains(grant.client) && (grant.workspace.empty()||granted(grant.client, grant.workspace)) && !grant.account.empty() && exact_https_origin(grant.origin)) account_grants.push_back(std::move(grant));
      }
      for (auto& entry : saved.value("operations", Json::array())) {
        auto id = field(entry, "operationId"), client = field(entry, "clientId"), session = field(entry, "agentSessionId");
        if (id.empty() || !clients.contains(client) || operations.size() >= max_journal) { prune = true; continue; }
        Operation operation; operation.public_id = id; operation.client = client; operation.session = session;
        operation.sequence = migrate ? ++next_sequence : entry.at("sequence").get<int64_t>();
        next_sequence = operation.sequence;
        operation.tab = field(entry, "tabId"); operation.workspace = field(entry, "workspaceId");
        operation.state = field(entry, "state"); operation.dispatched = entry.value("dispatched", true);
        const bool terminal = operation.state == "completed" || operation.state == "failed" || operation.state == "cancelled";
        if (!terminal) { operation.state = "outcome_unknown"; operation.dispatched = true; }
        operation.result = failure(terminal ? "RESULT_NOT_RETAINED" : "OUTCOME_UNKNOWN", terminal ? "Operation metadata survived restart; page results are not retained and the operation will not be replayed" : "Browser restarted after accepting this operation; inspect the page before deciding what to do");
        operation.result["operationId"] = id; operation.result["dispatchStatus"] = operation.dispatched ? "dispatched" : "not_dispatched";
        auto key = operation_key(client, session, id);
        if (auto [it, inserted] = operations.emplace(key, std::move(operation)); inserted) operation_order.push_back(it);
        else prune = true;
      }
    }
    if (migrate || prune) {
      if (migrate) {
        recovery.open(root, true);
        journal_id = local_security::random_hex(16);
      }
      journal::Changes imported;
      for (auto it : operation_order) imported.emplace(it->second.sequence, it->second);
      recovery.commit(imported, 1, journal_id);
      if (migrate && existing) persist_locked();
    }
    io_thread = std::thread([this] {
      while (true) {
        std::function<void()> job;
        { std::unique_lock lock(io_mutex); io_condition.wait(lock, [&] { return io_stopped || !io_jobs.empty(); }); if (io_jobs.empty() && io_stopped) return; job = std::move(io_jobs.front()); io_jobs.pop_front(); }
        try { job(); } catch (...) { /* Individual jobs report conservative failure. */ }
      }
    });
    ready_thread = std::thread([this] {
      while (true) {
        std::vector<Delivery> output;
        {
          std::unique_lock lock(mutex);
          if (ready_stopped) return;
          if (ready_waiters.empty()) {
            ready_condition.wait(lock, [&] { return ready_stopped || !ready_waiters.empty(); });
            if (ready_stopped) return;
          } else {
            auto earliest = ready_waiters.front().deadline;
            for (const auto& w : ready_waiters) if (w.deadline < earliest) earliest = w.deadline;
            ready_condition.wait_until(lock, earliest);
            if (ready_stopped) return;
          }
          check_ready_waiters_locked(output);
        }
        deliver(std::move(output));
      }
    });
  }
  ~Impl() { shutdown_io(); }
  void shutdown_io() {
    { std::lock_guard lock(mutex); ready_stopped = true; } ready_condition.notify_all();
    if (ready_thread.joinable()) { if (ready_thread.get_id() == std::this_thread::get_id()) ready_thread.detach(); else ready_thread.join(); }
    { std::lock_guard lock(io_mutex); io_stopped = true; } io_condition.notify_all();
    if (io_thread.joinable()) { if (io_thread.get_id() == std::this_thread::get_id()) io_thread.detach(); else io_thread.join(); }
  }
  bool post_io(std::function<void()> job) {
    { std::lock_guard lock(io_mutex); if (io_stopped) return false; io_jobs.push_back(std::move(job)); } io_condition.notify_one(); return true;
  }
  void mark_changed(const Operation& op) {
    changed.insert_or_assign(op.sequence, static_cast<const journal::Record&>(op));
  }
  // Only the serial I/O worker flushes changes. Newer completion states and
  // evictions can arrive during COMMIT and must never be cleared by an older save.
  void flush_journal() {
    journal::Changes batch;
    int64_t oldest{};
    {
      std::lock_guard lock(mutex);
      if (changed.empty()) return;
      oldest = operation_order.front()->second.sequence;
      batch = changed;
    }
    recovery.commit(batch, oldest);
    std::lock_guard lock(mutex);
    for (const auto& [seq, saved] : batch) {
      auto it = changed.find(seq);
      if (it != changed.end() && it->second.state == saved.state && it->second.dispatched == saved.dispatched)
        changed.erase(it);
    }
  }
  void persist_async() {
    // Called with mutex held. One queued job covers all intervening completions.
    if (completion_save_queued) return;
    std::weak_ptr<Impl> weak = shared_from_this();
    completion_save_queued = post_io([weak] { if (auto self = weak.lock()) {
      { std::lock_guard lock(self->mutex); self->completion_save_queued = false; }
      self->flush_journal();
    } });
  }
  void persist_locked() {
    Json saved{{"version", 3}, {"journalId", journal_id}, {"clients", Json::array()}, {"workspaces", Json::array()}, {"accountGrants", Json::array()}};
    saved["revision"] = ++snapshot_revision;
    saved["removedWorkspaces"] = removed_workspaces;
    for (auto& [id, value] : clients) saved["clients"].push_back({{"id", id}, {"name", value.name}, {"tokenHash", value.token_hash},{"policy",value.policy.json()}});
    for (auto& [id, value] : workspaces) if (!value.private_mode && !removed_workspaces.contains(id)) {
      Json access=Json::object();for(const auto& [client,grant]:value.access)access[client]=grant.json();
      saved["workspaces"].push_back({{"id", id}, {"clients", value.clients},{"displayName",value.display_name},{"createdByClientId",value.creator},{"access",access},{"agentsCanCloseTabs",value.agents_close_tabs}});
    }
    for (auto& grant : account_grants) if (grant.workspace.empty()||(workspaces.contains(grant.workspace) && !removed_workspaces.contains(grant.workspace) && !workspaces.at(grant.workspace).private_mode)) saved["accountGrants"].push_back({{"clientId", grant.client}, {"workspaceId", grant.workspace}, {"accountId", grant.account}, {"origin", grant.origin}});
    auto temporary = root / "broker-state.tmp", destination = root / "broker-state.json";
    { std::ofstream file(temporary, std::ios::binary | std::ios::trunc); file << saved.dump(2); file.flush(); if (!file) throw std::runtime_error("Cannot persist client grants"); }
    local_security::restrict_path(temporary);
#ifdef _WIN32
    HANDLE durable_file = CreateFileW(temporary.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (durable_file == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot flush recovery record");
    const bool flushed = FlushFileBuffers(durable_file) != FALSE; CloseHandle(durable_file);
    if (!flushed) throw std::runtime_error("Cannot flush recovery record");
    if (!MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) throw std::runtime_error("Cannot persist client grants");
#else
    std::filesystem::rename(temporary, destination);
#endif
  }
  bool granted(const std::string& client, const std::string& workspace) const {
    auto it = workspaces.find(workspace); return it != workspaces.end() && !removed_workspaces.contains(workspace) && it->second.clients.contains(client);
  }
  WorkspaceAccess workspace_access(const std::string& client,const std::string& workspace) const {
    if(!granted(client,workspace))return {};
    const auto& grants=workspaces.at(workspace).access;auto found=grants.find(client);
    return found==grants.end()?WorkspaceAccess{}:found->second;
  }
  Capabilities effective(const std::string& client,const std::string& workspace) const {
    auto found=clients.find(client);if(found==clients.end())return {};
    return found->second.policy.capabilities.intersect(workspace_access(client,workspace).capabilities);
  }
  bool allowed(const std::string& client,const std::string& workspace,const std::string& method) const {
    if(!clients.contains(client)||!granted(client,workspace))return false;
    const auto caps=effective(client,workspace);
    if((write_commands.contains(method)||method=="tabs.create"||method=="control.acquire"||method=="control.handoff"||method=="attention.request")&&!caps.interaction)return false;
    if((method=="files.upload"||method=="files.folders"||method=="files.list")&&!caps.uploads)return false;
    if(method=="files.downloads"&&!caps.downloads)return false;
    if((method=="auth.login"||method=="auth.accounts")&&!caps.saved_accounts)return false;
    return true;
  }
  std::string account_origin(const std::string& client,const std::string& workspace,const std::string& account) const {
    if(!effective(client,workspace).saved_accounts)return {};
    const auto access=workspace_access(client,workspace);
    if(access.restrict_accounts&&!access.account_ids.contains(account))return {};
    for(const auto& grant:account_grants)if(grant.client==client&&grant.account==account&&
      (grant.workspace==workspace||(grant.workspace.empty()&&access.inherit_accounts)))return grant.origin;
    // A Default-group grant covers each account the vault currently marks
    // Default, at the origin the vault stores for it. Sensitive, removed or
    // unavailable accounts fall through to denial.
    const bool group=access.default_accounts||(access.inherit_accounts&&clients.at(client).policy.default_accounts);
    if(!group||!account_directory||account.empty())return {};
    std::optional<AccountMetadata> metadata;
    try{metadata=account_directory(account);}catch(...){return {};}
    if(!metadata||metadata->group!=AccountGroup::default_group||!exact_https_origin(metadata->origin))return {};
    return metadata->origin;
  }
  size_t client_workers(const std::string& client) const {
    return static_cast<size_t>(std::count_if(workers.begin(),workers.end(),[&](const auto& entry){return entry.second.client==client&&entry.second.connected&&!entry.second.retiring;}));
  }
  size_t client_workspaces(const std::string& client) const {
    return static_cast<size_t>(std::count_if(workspaces.begin(),workspaces.end(),[&](const auto& entry){return entry.second.creator==client&&!removed_workspaces.contains(entry.first);}));
  }
  void invalidate_policy_locked(const std::string& client,std::vector<Delivery>& output) {
    if(auto found=clients.find(client);found!=clients.end())++found->second.policy_epoch;
    for(auto& [id,tab]:tabs){
      ++tab.state_epoch;
      for(const auto& [session,worker]:workers)if(worker.client==client)tab.observations.erase(session);
      for(auto item=tab.queue.begin();item!=tab.queue.end();) {
        auto worker=workers.find(item->session);
        if(worker!=workers.end()&&worker->second.client==client){finish_locked(item->operation,failure("PERMISSION_CHANGED","Native permissions changed before dispatch"),output,"cancelled");item=tab.queue.erase(item);}else ++item;
      }
    }
    std::set<std::string> groups;
    for(auto& [id,tab]:tabs)if(auto worker=workers.find(tab.owner);worker!=workers.end()&&worker->second.client==client) {
      if(!effective(client,tab.workspace).uploads) cancel_chooser_locked(id,tab);
      if(!effective(client,tab.workspace).interaction&&groups.insert(tab.group).second)
        begin_transfer_locked(tab,"",output,"PERMISSION_CHANGED");
    }
    // Losing interaction permission ends this client's requests, including
    // persisting ones its workers left behind; restoring it does not revive them.
    for(auto& [id,tab]:tabs)if(tab.attention&&tab.attention->client==client&&!effective(client,tab.workspace).interaction)tab.attention.reset();
  }
  size_t connected_workers_locked() const {
    return static_cast<size_t>(std::count_if(workers.begin(),workers.end(),[](const auto& entry){return entry.second.connected && !entry.second.retiring;}));
  }
  Json worker_limits_locked() const { return {{"connectedWorkers",limits.max_connected_workers},{"disconnectedCache",disconnected_cache},{"totalRetainedWorkers",max_retained_workers}}; }
  Json worker_json(const std::string& id,const Worker& worker) const {
    return {{"agentSessionId",id},{"clientId",worker.client},{"workspaceId",worker.workspace},{"name",worker.name},{"connected",worker.connected},
      {"state",worker.retiring?"retiring":worker.connected?"connected":"disconnected"}};
  }
  bool worker_active_locked(const std::string& id,const std::string& client,const std::string& connection,uint64_t attachment) const {
    const auto found=workers.find(id);
    const auto transport=connections.find(connection);
    return !stopping && found!=workers.end() && !found->second.retiring && found->second.connected && found->second.client==client &&
      found->second.connection==connection && found->second.attachment==attachment && clients.contains(client) && transport!=connections.end() && transport->second==client;
  }
  Json stale_worker_locked(const std::string& id) const {
    auto found=workers.find(id);return failure(found!=workers.end() && found->second.retiring?"SESSION_RETIRED":"SESSION_CHANGED","Worker attachment changed while the request was pending; its result is withheld");
  }
  bool worker_referenced_locked(const std::string& id,const Worker& worker) const {
    if(worker.callbacks)return true;
    for(const auto& [tab_id,tab]:tabs) {
      if(tab.owner==id || (tab.pending_owner && *tab.pending_owner==id))return true;
      for(const auto& command:tab.queue)if(command.session==id)return true;
    }
    return false;
  }
  bool evict_oldest_disconnected_locked() {
    auto oldest=workers.end();
    for(auto it=workers.begin();it!=workers.end();++it)if(!it->second.connected && !it->second.retiring && !worker_referenced_locked(it->first,it->second) &&
      (oldest==workers.end() || it->second.inactive_order<oldest->second.inactive_order))oldest=it;
    if(oldest==workers.end())return false;
    for(auto& [tab_id,tab]:tabs)tab.observations.erase(oldest->first);
    workers.erase(oldest);return true;
  }
  void cleanup_workers_locked() {
    for(auto it=workers.begin();it!=workers.end();) {
      if(it->second.retiring && !worker_referenced_locked(it->first,it->second))it=workers.erase(it);else ++it;
    }
    size_t count=static_cast<size_t>(std::count_if(workers.begin(),workers.end(),[](const auto& entry){return !entry.second.connected && !entry.second.retiring;}));
    while(count>disconnected_cache && evict_oldest_disconnected_locked())--count;
  }
  void finish_callback_locked(const std::string& id) {
    auto found=workers.find(id);if(found!=workers.end() && found->second.callbacks)--found->second.callbacks;
    cleanup_workers_locked();
    schedule_removals_locked();
  }
  void finish_create_locked(const std::string& workspace) {
    auto found = workspaces.find(workspace);
    if (found != workspaces.end() && found->second.pending_creates) --found->second.pending_creates;
    schedule_removals_locked();
  }
  void schedule_removals_locked() {
    const bool removals = !stopping && std::any_of(workspaces.begin(), workspaces.end(), [](const auto& item) { return item.second.removing && !item.second.removal_active && !item.second.removal_retry; });
    const bool closes = std::any_of(close_requests.begin(), close_requests.end(), [](const auto& request) { return !request->active; });
    if (removal_check_queued || (!removals && !closes)) return;
    removal_check_queued = true;
    std::weak_ptr<Impl> weak = shared_from_this();
    if (!post_io([weak] { if (auto self = weak.lock()) self->progress_removals(); })) removal_check_queued = false;
  }
  void progress_removals() {
    std::vector<std::string> ready;
    std::vector<std::shared_ptr<CloseRequest>> closing;
    {
      std::lock_guard lock(mutex); removal_check_queued = false;
      for (auto& request : close_requests) {
        if (request->active) continue;
        std::erase_if(request->tabs, [&](const auto& id) { return !tabs.contains(id); });
        const bool busy = std::any_of(request->tabs.begin(), request->tabs.end(), [&](const auto& id) {
          const auto& tab = tabs.at(id); return !tab.active.empty() || !tab.dialog_active.empty();
        });
        if (!busy) { request->active = true; closing.push_back(request); }
      }
      for (auto& [id, workspace] : workspaces) {
        if (stopping) break;
        if (!workspace.removing || workspace.removal_active || workspace.removal_retry || workspace.pending_creates) continue;
        const bool busy = std::any_of(tabs.begin(), tabs.end(), [&](const auto& item) {
          const auto& tab = item.second;
          return tab.workspace == id && (!tab.active.empty() || !tab.dialog_active.empty() || human_paused_locked(tab));
        });
        if (busy) continue;
        workspace.removal_active = true; ready.push_back(id);
      }
    }
    for (const auto& request : closing) {
      auto self = shared_from_this();
      Json ids = Json::array(); for (const auto& id : request->tabs) ids.push_back(id);
      auto finish = [self, request](Json result) {
        { std::lock_guard lock(self->mutex); std::erase(self->close_requests, request); }
        if (request->reply) { try { request->reply(std::move(result)); } catch (...) {} }
      };
      if (ids.empty()) finish(success({{"closed", 0}}));
      else execute_safe("tabs.close_native", {{"tabIds", ids}}, finish);
    }
    for (const auto& id : ready) {
      auto self = shared_from_this();
      execute_safe("workspace.remove", {{"workspaceId", id}}, [self, id](Json result) {
        std::vector<Delivery> output;
        {
          std::lock_guard lock(self->mutex); auto found = self->workspaces.find(id);
          if (found == self->workspaces.end()) return;
          auto& workspace = found->second;
          if (result.value("ok", false)) {
            // Engine completion guarantees all tracked and pending native tabs
            // have closed. The durable tombstone remains for startup cleanup.
            std::erase_if(self->tabs, [&](const auto& item) { return item.second.workspace == id; });
            auto value = success({{"workspaceId", id}, {"status", "removed"}, {"profileCleanup", "next_start"}});
            const auto metadata = result.find("result");
            if (metadata != result.end() && metadata->is_object()) {
              if (field(*metadata, "profileCleanup") == "memory_only") value["result"]["profileCleanup"] = "memory_only";
              const auto pending = metadata->find("filePermissionsCleanupPending");
              if (pending != metadata->end() && pending->is_boolean()) value["result"]["filePermissionsCleanupPending"] = *pending;
            }
            for (auto& waiter : workspace.removal_waiters) output.emplace_back(std::move(waiter), value);
            self->workspaces.erase(found); self->cleanup_workers_locked();
          } else {
            workspace.removal_active = false; workspace.removal_retry = true;
            workspace.removal_error = "WORKSPACE_CLOSE_FAILED";
            auto value = failure("WORKSPACE_CLOSE_FAILED", "Workspace access is revoked and removal is saved, but browser closure did not finish. Retry removal or restart the browser to complete cleanup.");
            for (auto& waiter : workspace.removal_waiters) output.emplace_back(std::move(waiter), value);
            workspace.removal_waiters.clear();
          }
        }
        deliver(std::move(output));
      });
    }
  }
  void execute_safe(const std::string& command,const Json& params,Reply reply,std::function<bool()> permit={}) {
    auto completed=std::make_shared<std::atomic<bool>>(false);
    auto once=[completed,reply=std::move(reply)](Json value)mutable {
      if(completed->exchange(true))return;
      if(!value.is_object() || (value.contains("ok") && !value["ok"].is_boolean()))value=failure("ENGINE_PROTOCOL","Engine returned an invalid response");
      reply(std::move(value));
    };
    try{if(permit)engine.execute_guarded(command,params,std::move(permit),once);else engine.execute(command,params,once);}catch(...){once(failure("OUTCOME_UNKNOWN","Engine request ended unexpectedly; inspect existing state before retrying"));}
  }
  void deactivate_worker_locked(const std::string& id,bool retire,std::vector<Delivery>& output) {
    auto found=workers.find(id);if(found==workers.end())return;
    found->second.connected=false;found->second.retiring=found->second.retiring||retire;++found->second.attachment;found->second.inactive_order=++inactive_order;
    std::set<std::string> groups;
    for(auto& [tab_id,tab]:tabs) {tab.observations.erase(id);if(tab.owner==id || (tab.pending_owner && *tab.pending_owner==id))groups.insert(tab.group);}
    for(const auto& group:groups)for(auto& [tab_id,tab]:tabs)if(tab.group==group) {
      std::string recipient;
      if(retire && tab.owner==id && tab.pending_owner && *tab.pending_owner!=id) {
        const auto next=workers.find(*tab.pending_owner);
        if(*tab.pending_owner=="human" || (next!=workers.end() && next->second.connected && !next->second.retiring && granted(next->second.client,tab.workspace)&&effective(next->second.client,tab.workspace).interaction))recipient=*tab.pending_owner;
      }
      begin_transfer_locked(tab,recipient,output,retire?"SESSION_RETIRED":"CLIENT_DISCONNECTED");break;
    }
  }
  // Profiles cannot move a live page, so a cross-workspace move reopens its
  // URL. Only a tab with no agent owner, handoff or accepted input may move.
  std::string move_blocker_locked(const std::string& tab_id, const std::string& target) const {
    const auto tab = tabs.find(tab_id);
    if (tab == tabs.end()) return "TAB_UNAVAILABLE";
    const auto& source = tab->second;
    if (source.workspace == target) return "SAME_WORKSPACE";
    const auto from = workspaces.find(source.workspace), to = workspaces.find(target);
    if (from == workspaces.end() || to == workspaces.end() || from->second.removing || to->second.removing ||
        removed_workspaces.contains(source.workspace) || removed_workspaces.contains(target)) return "WORKSPACE_UNAVAILABLE";
    if (from->second.private_mode || to->second.private_mode) return "PRIVATE_WORKSPACE";
    if (source.protected_auth) return "PROTECTED_AUTH";
    if (source.closing) return "TAB_CLOSING";
    for (const auto& [id, member] : tabs) if (member.group == source.group &&
        ((!member.owner.empty() && member.owner != "human") || member.pending_owner || !member.active.empty() || !member.dialog_active.empty())) return "AGENT_CONNECTED";
    if (tabs.size() >= max_tabs) return "CAPACITY_EXCEEDED";
    return {};
  }
  static std::string move_blocker_message(const std::string& code) {
    if (code == "SAME_WORKSPACE") return "The tab is already in that workspace";
    if (code == "WORKSPACE_UNAVAILABLE") return "Select an available workspace";
    if (code == "PRIVATE_WORKSPACE") return "Private workspace tabs cannot move between workspaces";
    if (code == "PROTECTED_AUTH") return "Finish signing in before moving this tab";
    if (code == "TAB_CLOSING") return "This tab is closing";
    if (code == "AGENT_CONNECTED") return "An agent controls this tab. Take ownership before moving it to another workspace";
    if (code == "CAPACITY_EXCEEDED") return "Tab limit reached";
    return "This tab is no longer open";
  }
  bool agents_close_tabs_locked(const std::string& workspace) const {
    const auto found = workspaces.find(workspace); return found != workspaces.end() && found->second.agents_close_tabs;
  }
  bool human_paused_locked(const Tab& tab) const {
    return tab.human_busy || tab.human_help_hold;
  }
  bool fresh_after_human_locked(const Tab& tab, const std::string& session) const {
    const auto observed = tab.observations.find(session);
    return !human_paused_locked(tab) && observed != tab.observations.end() && observed->second.generation == tab.generation && observed->second.human_epoch == tab.human_epoch;
  }
  bool attention_active_locked(const Tab& tab) const {
    if (!tab.attention || stopping || tab.closing || removed_workspaces.contains(tab.workspace)) return false;
    if (!tab.pending_owner && tab.owner == tab.attention->session && tab.generation == tab.attention->generation) {
      const auto worker = workers.find(tab.owner);
      if (worker != workers.end() && worker->second.connected && !worker->second.retiring && worker->second.attachment == tab.attention->attachment &&
          effective(worker->second.client, tab.workspace).interaction) return true;
    }
    // A persisting request survives its worker leaving or releasing the tab.
    // Control passing to anyone else resets it in transfer_if_ready_locked.
    if (!tab.attention->persist) return false;
    const bool released = (tab.owner.empty() || tab.owner == tab.attention->session) && (!tab.pending_owner || tab.pending_owner->empty());
    return released && clients.contains(tab.attention->client) && effective(tab.attention->client, tab.workspace).interaction;
  }
  Json tab_json(const std::string& id, const Tab& tab, const std::string& session = {}, bool include_chooser = false) const {
    const auto& observing_session = session.empty() ? tab.owner : session;
    const auto owner=workers.find(tab.owner);
    const bool available=!stopping&&owner!=workers.end()&&owner->second.connected&&!owner->second.retiring&&
      granted(owner->second.client,tab.workspace)&&effective(owner->second.client,tab.workspace).interaction;
    const bool paused = human_paused_locked(tab);
    Json result{{"tabId", id}, {"workspaceId", tab.workspace}, {"controlGroupId", tab.group}, {"ownerSessionId", tab.owner}, {"ownershipGeneration", tab.generation}, {"handoffPending", tab.pending_owner.has_value()}, {"inputBusy", !tab.active.empty() || !tab.dialog_active.empty() || paused}, {"protected", tab.protected_auth},
      {"agentAvailable",available},{"humanActivityEpoch", tab.human_epoch}, {"humanPaused", paused}, {"humanPauseUntil", (!tab.human_help_hold && tab.human_pause_until) ? Json(*tab.human_pause_until) : Json(nullptr)},
      {"humanHelpHold", tab.human_help_hold}, {"attentionResolvedEpoch", tab.human_help_resolved_epoch},
      {"requiresFreshObservation", tab.human_epoch != 0 && !fresh_after_human_locked(tab, observing_session)},
      {"passkeyNeedsHuman", tab.passkey_refused},
      {"activityMessage", tab.human_help_hold ? "The person is holding this tab paused while completing a help request. Wait for them to resume, then observe again." : paused ? "Human page activity paused agent input; ownership is unchanged. Wait for the pause to end, then observe again." : tab.human_epoch ? "Human page activity occurred; use a fresh observation before continuing." : "No human page activity has been recorded for this tab."}};
    if (tab.pending_owner) result["pendingOwnerSessionId"] = *tab.pending_owner;
    if (!tab.document.empty()) result["documentId"] = tab.document;
    if (include_chooser && !session.empty() && tab.pending_chooser &&
        tab.owner == session && tab.pending_chooser->owner_session == session &&
        tab.pending_chooser->generation == tab.generation &&
        !tab.frozen && !tab.pending_owner && !tab.protected_auth && !paused) {
      result["pendingFileChooser"] = {
        {"chooserId", tab.pending_chooser->chooser_id},
        {"mode", tab.pending_chooser->mode},
        {"acceptFilters", tab.pending_chooser->accept_filters},
      };
    }
    // Only the requesting worker and native UI read the agent's note.
    const bool attention = attention_active_locked(tab);
    result["attentionRequested"] = attention; result["attentionSeen"] = attention && tab.attention->seen;
    result["attentionPersists"] = attention && tab.attention->persist;
    if (attention) result["attentionKind"] = tab.attention->kind;
    if (attention && (session.empty() || session == tab.attention->session) && !tab.attention->reason.empty()) result["attentionReason"] = tab.attention->reason;
    // Native UI names the requesting agent even after it has left the tab.
    if (attention && session.empty()) { result["attentionSequence"] = tab.attention->sequence; result["attentionSessionId"] = tab.attention->session; }
    return result;
  }
  void finish_locked(const std::string& id, Json value, std::vector<Delivery>& output, const std::string& final_state = {}) {
    auto it = operations.find(id); if (it == operations.end() || !it->second.result.is_null()) return;
    auto& operation = it->second;
    if (!value.is_object()) value = failure("ENGINE_PROTOCOL", "Engine returned an invalid response");
    operation.state = final_state.empty() ? (value.value("ok", false) ? "completed" : "failed") : final_state;
    if (final_state.empty() && operation.method == "page.batch" && value.value("ok", false)) {
      const auto status = field(value.value("result", Json::object()), "status");
      if (status == "stopped") operation.state = "failed";
      else if (status == "outcome_unknown") operation.state = "outcome_unknown";
    }
    if (final_state.empty() && operation.dispatched && !value.value("ok", false)) {
      const auto error = value.find("error");
      const auto code = error != value.end() && error->is_object() ? field(*error, "code") : std::string{};
      if (code == "OUTCOME_UNKNOWN" || code == "input_uncertain" || code == "input_interrupted") operation.state = "outcome_unknown";
    }
    value["operationId"] = operation.public_id.empty() ? id : operation.public_id;
    value["dispatchStatus"] = operation.dispatched ? "dispatched" : "not_dispatched";
    const auto finished_at = std::chrono::steady_clock::now();
    value["timing"] = {{"queueMs", elapsed_ms(operation.queued_at, operation.started_at.value_or(finished_at))},
                       {"executionMs", operation.started_at ? elapsed_ms(*operation.started_at, finished_at) : 0.0},
                       {"totalMs", elapsed_ms(operation.queued_at, finished_at)}};
    operation.result = value;
    mark_changed(operation);
    // Native UI summary only. Never retain arguments, IDs supplied by the
    // caller, page data, error text or returned values in this list.
    recent_activity.push_front({{"sequence", std::to_string(++activity_sequence)},
      {"agentSessionId", operation.session}, {"tabId", operation.tab}, {"workspaceId", operation.workspace},
      {"method", operation.method}, {"state", operation.state}, {"dispatched", operation.dispatched}});
    if (recent_activity.size() > 20) recent_activity.pop_back();
    for (auto& waiter : operation.waiters) output.emplace_back(std::move(waiter), value);
    operation.waiters.clear();
    persist_async();
  }
  void cancel_queued_locked(Tab& tab, std::vector<Delivery>& output, const std::string& code) {
    while (!tab.queue.empty()) {
      finish_locked(tab.queue.front().operation, failure(code, "Command was cancelled before dispatch"), output, "cancelled");
      tab.queue.pop_front();
    }
  }
  void transfer_if_ready_locked(Tab& tab) {
    if (!tab.pending_owner) return;
    const auto group = tab.group, recipient = *tab.pending_owner;
    for (auto& [id, member] : tabs) if (member.group == group && (!member.active.empty() || !member.dialog_active.empty() || human_paused_locked(member))) return;
    for (auto& [id, member] : tabs) if (member.group == group) {
      if (member.attention && !recipient.empty() && recipient != member.attention->session) member.attention.reset();
      member.owner = recipient; member.pending_owner.reset(); ++member.generation;
      member.frozen = removed_workspaces.contains(member.workspace); member.observations.clear();
      member.human_help_hold = false;
    }
    // Deliberately no BrowserEngine call: ownership does not touch the page.
  }
  void begin_transfer_locked(Tab& tab, const std::string& recipient, std::vector<Delivery>& output, const std::string& code) {
    const auto group = tab.group;
    for (auto& [id, member] : tabs) if (member.group == group) {
      cancel_chooser_locked(id, member);
      member.frozen = true; member.pending_owner = recipient; cancel_queued_locked(member, output, code);
    }
    transfer_if_ready_locked(tab);
  }
  void observe_result_locked(Tab& tab, const std::string& session, const Json& value, uint64_t expected_generation) {
    if (human_paused_locked(tab) || tab.generation != expected_generation || !value.value("ok", false)) return;
    auto result = value.find("result"); if (result == value.end() || !result->is_object()) return;
    auto id = field(*result, "observationId");
    if (id.empty() && result->contains("observation") && (*result)["observation"].is_object()) id = field((*result)["observation"], "observationId");
    if (!id.empty()) tab.observations[session] = {id, expected_generation, tab.human_epoch};
  }
  void complete_read(const std::string& client, const std::string& workspace, const std::string& tab_id,
                     const std::string& session, const std::string& connection, uint64_t attachment, uint64_t policy_epoch, uint64_t generation, uint64_t state_epoch, const std::string& method, Reply reply, Json value) {
    {
      std::lock_guard lock(mutex); auto it = tabs.find(tab_id);
      if (!clients.contains(client) || !granted(client, workspace)) value = failure("ACCESS_REVOKED", "Workspace access was revoked while the observation was pending");
      else if(clients.at(client).policy_epoch!=policy_epoch||!allowed(client,workspace,method))value=failure("PERMISSION_CHANGED","Native permissions changed while the result was pending");
      else if(!worker_active_locked(session,client,connection,attachment))value=stale_worker_locked(session);
      else if (it == tabs.end() || it->second.workspace != workspace) value = failure("TAB_CLOSED", "Tab closed while observing");
      else if (it->second.protected_auth && (method == "page.observe" || method == "page.screenshot" || method == "page.inspect" || method == "page.wait")) value = failure("SENSITIVE_AUTH_IN_PROGRESS", "Detailed observations are paused during protected authentication");
      else if (human_paused_locked(it->second)) value = failure("HUMAN_INPUT_PAUSED", "Human page input is still active; wait for the pause to end and observe again");
      else if (it->second.generation != generation || it->second.frozen) value = failure("OWNERSHIP_CHANGED", "Control changed while observing; capture a fresh observation");
      else if (it->second.state_epoch != state_epoch || !it->second.active.empty() || !it->second.dialog_active.empty()) value = failure("OBSERVATION_CHANGED", "The tab changed while observing; capture a fresh observation");
      else {
        observe_result_locked(it->second, session, value, generation);
        if (method == "page.inspect" && value.value("ok", false)) value["result"]["control"] = tab_json(tab_id, it->second, session, true);
      }
      finish_callback_locked(session);
    }
    reply(std::move(value));
  }
  void pump(const std::string& tab_id) {
    Command command;
    std::vector<Delivery> output;
    bool execute{};
    {
      std::lock_guard lock(mutex);
      auto it = tabs.find(tab_id); if (it == tabs.end()) return;
      auto& tab = it->second;
      if (stopping || tab.frozen || tab.closing || !tab.active.empty() || !tab.dialog_active.empty() || human_paused_locked(tab)) return;
      while (!tab.queue.empty()) {
        command = std::move(tab.queue.front()); tab.queue.pop_front();
        auto worker = workers.find(command.session);
        if (tab.human_epoch != command.human_epoch) {
          finish_locked(command.operation, failure("HUMAN_ACTIVITY", "Human page activity cancelled this command before dispatch; observe again before continuing"), output, "cancelled"); continue;
        }
        if (tab.owner != command.session || tab.generation != command.generation || worker == workers.end() || !worker->second.connected || worker->second.attachment!=command.attachment) {
          finish_locked(command.operation, failure("OWNERSHIP_CHANGED", "Acquire control and observe again"), output, "cancelled"); continue;
        }
        tab.active = command.operation;
        tab.spawned_tabs.clear();
        tab.active_post_observe = false;
        tab.active_post_observe_result = Json{};
        tab.active_post_observe_policy_epoch = 0;
        ++worker->second.callbacks;
        auto& operation = operations.at(command.operation); operation.state = "pending_dispatch"; mark_changed(operation);
        execute = true; break;
      }
    }
    deliver(std::move(output));
    if (!execute) return;
    dispatch_command(tab_id, std::move(command));
  }
  bool command_permit(const std::string& tab_id, const Command& command,
                      const std::shared_ptr<std::atomic<bool>>& step_started = {}) {
    std::lock_guard lock(mutex);
    auto tab = tabs.find(tab_id); auto operation = operations.find(command.operation); auto worker = workers.find(command.session);
    if (tab == tabs.end() || operation == operations.end() || worker == workers.end()) return false;
    if (stopping || !operation->second.result.is_null() || !clients.contains(worker->second.client) || !granted(worker->second.client, tab->second.workspace) || !worker->second.connected || worker->second.attachment != command.attachment || (tab->second.frozen && !operation->second.dispatched) || human_paused_locked(tab->second) || tab->second.human_epoch != command.human_epoch || tab->second.owner != command.session || tab->second.generation != command.generation) return false;
    if (tab->second.active != command.operation && tab->second.dialog_active != command.operation) return false;
    if (clients.at(worker->second.client).policy_epoch != command.params.value("trustedPolicyEpoch", uint64_t{}) || !allowed(worker->second.client, tab->second.workspace, command.method)) return false;
    if (command.method == "tabs.close" && !agents_close_tabs_locked(tab->second.workspace)) return false;
    if (command.method == "auth.login" && account_origin(worker->second.client, tab->second.workspace, field(command.params, "accountId")) != field(command.params, "grantedOrigin")) return false;
    if (command.method == "page.batch") {
      const auto observed = tab->second.observations.find(command.session);
      if (tab->second.protected_auth || tab->second.document != command.document || observed == tab->second.observations.end() || observed->second.id != field(command.params, "observationId") || observed->second.generation != command.generation || observed->second.human_epoch != command.human_epoch) return false;
      // Handoff drains only the current finite gesture, never the rest of a plan.
      if (step_started && tab->second.frozen && !step_started->load()) return false;
    }
    if (step_started) step_started->store(true);
    if (!operation->second.dispatched) {
      operation->second.dispatched = true; operation->second.state = "dispatched"; ++tab->second.state_epoch;
    }
    return true;
  }
  struct BatchProgress { size_t next{}; Json results = Json::array(); };
  void batch_step(const std::string& tab_id, const Command& command,
                  const std::shared_ptr<BatchProgress>& progress, Reply done) {
    const auto& steps = command.params.at("steps");
    if (progress->next == steps.size()) {
      done(success({{"status", "completed"}, {"steps", progress->results}})); return;
    }
    const auto index = progress->next;
    const auto action = field(steps[index], "action");
    auto params = command.params; params.erase("steps"); params.erase("observeAfter");
    for (const auto& [key, value] : steps[index].items()) params[key] = value;
    if (action == "click" || action == "key") {
      std::lock_guard lock(mutex);
      const auto client = field(command.params, "clientId");
      const auto workspace = field(command.params, "workspaceId");
      params["trustedUploadsAllowed"] = effective(client, workspace).uploads;
    }
    auto self = shared_from_this();
    auto started = std::make_shared<std::atomic<bool>>(false);
    auto completed = std::make_shared<std::atomic<bool>>(false);
    const auto step_start = std::chrono::steady_clock::now();
    auto reply = [self, tab_id, command, progress, done, index, action, started, completed, step_start](Json value) {
      if (completed->exchange(true)) return;
      if (!value.is_object() || !value.contains("ok") || !value["ok"].is_boolean()) value = failure("OUTCOME_UNKNOWN", "Step returned an invalid completion; inspect the page before continuing");
      progress->results.push_back({{"index", index}, {"action", action}, {"durationMs", elapsed_ms(step_start, std::chrono::steady_clock::now())}, {"dispatchStatus", started->load() ? "dispatched" : "not_dispatched"}, {"response", value}});
      ++progress->next;
      if (!value.value("ok", false)) {
        const auto code = field(value.value("error", Json::object()), "code");
        const bool unknown = code == "OUTCOME_UNKNOWN" || code == "input_uncertain" || code == "input_interrupted";
        const auto& steps = command.params.at("steps");
        for (; progress->next < steps.size(); ++progress->next)
          progress->results.push_back({{"index", progress->next}, {"action", field(steps[progress->next], "action")}, {"durationMs", 0.0}, {"dispatchStatus", "not_dispatched"}, {"status", "skipped"}});
        done(success({{"status", unknown ? "outcome_unknown" : "stopped"}, {"stoppedAt", index}, {"steps", progress->results}})); return;
      }
      if (value.contains("result") && value["result"].is_object() &&
          value["result"].contains("fileChooser") && value["result"]["fileChooser"].is_object()) {
        const auto fc = value["result"]["fileChooser"];
        const auto& steps = command.params.at("steps");
        if (field(fc, "status") == "pending") {
          if (progress->next < steps.size()) {
            for (; progress->next < steps.size(); ++progress->next)
              progress->results.push_back({{"index", progress->next}, {"action", field(steps[progress->next], "action")}, {"durationMs", 0.0}, {"dispatchStatus", "not_dispatched"}, {"status", "skipped"}});
            done(success({{"status", "stopped"}, {"stoppedAt", index}, {"stopReason", "file_chooser_pending"}, {"fileChooser", fc}, {"steps", progress->results}})); return;
          }
          done(success({{"status", "completed"}, {"fileChooser", fc}, {"steps", progress->results}})); return;
        }
        if (progress->next == steps.size()) {
          done(success({{"status", "completed"}, {"fileChooser", fc}, {"steps", progress->results}})); return;
        }
      }
      self->batch_step(tab_id, command, progress, done);
    };
    try { engine.execute_guarded("page." + action, params, [self, tab_id, command, started] { return self->command_permit(tab_id, command, started); }, reply); }
    catch (...) { reply(failure("OUTCOME_UNKNOWN", "Step dispatch ended unexpectedly; inspect the page before continuing")); }
  }
  void dispatch_command(const std::string& tab_id, Command command) {
    auto self = shared_from_this();
    auto completed=std::make_shared<std::atomic<bool>>(false);
    auto finalize_locked = [self, tab_id, command](Json value, std::vector<Delivery>& replies) {
      const bool batch_unknown = command.method == "page.batch" && value.value("ok", false) && field(value.value("result", Json::object()), "status") == "outcome_unknown";
      auto it = self->tabs.find(tab_id);
      if (it != self->tabs.end()) {
        auto worker=self->workers.find(command.session);
        if(worker!=self->workers.end() && worker->second.connected && !worker->second.retiring && worker->second.attachment==command.attachment &&
           !it->second.protected_auth && it->second.human_epoch==command.human_epoch && self->clients.contains(worker->second.client) &&
           self->granted(worker->second.client,it->second.workspace) &&
           self->clients.at(worker->second.client).policy_epoch==command.params.value("trustedPolicyEpoch",uint64_t{})) {
          self->observe_result_locked(it->second, command.session, value, command.generation);
        }
        if (it->second.active == command.operation) {
          it->second.active.clear();
          it->second.spawned_tabs.clear();
          it->second.active_post_observe = false;
          it->second.active_post_observe_result = Json{};
          it->second.active_post_observe_policy_epoch = 0;
        }
        if (it->second.dialog_active == command.operation) it->second.dialog_active.clear();
        self->transfer_if_ready_locked(it->second);
      }
      if (self->removed_workspaces.contains(field(command.params, "workspaceId"))) value = removed_workspace_result(value);
      else if(auto worker=self->workers.find(command.session);value.value("ok",false)&&
        (worker==self->workers.end()||
         !self->clients.contains(worker->second.client)||!self->granted(worker->second.client,field(command.params,"workspaceId"))||
         self->clients.at(worker->second.client).policy_epoch!=command.params.value("trustedPolicyEpoch",uint64_t{}))) {
        auto withheld=failure("PERMISSION_CHANGED","Permissions changed during this operation; page results are withheld. Inspect its recorded dispatch status before continuing.");
        value=std::move(withheld);
      }
      self->finish_locked(command.operation, std::move(value), replies, batch_unknown ? "outcome_unknown" : "");
      self->finish_callback_locked(command.session);
    };
    auto done = [self, tab_id, command, completed, finalize_locked](Json value) {
      if(!value.is_object() || !value.contains("ok") || !value["ok"].is_boolean())value=failure("OUTCOME_UNKNOWN","Engine returned an invalid completion; inspect operation status and the page before retrying");
      if(completed->exchange(true))return;
      Json obs_params;
      uint64_t obs_state_epoch{};
      bool run_observe_after{};
      std::vector<Delivery> immediate_replies;
      {
        std::lock_guard lock(self->mutex);
        auto it = self->tabs.find(tab_id);
        if (it != self->tabs.end() && value.value("ok", false) && value.contains("result") && value["result"].is_object() &&
            (command.method == "page.click" || command.method == "page.batch") && !it->second.spawned_tabs.empty()) {
          Json created_tabs = Json::array();
          for (const auto& spawned_id : it->second.spawned_tabs) {
            auto sp = self->tabs.find(spawned_id);
            if (sp != self->tabs.end() && sp->second.workspace == it->second.workspace &&
                sp->second.group == it->second.group && sp->second.owner == command.session &&
                !self->removed_workspaces.contains(sp->second.workspace)) {
              created_tabs.push_back({{"tabId", spawned_id}, {"ownershipGeneration", sp->second.generation}, {"controlGroupId", sp->second.group}});
            }
          }
          if (!created_tabs.empty()) value["result"]["createdTabs"] = std::move(created_tabs);
        }
        const bool has_observe_after = command.params.contains("observeAfter") && command.params["observeAfter"].is_object();
        const bool mutation_clean = value.value("ok", false) && value.contains("result") && value["result"].is_object() &&
          (command.method != "page.batch" || field(value["result"], "status") == "completed");
        if (has_observe_after && mutation_clean) {
          const auto workspace_id = field(command.params, "workspaceId");
          const auto client = field(command.params, "clientId");
          const auto policy_epoch = command.params.value("trustedPolicyEpoch", uint64_t{});
          auto worker = self->workers.find(command.session);
          const bool principal_revoked = self->removed_workspaces.contains(workspace_id) || worker == self->workers.end() ||
            !self->clients.contains(client) || !self->granted(client, workspace_id) ||
            self->clients.at(client).policy_epoch != policy_epoch;
          if (!principal_revoked) {
            auto set_obs_error = [&](std::string code, std::string message) {
              value["result"]["observationError"] = {{"code", std::move(code)}, {"message", std::move(message)}};
            };
            if (!worker->second.connected || worker->second.retiring || worker->second.attachment != command.attachment) {
              set_obs_error(worker->second.retiring ? "SESSION_RETIRED" : "SESSION_CHANGED", "Worker attachment changed before post-action observation");
            } else if (it == self->tabs.end() || it->second.workspace != workspace_id) {
              set_obs_error("TAB_CLOSED", "Tab closed before post-action observation");
            } else if (!self->allowed(client, workspace_id, "page.observe")) {
              set_obs_error("PERMISSION_DENIED", "Observation permission is disabled");
            } else if (it->second.protected_auth) {
              set_obs_error("SENSITIVE_AUTH_IN_PROGRESS", "Detailed observations are paused during protected authentication");
            } else if (self->human_paused_locked(it->second) || it->second.human_epoch != command.human_epoch) {
              set_obs_error("HUMAN_INPUT_PAUSED", "Human page activity occurred; capture a fresh observation after idle");
            } else if (it->second.generation != command.generation || it->second.frozen || it->second.pending_owner.has_value() || it->second.closing) {
              set_obs_error("OWNERSHIP_CHANGED", "Control changed before post-action observation; capture a fresh observation");
            } else if (it->second.document != command.document || !it->second.dialog_active.empty()) {
              set_obs_error("OBSERVATION_CHANGED", "Document or tab state changed during the action; capture a fresh observation");
            } else {
              const auto& opt = command.params.at("observeAfter");
              obs_params = Json{
                {"agentSessionId", command.session},
                {"workspaceId", workspace_id},
                {"tabId", tab_id},
                {"clientId", client},
                {"compact", opt.value("compact", true)},
              };
              for (const char* key : {"maxNodes", "query", "roles", "interactiveOnly", "sinceObservationId"}) {
                if (opt.contains(key)) obs_params[key] = opt[key];
              }
              bool ends_with_scroll = (command.method == "page.scroll");
              if (command.method == "page.batch" && command.params.contains("steps") && command.params["steps"].is_array() && !command.params["steps"].empty()) {
                ends_with_scroll = field(command.params["steps"].back(), "action") == "scroll";
              }
              const int settle_ms = opt.contains("settleMs") ? opt["settleMs"].get<int>() : (ends_with_scroll ? 200 : 0);
              if (settle_ms > 0) obs_params["settleMs"] = settle_ms;
              obs_state_epoch = it->second.state_epoch;
              it->second.active_post_observe = true;
              it->second.active_post_observe_result = value;
              it->second.active_post_observe_policy_epoch = policy_epoch;
              run_observe_after = true;
            }
          }
        }
        if (!run_observe_after) {
          finalize_locked(std::move(value), immediate_replies);
        }
      }
      if (!run_observe_after) {
        deliver(std::move(immediate_replies)); self->pump(tab_id);
        return;
      }
      self->execute_safe("page.observe", obs_params, [self, tab_id, command, obs_state_epoch, mutation_value = std::move(value), finalize_locked](Json obs_reply) mutable {
        std::vector<Delivery> replies;
        {
          std::lock_guard lock(self->mutex);
          const auto workspace_id = field(command.params, "workspaceId");
          const auto client = field(command.params, "clientId");
          const auto policy_epoch = command.params.value("trustedPolicyEpoch", uint64_t{});
          auto worker = self->workers.find(command.session);
          auto it = self->tabs.find(tab_id);
          const bool principal_revoked = self->removed_workspaces.contains(workspace_id) || worker == self->workers.end() ||
            !self->clients.contains(client) || !self->granted(client, workspace_id) ||
            self->clients.at(client).policy_epoch != policy_epoch;
          if (!principal_revoked) {
            auto set_obs_error = [&](std::string code, std::string message) {
              mutation_value["result"]["observationError"] = {{"code", std::move(code)}, {"message", std::move(message)}};
            };
            if (!worker->second.connected || worker->second.retiring || worker->second.attachment != command.attachment) {
              set_obs_error(worker->second.retiring ? "SESSION_RETIRED" : "SESSION_CHANGED", "Worker attachment changed while post-action observation was pending");
            } else if (it == self->tabs.end() || it->second.workspace != workspace_id) {
              set_obs_error("TAB_CLOSED", "Tab closed while post-action observation was pending");
            } else if (!self->allowed(client, workspace_id, "page.observe")) {
              set_obs_error("PERMISSION_DENIED", "Observation permission was revoked while observing");
            } else if (it->second.protected_auth) {
              set_obs_error("SENSITIVE_AUTH_IN_PROGRESS", "Detailed observations are paused during protected authentication");
            } else if (self->human_paused_locked(it->second) || it->second.human_epoch != command.human_epoch) {
              set_obs_error("HUMAN_INPUT_PAUSED", "Human page activity occurred while observing; capture a fresh observation after idle");
            } else if (it->second.generation != command.generation || it->second.frozen || it->second.pending_owner.has_value() || it->second.closing) {
              set_obs_error("OWNERSHIP_CHANGED", "Control changed while observing; capture a fresh observation");
            } else if (it->second.state_epoch != obs_state_epoch || it->second.document != command.document || !it->second.dialog_active.empty()) {
              set_obs_error("OBSERVATION_CHANGED", "The tab changed while observing; capture a fresh observation");
            } else if (!obs_reply.value("ok", false) || !obs_reply.contains("result") || !obs_reply["result"].is_object()) {
              const auto err = obs_reply.find("error");
              if (err != obs_reply.end() && err->is_object()) mutation_value["result"]["observationError"] = *err;
              else set_obs_error("OBSERVATION_UNAVAILABLE", "Post-action observation did not succeed; observe separately");
            } else {
              mutation_value["result"]["observation"] = std::move(obs_reply["result"]);
            }
          }
          finalize_locked(std::move(mutation_value), replies);
        }
        deliver(std::move(replies)); self->pump(tab_id);
      });
    };
    // Write-ahead metadata is flushed on the dedicated I/O worker before the
    // first engine call. No CEF callback performs filesystem I/O.
    const bool posted=post_io([self, tab_id, command, done] {
      std::vector<Delivery> cancelled; bool dispatch{}, persisted{}, save_intent{};
      {
        std::lock_guard lock(self->mutex);
        auto it = self->tabs.find(tab_id); auto operation = self->operations.find(command.operation);
        if (it == self->tabs.end() || operation == self->operations.end() || !operation->second.result.is_null()) {self->finish_callback_locked(command.session);return;}
        auto& tab = it->second;
        auto worker = self->workers.find(command.session);
        const bool human_changed = self->human_paused_locked(tab) || tab.human_epoch != command.human_epoch;
        if (self->stopping || tab.frozen || human_changed || tab.generation != command.generation || tab.owner != command.session || worker == self->workers.end() || !worker->second.connected || worker->second.attachment!=command.attachment) {
          if (tab.active == command.operation) { tab.active.clear(); tab.spawned_tabs.clear(); }
          if (tab.dialog_active == command.operation) tab.dialog_active.clear();
          self->finish_locked(command.operation, failure(human_changed ? "HUMAN_ACTIVITY" : "OWNERSHIP_CHANGED", "Command was cancelled before dispatch; observe again before continuing"), cancelled, "cancelled"); self->transfer_if_ready_locked(tab);
        } else {
          // A concurrent dispatch may already have committed this reservation.
          save_intent = true;
        }
      }
      if (save_intent) {
        try { self->flush_journal(); persisted = true; } catch (...) {}
        std::lock_guard lock(self->mutex);
        auto tab = self->tabs.find(tab_id); auto operation = self->operations.find(command.operation);
        auto worker = self->workers.find(command.session);
        if (tab != self->tabs.end() && operation != self->operations.end() && operation->second.result.is_null()) {
          const bool human_changed = self->human_paused_locked(tab->second) || tab->second.human_epoch != command.human_epoch;
          if (!persisted || self->stopping || tab->second.frozen || human_changed || tab->second.generation != command.generation || tab->second.owner != command.session || worker == self->workers.end() || !worker->second.connected || worker->second.attachment!=command.attachment) {
            if (tab->second.active == command.operation) { tab->second.active.clear(); tab->second.spawned_tabs.clear(); }
            if (tab->second.dialog_active == command.operation) tab->second.dialog_active.clear();
            self->finish_locked(command.operation, failure(!persisted ? "JOURNAL_UNAVAILABLE" : human_changed ? "HUMAN_ACTIVITY" : "OWNERSHIP_CHANGED", persisted ? "Command was cancelled before dispatch; observe again before continuing" : "Command was not dispatched because its recovery record could not be saved"), cancelled, persisted ? "cancelled" : "failed");
            self->transfer_if_ready_locked(tab->second);
          } else { dispatch = true; operation->second.started_at = std::chrono::steady_clock::now(); }
        }
      }
      deliver(std::move(cancelled));
      if (!dispatch) { {std::lock_guard lock(self->mutex);self->finish_callback_locked(command.session);} self->pump(tab_id); return; }
      auto permit = [self, tab_id, command] { return self->command_permit(tab_id, command); };
      try {
        if (command.method == "page.batch") self->batch_step(tab_id, command, std::make_shared<BatchProgress>(), done);
        else {
          auto engine_params = command.params;
          engine_params.erase("observeAfter");
          if (command.method == "page.click" || command.method == "page.key") {
            std::lock_guard lock(self->mutex);
            engine_params["trustedUploadsAllowed"] = self->effective(field(command.params, "clientId"), field(command.params, "workspaceId")).uploads;
          }
          self->engine.execute_guarded(command.method, engine_params, std::move(permit), done);
        }
      }
      catch (...) { done(failure("OUTCOME_UNKNOWN", "Engine dispatch ended unexpectedly; inspect operation status before retrying")); }
    });
    if(!posted)done(failure("DISPATCH_CANCELLED","Browser dispatcher stopped before this request could run"));
  }
  void on_event(const Json& event) {
    if (!event.is_object()) return;
    UiChange notification{this};
    std::vector<Delivery> output;
    std::string wake;
    {
      std::lock_guard lock(mutex);
      auto type = field(event, "type"); if (type.empty()) type = field(event, "event");
      const Json& data = event.contains("params") && event["params"].is_object() ? event["params"] : event;
      auto tab_id = field(data, "tabId"); auto tab = tabs.find(tab_id);
      if (type == "system.locked") { locked = data.value("locked", true); return; }
      if (type == "tab.created" && tab == tabs.end()) {
        auto workspace = field(data, "workspaceId"), opener = field(data, "openerTabId");
        if (!workspaces.contains(workspace) || tab_id.empty()) return;
        Tab created; created.workspace = workspace; created.owner = "human"; created.group = tab_id;
        workspaces.at(workspace).ready = !removed_workspaces.contains(workspace);
        auto parent = tabs.find(opener); if (parent != tabs.end() && parent->second.workspace == workspace) {
          created.owner = parent->second.owner; created.group = parent->second.group; created.generation = parent->second.generation;
          created.frozen = parent->second.frozen; created.pending_owner = parent->second.pending_owner;
          if (!removed_workspaces.contains(workspace) && !parent->second.active.empty() && !parent->second.active_post_observe &&
              !created.owner.empty() && created.owner == parent->second.owner) {
            parent->second.spawned_tabs.push_back(tab_id);
          }
        }
        if (removed_workspaces.contains(workspace)) { created.frozen = true; created.owner.clear(); created.pending_owner.reset(); }
        tabs.emplace(tab_id, std::move(created)); schedule_removals_locked(); return;
      }
      if (tab == tabs.end()) return;
      if (type == "tab.closed") {
        const auto group = tab->second.group;
        cancel_queued_locked(tab->second, output, "TAB_CLOSED");
        if (!tab->second.active.empty()) {
          if (tab->second.active_post_observe && tab->second.active_post_observe_result.is_object() &&
              tab->second.active_post_observe_result.contains("result") && tab->second.active_post_observe_result["result"].is_object()) {
            auto preserved = std::move(tab->second.active_post_observe_result);
            preserved["result"]["observationError"] = {{"code", "TAB_CLOSED"}, {"message", "Tab closed before post-action observation completed"}};
            if (removed_workspaces.contains(tab->second.workspace)) {
              preserved = removed_workspace_result(preserved);
            } else if (auto op_it = operations.find(tab->second.active); op_it != operations.end()) {
              auto worker = workers.find(op_it->second.session);
              if (worker == workers.end() || !clients.contains(worker->second.client) ||
                  !granted(worker->second.client, tab->second.workspace) ||
                  clients.at(worker->second.client).policy_epoch != tab->second.active_post_observe_policy_epoch) {
                preserved = failure("PERMISSION_CHANGED", "Permissions changed during this operation; page results are withheld. Inspect its recorded dispatch status before continuing.");
              }
            }
            finish_locked(tab->second.active, std::move(preserved), output);
          } else {
            finish_locked(tab->second.active, failure("OUTCOME_UNKNOWN", "Tab closed after dispatch"), output, "outcome_unknown");
          }
        }
        if (!tab->second.dialog_active.empty()) finish_locked(tab->second.dialog_active, failure("OUTCOME_UNKNOWN", "Tab closed while handling a dialog"), output, "outcome_unknown");
        tabs.erase(tab);
        for (auto& [id, member] : tabs) if (member.group == group) { transfer_if_ready_locked(member); break; }
      } else if (type == "tab.navigated") {
        tab->second.document = field(data, "documentId"); ++tab->second.state_epoch; tab->second.observations.clear(); tab->second.passkey_refused = false; tab->second.pending_chooser.reset();
      } else if (type == "passkey.refused") {
        tab->second.passkey_refused = true;
      } else if (type == "auth.protected") {
        tab->second.protected_auth = data.value("protected", true); tab->second.observations.clear(); tab->second.pending_chooser.reset();
      } else if (type == "file_chooser.opened") {
        const auto cid = field(data, "chooserId");
        const auto mode = field(data, "mode");
        const auto owner_session = field(data, "ownerSessionId");
        const auto owner_gen = data.value("ownershipGeneration", uint64_t{});
        const auto filters = data.contains("acceptFilters") && data["acceptFilters"].is_array() ? data["acceptFilters"] : Json::array();
        if (!cid.empty() && tab->second.owner == owner_session && tab->second.generation == owner_gen &&
            !tab->second.frozen && !tab->second.pending_owner && !tab->second.protected_auth && !human_paused_locked(tab->second)) {
          tab->second.pending_chooser = PendingChooser{cid, mode, owner_session, owner_gen, filters};
        } else if (!cid.empty()) {
          tab->second.pending_chooser.reset();
          pending_chooser_cancels.push_back(tab_id);
        }
      } else if (type == "file_chooser.closed") {
        const auto cid = field(data, "chooserId");
        if (tab->second.pending_chooser && (cid.empty() || tab->second.pending_chooser->chooser_id == cid)) {
          tab->second.pending_chooser.reset();
        }
      } else if (type == "human.input") {
        ++tab->second.state_epoch; ++tab->second.human_epoch; tab->second.human_busy = true;
        tab->second.human_pause_until.reset();
        tab->second.pending_chooser.reset();
        const auto until=data.find("pauseUntil");
        if (!data.value("busy",false) && until!=data.end() && until->is_number_integer() && until->get<int64_t>()>0) tab->second.human_pause_until=until->get<int64_t>();
        tab->second.observations.clear();
        cancel_queued_locked(tab->second, output, "HUMAN_ACTIVITY");
      } else if (type == "human.idle") {
        tab->second.human_busy = false; tab->second.human_pause_until.reset(); transfer_if_ready_locked(tab->second); wake = tab_id; ready_condition.notify_all();
      }
      check_ready_waiters_locked(output);
      cleanup_workers_locked();
      schedule_removals_locked();
    }
    deliver(std::move(output)); if (!wake.empty()) pump(wake);
  }
};

Broker::Broker(BrowserEngine& engine, std::filesystem::path root) : Broker(engine,std::move(root),Limits{}) {}
Broker::Broker(BrowserEngine& engine, std::filesystem::path root, Limits limits) : impl_(std::make_shared<Impl>(engine, std::move(root),limits)) {
  std::weak_ptr<Impl> weak = impl_; engine.set_event_sink([weak](const Json& event) { if (auto instance = weak.lock()) instance->on_event(event); });
}
Broker::~Broker() { stop_all(); impl_->engine.set_event_sink({}); impl_->shutdown_io(); }

void Broker::dispatch(const std::string& connection, const Json& request, Reply reply) {
  auto self = impl_;
  uint64_t trace_id{};
  try { trace_id=self->developer_trace.begin(connection,request); } catch(...) {}
  if(trace_id)reply=[weak=std::weak_ptr<Impl>(self),trace_id,target=std::move(reply)](Json value){
    try { if(auto owner=weak.lock())owner->developer_trace.finish(trace_id,value); } catch(...) {}
    target(std::move(value));
  };
  Impl::UiChange notification{self.get()};
  if (!request.is_object() || !request.contains("method") || !request["method"].is_string() || (request.contains("params") && !request["params"].is_object())) { reply(failure("INVALID_REQUEST", "Expected method and object params")); return; }
  const auto method = field(request, "method"); auto params = request.value("params", Json::object());
  // Strip broker-internal capability/routing fields so untrusted callers cannot spoof them.
  for (const char* internal_key : {"trustedPolicyEpoch", "trustedUploadsAllowed", "fileScopes", "restrictFileIds", "allowedFileIds", "grantedOrigin"}) {
    params.erase(internal_key);
  }
  if (method != "hello") params.erase("clientId");
  std::unique_lock lock(self->mutex);
  auto respond = [&](Json value) { lock.unlock(); reply(std::move(value)); };
  if (self->stopping) { respond(failure("STOPPED", "Browser control is stopped")); return; }
  if (method == "hello") {
    auto client = field(params, "clientId"), token = field(params, "token");
    auto it = self->clients.find(client);
    if (token.size() != 64 || it == self->clients.end() || !local_security::equal_secret(it->second.token_hash, local_security::sha256(token))) { respond(failure("UNAUTHORIZED", "Pair this client in the browser")); return; }
    if (self->connections.contains(connection) && self->connections.at(connection) != client) { respond(failure("CONNECTION_BOUND", "Open a separate connection for a different paired client")); return; }
    self->connections[connection] = client;
    auto limits=self->worker_limits_locked();limits["workers"]=self->limits.max_connected_workers;limits["tabs"]=Impl::max_tabs;limits["queuedPerTab"]=Impl::max_queue;
    respond(success({{"clientId", client}, {"protocolVersion", 1}, {"limits", std::move(limits)},{"clientPolicy",it->second.policy.json()}})); return;
  }
  if (method == "pair.request") {
    if (self->connections.contains(connection)) { respond(failure("CONNECTION_BOUND", "This connection is already authenticated")); return; }
    auto name = field(params, "name"); if (name.empty() || name.size() > 120) { respond(failure("INVALID_NAME", "Client name must contain 1 to 120 characters")); return; }
    if (self->pairings.size() >= 16) { respond(failure("CAPACITY_EXCEEDED", "Too many pending pairing requests")); return; }
    for (auto& [id, pending] : self->pairings) if (pending.connection == connection) { respond(failure("PAIRING_PENDING", "This connection already has a pending pairing")); return; }
    self->pairings.emplace(identifier("pair_"), Impl::Pairing{name, connection, std::move(reply)}); return;
  }
  auto authenticated = self->connections.find(connection);
  if (authenticated == self->connections.end()) { respond(failure("UNAUTHORIZED", "Authenticate the local adapter first")); return; }
  const auto client = authenticated->second;
  // Validate native syntax too. Unknown/foreign IDs share denial codes to
  // avoid revealing resources belonging to another principal.
  for (const auto* key : {"agentSessionId", "workspaceId", "tabId", "toSessionId", "folderId", "fileId", "chooserId", "accountId", "observationId", "operationId", "cursor", "elementRef", "fromRef", "toRef"}) {
    if (params.contains(key) && !valid_handle(params[key])) { respond(failure("INVALID_HANDLE", std::string(key) + " must be a nonempty opaque ID of at most 256 UTF-8 bytes without whitespace or control characters. Copy the returned handle exactly.")); return; }
  }
  if (method == "control.activity") {
    respond(success({{"tabs", self->activity_tabs_locked(client)}})); return;
  }
  if (method == "workers.list") {
    Json result = Json::array(); for (auto& [id, worker] : self->workers) if (worker.client == client) {auto row=self->worker_json(id,worker);row.erase("clientId");result.push_back(std::move(row));}
    respond(success({{"workers", result},{"limits",self->worker_limits_locked()},{"connectedWorkerCount",self->connected_workers_locked()},
      {"clientPolicy",self->clients.at(client).policy.json()},{"clientConnectedWorkerCount",self->client_workers(client)},{"clientAutomaticWorkspaceCount",self->client_workspaces(client)}})); return;
  }
  if (method == "workspaces.list") {
    Json result = Json::array(); for (auto& [id, workspace] : self->workspaces) if (self->granted(client, id)) result.push_back({{"workspaceId", id}, {"ready", workspace.ready},
      {"displayName",workspace.display_name},{"effectivePermissions",self->effective(client,id).json()},{"agentsCanCloseTabs",workspace.agents_close_tabs}});
    respond(success({{"workspaces", result}})); return;
  }
  if (method == "workspaces.share" || method == "workspaces.remove" || method == "workspace.remove") { respond(failure("HUMAN_REQUIRED", "Manage workspaces in the native browser")); return; }
  if (method == "workers.resume") {
    auto id = field(params, "agentSessionId"); auto worker = self->workers.find(id);
    if (worker == self->workers.end() || worker->second.client != client) { respond(failure("SESSION_DENIED", "Unknown or unauthorized worker")); return; }
    if(worker->second.retiring){respond(failure("SESSION_RETIRED","This worker is retiring and cannot resume"));return;}
    if (worker->second.connected && worker->second.connection != connection) { respond(failure("SESSION_CONNECTED", "Worker is attached to another live connection")); return; }
    if(!worker->second.connected && self->connected_workers_locked()>=self->limits.max_connected_workers){respond(failure("CAPACITY_EXCEEDED","Concurrent connected-worker limit reached; retire or disconnect a worker before resuming another"));return;}
    const auto& policy=self->clients.at(client).policy;
    if(!worker->second.connected&&policy.max_workers&&self->client_workers(client)>=policy.max_workers){respond(failure("CLIENT_LIMIT_EXCEEDED","This client's concurrent worker quota is full"));return;}
    if(!self->granted(client,worker->second.workspace)){respond(failure("WORKSPACE_DENIED","The worker's workspace access was revoked"));return;}
    if(!worker->second.connected)++worker->second.attachment;
    worker->second.connection = connection; worker->second.connected = true;
    respond(success({{"agentSessionId", id}, {"workspaceId", worker->second.workspace}, {"state","connected"},{"requiresAcquire", true}})); return;
  }
  if(method=="workers.retire") {
    const auto id=field(params,"agentSessionId");auto worker=self->workers.find(id);
    if(worker==self->workers.end() || worker->second.client!=client){respond(failure("SESSION_DENIED","Unknown or unauthorized worker"));return;}
    if(worker->second.connected && worker->second.connection!=connection){respond(failure("SESSION_CONNECTED","Worker is attached to another live connection"));return;}
    std::vector<Delivery> output;self->deactivate_worker_locked(id,true,output);self->cleanup_workers_locked();
    auto result=success({{"agentSessionId",id},{"status",self->workers.contains(id)?"retiring":"retired"}});
    lock.unlock();deliver(std::move(output));reply(std::move(result));return;
  }
  if (method == "workers.create") {
    self->cleanup_workers_locked();
    const auto& policy=self->clients.at(client).policy;
    if(policy.max_workers&&self->client_workers(client)>=policy.max_workers){respond(failure("CLIENT_LIMIT_EXCEEDED","This client's concurrent worker quota is full"));return;}
    if(self->connected_workers_locked()>=self->limits.max_connected_workers){respond(failure("CAPACITY_EXCEEDED","Concurrent connected-worker limit reached; retire or disconnect a worker before creating another"));return;}
    while(self->workers.size()>=Impl::max_retained_workers && self->evict_oldest_disconnected_locked()){}
    if(self->workers.size()>=Impl::max_retained_workers){respond(failure("WORKER_DRAIN_PRESSURE","Worker metadata is temporarily full of connected or draining sessions; wait for accepted operations to finish"));return;}
    auto name = field(params, "name"); if (name.size() > 120) { respond(failure("INVALID_NAME", "Worker name is too long")); return; }
    auto workspace = field(params, "workspaceId"); bool created = workspace.empty();
    if (created) {
      if(!policy.automatic_workspaces){respond(failure("WORKSPACE_CREATION_DENIED","Choose a natively shared workspace or enable automatic workspaces in Clients"));return;}
      if(policy.max_automatic_workspaces&&self->client_workspaces(client)>=policy.max_automatic_workspaces){respond(failure("CLIENT_LIMIT_EXCEEDED","This client's automatic workspace quota is full"));return;}
      workspace = identifier("ws_");Impl::Workspace value{{client},false};value.creator=client;
      value.display_name=name.empty()?"Workspace":name;value.access[client]=WorkspaceAccess::automatic(policy);
      self->workspaces.emplace(workspace,std::move(value));
    }
    else if (!self->granted(client, workspace)) { respond(failure("WORKSPACE_DENIED", "Workspace access has not been granted")); return; }
    auto session = identifier("agent_"); self->workers.emplace(session, Impl::Worker{client, connection, workspace, name});
    try { if(created)self->persist_locked(); } catch (...) { self->workers.erase(session); if (created) self->workspaces.erase(workspace); respond(failure("PERSIST_FAILED", "Cannot persist workspace grants")); return; }
    auto& created_worker=self->workers.at(session);++created_worker.callbacks;const auto attachment=created_worker.attachment;
    ++self->workspaces.at(workspace).pending_creates;
    const auto policy_epoch=self->clients.at(client).policy_epoch;
    lock.unlock();
    self->execute_safe("workspace.ensure", {{"workspaceId", workspace}}, [self, workspace, session, client, connection, attachment, policy_epoch, reply](Json value) {
      { std::lock_guard guard(self->mutex);
        if(value.value("ok",false) && self->workspaces.contains(workspace) && !self->removed_workspaces.contains(workspace))self->workspaces.at(workspace).ready=true;
        if(!self->worker_active_locked(session,client,connection,attachment))value=self->stale_worker_locked(session);
        else if(!self->granted(client,workspace)||self->clients.at(client).policy_epoch!=policy_epoch)value=failure("PERMISSION_CHANGED","Permissions changed while the worker was being initialized");
        else if(value.value("ok",false))value=success({{"agentSessionId",session},{"workspaceId",workspace},{"state","connected"}});
        else {auto& worker=self->workers.at(session);worker.connected=false;worker.retiring=true;}
        self->finish_callback_locked(session);
        self->finish_create_locked(workspace);
      }
      reply(std::move(value));
    }); return;
  }
  if (method == "operations.get") {
    auto id = field(params, "operationId");
    auto session = field(params, "agentSessionId");
    const Impl::Operation* found_op = nullptr;
    if (!session.empty()) {
      auto it = self->operations.find(operation_key(client, session, id));
      if (it != self->operations.end() && it->second.client == client) found_op = &it->second;
    } else {
      size_t matches = 0;
      for (const auto& [key, op] : self->operations) {
        if (op.client == client && op.public_id == id) {
          found_op = &op;
          if (++matches > 1) break;
        }
      }
      if (matches > 1) {
        respond(failure("OPERATION_AMBIGUOUS", "Multiple workers used this operationId; supply agentSessionId to disambiguate"));
        return;
      }
    }
    if (!found_op) { respond(failure("OPERATION_UNKNOWN", "Operation is unavailable; do not assume it was not dispatched")); return; }
    Json out{{"operationId", found_op->public_id}, {"state", found_op->state}, {"dispatchStatus", found_op->dispatched ? "dispatched" : "not_dispatched"}, {"response", found_op->result}};
    if (!found_op->session.empty()) out["agentSessionId"] = found_op->session;
    respond(success(std::move(out))); return;
  }
  auto session_id = field(params, "agentSessionId"); auto worker = self->workers.find(session_id);
  if (session_id.empty()) { respond(failure("INVALID_SCOPE", "This action requires an explicit agentSessionId returned by Xenon")); return; }
  if(worker!=self->workers.end() && worker->second.client==client && worker->second.retiring){respond(failure("SESSION_RETIRED","This worker is retiring and cannot accept requests"));return;}
  if (worker == self->workers.end() || worker->second.client != client) { respond(failure("SESSION_DENIED", "Unknown or unauthorized worker handle; use an agentSessionId returned for this paired client")); return; }
  if (!worker->second.connected) { respond(failure("SESSION_DISCONNECTED", "This client's worker is disconnected. Resume it explicitly before using its handles")); return; }
  if (worker->second.connection != connection) { respond(failure("SESSION_CONNECTION_MISMATCH", "This client's worker is attached to another connection. Route calls through its original connection")); return; }
  auto workspace_id = field(params, "workspaceId");
  if (workspace_id.empty()) { respond(failure("INVALID_SCOPE", "Supply the opaque workspaceId returned by Xenon, not a workspace name")); return; }
  if (!self->granted(client, workspace_id)) { respond(failure("WORKSPACE_DENIED", "Unknown or ungranted workspace handle; use xenon_workspaces to find this client's authorized IDs")); return; }
  if (!self->workspaces.at(workspace_id).ready) { respond(failure("WORKSPACE_NOT_READY", "Workspace is not initialized")); return; }
  if(!self->allowed(client,workspace_id,method)){respond(failure("PERMISSION_DENIED","This action is disabled by client or workspace permissions"));return;}
  const auto attachment=worker->second.attachment;
  const auto policy_epoch=self->clients.at(client).policy_epoch;
  params["trustedPolicyEpoch"]=policy_epoch;
  const auto access=self->workspace_access(client,workspace_id);
  params["fileScopes"]=Json::array({workspace_id});
  if(access.inherit_files)params["fileScopes"].push_back(client_file_scope(client));
  params["restrictFileIds"]=access.restrict_files;params["allowedFileIds"]=access.file_ids;
  if (method == "page.click" || method == "page.key" || method == "page.batch") {
    params["trustedUploadsAllowed"] = self->effective(client, workspace_id).uploads;
  }
  if (method == "auth.accounts") {
    const auto account_tab = field(params, "tabId"); auto account_tab_it = self->tabs.find(account_tab);
    if (account_tab_it == self->tabs.end() || account_tab_it->second.workspace != workspace_id) { respond(failure("TAB_DENIED", "Unknown tab in this workspace")); return; }
    params["clientId"] = client;++worker->second.callbacks; lock.unlock();
    self->execute_safe(method, params, [self, client, workspace_id, account_tab, session_id, connection, attachment, policy_epoch, reply](Json value) {
      {
        std::lock_guard guard(self->mutex); auto tab = self->tabs.find(account_tab);
        if (!self->clients.contains(client) || !self->granted(client, workspace_id)) value = failure("ACCESS_REVOKED", "Workspace access was revoked while the account list was pending");
        else if(self->clients.at(client).policy_epoch!=policy_epoch||!self->allowed(client,workspace_id,"auth.accounts"))value=failure("PERMISSION_CHANGED","Account permissions changed while listing accounts");
        else if(!self->worker_active_locked(session_id,client,connection,attachment))value=self->stale_worker_locked(session_id);
        else if (tab == self->tabs.end() || tab->second.workspace != workspace_id) value = failure("TAB_CLOSED", "Tab closed while listing accounts");
        else if (value.value("ok", false)) {
        Json filtered = Json::array();
        if (value.contains("result") && value["result"].is_object()) for (auto& account : value["result"].value("accounts", Json::array())) {
          if (!account.is_object()) continue;
          const auto id = field(account, "accountId"), origin = field(account, "origin");
          if(self->account_origin(client,workspace_id,id)==origin) {
            // Only this documented metadata crosses the credential boundary.
            filtered.push_back({{"accountId", id}, {"origin", origin}, {"label", field(account, "label")}});
          }
        }
        value = success({{"accounts", std::move(filtered)}});
        }
        self->finish_callback_locked(session_id);
      }
      reply(std::move(value));
    }); return;
  }
  if (method == "files.downloads" || method == "files.folders" || method == "files.list") {
    params["clientId"] = client;++worker->second.callbacks; lock.unlock();
    self->execute_safe(method, params, [self, client, workspace_id, session_id, connection, attachment, policy_epoch, method, reply](Json value) {
      { std::lock_guard guard(self->mutex); if (!self->clients.contains(client) || !self->granted(client, workspace_id)) value = failure("ACCESS_REVOKED", "Workspace access was revoked while file metadata was pending");
        else if(self->clients.at(client).policy_epoch!=policy_epoch||!self->allowed(client,workspace_id,method))value=failure("PERMISSION_CHANGED","File permissions changed while listing resources");
        else if(!self->worker_active_locked(session_id,client,connection,attachment))value=self->stale_worker_locked(session_id);
        self->finish_callback_locked(session_id);
      }
      reply(std::move(value));
    }); return;
  }
  if (method == "tabs.list") {
    Json result = Json::array(); for (auto& [id, tab] : self->tabs) if (tab.workspace == workspace_id) result.push_back(self->tab_json(id, tab, session_id));
    respond(success({{"tabs", result}})); return;
  }
  if (method == "tabs.create") {
    if (self->tabs.size() >= Impl::max_tabs) { respond(failure("CAPACITY_EXCEEDED", "Tab limit reached")); return; }
    auto url = params.value("url", std::string("about:blank")); if (!safe_web_url(url)) { respond(failure("URL_DENIED", "Only ordinary HTTP and HTTPS pages are allowed")); return; }
    auto id = identifier("tab_"); Impl::Tab tab; tab.workspace = workspace_id; tab.owner = session_id; tab.group = id; self->tabs.emplace(id, std::move(tab));
    ++worker->second.callbacks; ++self->workspaces.at(workspace_id).pending_creates;
    auto permit=[self,client,workspace_id,connection,attachment,session_id,policy_epoch]{std::lock_guard guard(self->mutex);return !self->stopping&&self->worker_active_locked(session_id,client,connection,attachment)&&self->clients.at(client).policy_epoch==policy_epoch&&self->allowed(client,workspace_id,"tabs.create");};
    lock.unlock(); self->execute_safe("tabs.create", {{"workspaceId", workspace_id}, {"tabId", id}, {"url", url}}, [self, id, client, workspace_id, connection, attachment, session_id, policy_epoch, reply](Json value) {
      { std::lock_guard guard(self->mutex); auto found = self->tabs.find(id);
        if(!value.value("ok",false))self->tabs.erase(id);
        else if(!self->granted(client,workspace_id))value=failure("ACCESS_REVOKED","Workspace access was revoked while the tab was being created");
        else if(!self->worker_active_locked(session_id,client,connection,attachment))value=self->stale_worker_locked(session_id);
        else if(self->clients.at(client).policy_epoch!=policy_epoch||!self->allowed(client,workspace_id,"tabs.create"))value=failure("PERMISSION_CHANGED","Permissions changed while the tab was being created");
        else value=found==self->tabs.end()?failure("TAB_CLOSED","Tab closed while being created"):success(self->tab_json(id,found->second,session_id));
        self->finish_callback_locked(session_id);
        self->finish_create_locked(workspace_id);
      }
      self->notify_ui();reply(std::move(value));
    },std::move(permit)); return;
  }
  auto tab_id = field(params, "tabId"); auto found = self->tabs.find(tab_id);
  if (tab_id.empty()) { respond(failure("INVALID_SCOPE", "This action requires an explicit tabId from xenon_tabs or xenon_tab_create")); return; }
  if (found != self->tabs.end() && found->second.workspace != workspace_id && self->granted(client, found->second.workspace)) { respond(failure("SCOPE_MISMATCH", "The supplied tabId belongs to a different authorized workspace. Reuse its matching workspaceId")); return; }
  if (found == self->tabs.end() || found->second.workspace != workspace_id) { respond(failure("TAB_DENIED", "Unknown tab in this workspace")); return; }
  auto& tab = found->second;
  if (method == "control.status") { respond(success(self->tab_json(tab_id, tab, session_id, true))); return; }
  if (method == "control.wait_ready") {
    int timeout_ms = 10000;
    if (const auto value = params.find("timeoutMs"); value != params.end()) {
      if (!value->is_number_integer()) { respond(failure("INVALID_REQUEST", "timeoutMs must be an integer between 100 and 30000")); return; }
      timeout_ms = std::clamp(value->get<int>(), 100, 30000);
    }
    bool wait_for_help = false;
    if (const auto value = params.find("waitForHelpResolution"); value != params.end()) {
      if (!value->is_boolean()) { respond(failure("INVALID_REQUEST", "waitForHelpResolution must be true or false")); return; }
      wait_for_help = value->get<bool>();
    }
    if (self->ready_satisfied_locked(tab, wait_for_help)) {
      respond(success({{"status", "ready"}, {"control", self->tab_json(tab_id, tab, session_id)}})); return;
    }
    if (self->ready_waiters.size() >= Impl::max_ready_waiters) {
      respond(failure("CAPACITY_EXCEEDED", "Too many pending readiness waiters")); return;
    }
    self->ready_waiters.push_back(Impl::ReadyWaiter{
      tab_id, client, workspace_id, session_id, connection, attachment, policy_epoch, wait_for_help,
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms), std::move(reply)});
    self->ready_condition.notify_one();
    return;
  }
  if (method == "attention.request" || method == "attention.clear") {
    // Metadata only: the native shell flashes the tab and may notify the
    // person. No browser command is sent and the page is not touched.
    auto generation = params.find("ownershipGeneration");
    if (generation == params.end() || !generation->is_number_integer() || generation->get<int64_t>() < 0 || generation->get<uint64_t>() != tab.generation) { respond(failure("OWNERSHIP_CHANGED", "Read control status and use the current ownershipGeneration")); return; }
    if (tab.owner != session_id) { respond(failure("NOT_OWNER", "Only the tab's current owner can ask for or withdraw the person's help")); return; }
    if (tab.pending_owner) { respond(failure("HANDOFF_PENDING", "Control of this tab is changing")); return; }
    if (tab.closing) { respond(failure("TAB_CLOSING", "The person using Xenon is closing this tab")); return; }
    if (method == "attention.clear") tab.attention.reset();
    else {
      std::string reason; bool persist{}; std::string kind;
      if (const auto value = params.find("reason"); value != params.end()) {
        if (!value->is_string() || !valid_attention_reason(value->get_ref<const std::string&>())) { respond(failure("INVALID_REASON", "Reason must be one line of 1 to 200 visible characters without control or invisible formatting characters")); return; }
        reason = value->get<std::string>();
      }
      if (const auto value = params.find("persist"); value != params.end()) {
        if (!value->is_boolean()) { respond(failure("INVALID_REQUEST", "persist must be true or false")); return; }
        persist = value->get<bool>();
      }
      if (const auto value = params.find("kind"); value != params.end()) {
        if (!value->is_string() || (value->get_ref<const std::string&>() != "help" && value->get_ref<const std::string&>() != "review")) {
          respond(failure("INVALID_REQUEST", "kind must be help or review")); return;
        }
        kind = value->get<std::string>();
      } else {
        kind = persist ? "review" : "help";
      }
      // Repeating an active request updates its note, kind and persistence
      // without notifying again.
      if (self->attention_active_locked(tab) && tab.attention->session == session_id && tab.attention->generation == tab.generation) {
        tab.attention->reason = std::move(reason); tab.attention->persist = persist; tab.attention->kind = std::move(kind);
      } else {
        tab.attention = Impl::Attention{session_id, client, std::move(reason), std::move(kind), tab.generation, worker->second.attachment, ++self->attention_sequence, false, persist};
      }
    }
    respond(success(self->tab_json(tab_id, tab, session_id))); return;
  }
  if (method == "control.acquire" || method == "control.release" || method == "control.handoff") {
    auto expected = params.find("expectedGeneration");
    if (expected == params.end() || !expected->is_number_integer() || expected->get<int64_t>() < 0 || expected->get<uint64_t>() != tab.generation) { respond(failure("OWNERSHIP_CHANGED", "Read control status before changing ownership")); return; }
    std::string recipient;
    if (method == "control.acquire") {
      if (!tab.owner.empty() && tab.owner != session_id) { respond(failure("TAB_OWNED", "Current owner must release or hand off this tab")); return; }
      recipient = session_id;
    } else {
      if (tab.owner != session_id) { respond(failure("NOT_OWNER", "Only the current owner can hand off control")); return; }
      if (method == "control.handoff") {
        recipient = field(params, "toSessionId"); auto target = self->workers.find(recipient);
        if (target == self->workers.end() || !target->second.connected || target->second.retiring || !self->granted(target->second.client, workspace_id)||!self->effective(target->second.client,workspace_id).interaction) { respond(failure("HANDOFF_DENIED", "Recipient needs a connected session and interactive workspace grant")); return; }
      }
    }
    if (tab.pending_owner) { respond(failure("HANDOFF_PENDING", "A handoff is already pending")); return; }
    std::vector<Delivery> output; self->begin_transfer_locked(tab, recipient, output, "OWNERSHIP_CHANGED");
    auto result = success(self->tab_json(tab_id, tab, session_id)); lock.unlock(); deliver(std::move(output)); reply(std::move(result)); return;
  }
  if (tab.protected_auth && (method == "page.observe" || method == "page.screenshot" || method == "page.inspect" || method == "page.wait")) { respond(failure("SENSITIVE_AUTH_IN_PROGRESS", "Detailed observations are paused during protected authentication")); return; }
  if (method == "page.wait") {
    if (self->human_paused_locked(tab)) { respond(failure("HUMAN_INPUT_PAUSED", "Human page input is active; wait for the pause to end before observing")); return; }
    if (!tab.active.empty() || !tab.dialog_active.empty() || tab.frozen) { respond(failure("TAB_BUSY", "Tab is executing input or changing owner")); return; }
    params["clientId"] = client; auto generation = tab.generation, epoch = tab.state_epoch;++worker->second.callbacks; lock.unlock();
    self->execute_safe(method, params, [self, client, workspace_id, tab_id, session_id, connection, attachment, policy_epoch, generation, epoch, method, reply](Json value) { self->complete_read(client, workspace_id, tab_id, session_id, connection, attachment, policy_epoch, generation, epoch, method, reply, std::move(value)); }); return;
  }
  if (read_commands.contains(method)) {
    if (self->human_paused_locked(tab)) { respond(failure("HUMAN_INPUT_PAUSED", "Human page input is active; wait for the pause to end before observing")); return; }
    if (!tab.active.empty() || !tab.dialog_active.empty() || tab.frozen) { respond(failure("TAB_BUSY", "Tab is executing input or changing owner")); return; }
    params["clientId"] = client; auto generation = tab.generation, epoch = tab.state_epoch;++worker->second.callbacks; lock.unlock();
    self->execute_safe(method, params, [self, client, workspace_id, tab_id, session_id, connection, attachment, policy_epoch, generation, epoch, method, reply](Json value) { self->complete_read(client, workspace_id, tab_id, session_id, connection, attachment, policy_epoch, generation, epoch, method, reply, std::move(value)); }); return;
  }
  if (!write_commands.contains(method)) { respond(failure("METHOD_UNSUPPORTED", "This browser capability is not implemented")); return; }
  if (method == "page.batch" && !valid_batch(params)) { respond(failure("INVALID_BATCH", "Supply 1–16 click/fill/select/check/hover/key/scroll steps, with only their required fields, within 64 KiB of UTF-8 JSON")); return; }
  if (method == "files.upload" && !file_chooser::valid_upload_params(params)) {
    respond(failure("INVALID_REQUEST", "Supply either observationId and elementRef with fileId, chooserId with fileId, or chooserId with cancel: true")); return;
  }
  if (params.contains("observeAfter") && (!observe_after_commands.contains(method) || !valid_observe_after(params))) {
    respond(failure("INVALID_REQUEST", "observeAfter is only supported on page interactions and batches with bounded text-only observation options")); return;
  }
  auto operation_id = field(params, "operationId"); if (operation_id.empty()) operation_id = identifier("op_");
  if (operation_id.size() > 160) { respond(failure("INVALID_OPERATION", "Operation ID is too long")); return; }
  params["operationId"] = operation_id; params["clientId"] = client;
  auto signature = method + "\n" + params.dump();
  const auto op_key = operation_key(client, session_id, operation_id);
  auto existing = self->operations.find(op_key);
  if (existing != self->operations.end()) {
    if (existing->second.client != client || (!existing->second.signature.empty() && existing->second.signature != signature)) { respond(failure("OPERATION_CONFLICT", "Operation ID was already used for a different command")); return; }
    if (!existing->second.result.is_null()) { respond(existing->second.result); return; }
    existing->second.waiters.push_back(std::move(reply)); return;
  }
  if (method == "tabs.close" && !self->agents_close_tabs_locked(workspace_id)) { respond(failure("TAB_CLOSE_DISABLED", "This workspace keeps agent tabs open for the person. Leave the tab open and tell the person about it, for example with xenon_attention")); return; }
  if (tab.owner != session_id || tab.frozen) { respond(failure("NOT_OWNER", "Acquire this tab before acting")); return; }
  if (tab.closing) { respond(failure("TAB_CLOSING", "The person using Xenon is closing this tab")); return; }
  if (self->human_paused_locked(tab)) { respond(failure("HUMAN_INPUT_PAUSED", "Human page input temporarily paused this tab; ownership is unchanged. Wait for idle, then observe again")); return; }
  if (!params.contains("ownershipGeneration") || !params["ownershipGeneration"].is_number_unsigned() || params["ownershipGeneration"].get<uint64_t>() != tab.generation) { respond(failure("OWNERSHIP_CHANGED", "Read control status and observe again")); return; }
  if (method == "auth.login" && self->locked) { respond(failure("VAULT_LOCKED", "Unlock the vault in the native browser")); return; }
  if (method == "auth.login") {
    const auto account = field(params, "accountId"); std::string origin;
    origin=self->account_origin(client,workspace_id,account);
    if (origin.empty()) { respond(failure("ACCOUNT_DENIED", "Grant this account to the client and workspace in the native browser")); return; }
    params["grantedOrigin"] = origin;
  }
  if (method == "page.navigate" && !safe_web_url(field(params, "url"))) { respond(failure("URL_DENIED", "Only ordinary HTTP and HTTPS pages are allowed")); return; }
  if (tab.human_epoch && method!="tabs.close" && method!="page.dialog" && !self->fresh_after_human_locked(tab,session_id)) {
    respond(failure("OBSERVATION_REQUIRED", "Human page activity invalidated prior evidence. Capture a fresh observation before continuing")); return;
  }
  if (target_commands.contains(method) && !(method == "files.upload" && params.contains("chooserId"))) {
    auto observed = tab.observations.find(session_id);
    if (observed == tab.observations.end() || observed->second.generation != tab.generation || observed->second.human_epoch != tab.human_epoch || observed->second.id != field(params, "observationId")) { respond(failure("OBSERVATION_REQUIRED", "Capture a fresh observation after acquiring this tab or human page activity")); return; }
  }
  if (method == "page.dialog" ? !tab.dialog_active.empty() : tab.queue.size() >= Impl::max_queue) { respond(failure("CAPACITY_EXCEEDED", "This tab's command queue or dialog reservation is full")); return; }
  size_t worker_pending{};
  for (auto& [id, candidate] : self->tabs) { if (candidate.owner == session_id) { if (!candidate.active.empty()) ++worker_pending; if (!candidate.dialog_active.empty()) ++worker_pending; } for (auto& item : candidate.queue) if (item.session == session_id) ++worker_pending; }
  if (worker_pending >= Impl::max_worker_pending) { respond(failure("CAPACITY_EXCEEDED", "This worker's outstanding command budget is full; allow other workers to make progress")); return; }
  while (self->operations.size() >= Impl::max_journal && !self->operation_order.empty()) {
    auto candidate = self->operation_order.front();
    if (candidate->second.result.is_null()) break;
    self->changed.erase(candidate->second.sequence);
    self->operation_order.pop_front(); self->operations.erase(candidate);
  }
  if (self->operations.size() >= Impl::max_journal) { respond(failure("CAPACITY_EXCEEDED", "Operation journal is full")); return; }
  Impl::Operation operation; operation.sequence = ++self->next_sequence; operation.public_id = operation_id; operation.client = client; operation.session = session_id; operation.tab = tab_id; operation.workspace = workspace_id; operation.method = method; operation.signature = signature; operation.waiters.push_back(std::move(reply));
  self->operation_order.push_back(self->operations.emplace(op_key, std::move(operation)).first);
  if (method == "page.dialog") {
    // A JavaScript dialog can hold the reply to the input which opened it.
    // Only the current unfrozen owner may use this single bounded side lane;
    // it is still journaled and included in the control-group input barrier.
    tab.dialog_active = op_key; self->operations.at(op_key).state = "pending_dispatch"; self->mark_changed(self->operations.at(op_key));
    ++worker->second.callbacks;
    Impl::Command command{op_key, session_id, method, tab.generation, attachment, tab.human_epoch, params};
    lock.unlock(); self->dispatch_command(tab_id, std::move(command)); return;
  }
  tab.queue.push_back({op_key, session_id, method, tab.generation, attachment, tab.human_epoch, params, tab.document});
  lock.unlock(); self->pump(tab_id);
}

void Broker::set_developer_mode(bool enabled) { impl_->developer_trace.enable(enabled); }
bool Broker::developer_mode_enabled() const { return impl_->developer_trace.enabled(); }
void Broker::clear_developer_trace() { impl_->developer_trace.clear(); }
Json Broker::developer_trace() const { return impl_->developer_trace.snapshot(); }

Json Broker::state() const {
  auto self = impl_; std::lock_guard lock(self->mutex);
  Json result{{"clients", Json::array()}, {"pendingRevocations", Json::array()}, {"pairings", Json::array()}, {"workers", Json::array()}, {"workspaces", Json::array()}, {"tabs", Json::array()}, {"accountGrants", Json::array()}, {"stopped", self->stopping}};
  for (auto& [id, client] : self->clients) {
    bool connected=std::any_of(self->connections.begin(),self->connections.end(),[&](const auto& entry){return entry.second==id;});
    result["clients"].push_back({{"clientId", id}, {"name", client.name},{"connected",connected},{"policy",client.policy.json()},
      {"connectedWorkers",self->client_workers(id)},{"automaticWorkspaces",self->client_workspaces(id)}});
  }
  for (auto& [id, name] : self->pending_revocations) result["pendingRevocations"].push_back({{"clientId", id}, {"name", name}});
  for (auto& [id, pair] : self->pairings) result["pairings"].push_back({{"requestId", id}, {"name", pair.name}});
  for (auto& [id, worker] : self->workers) result["workers"].push_back(self->worker_json(id,worker));
  result["limits"]=self->worker_limits_locked();result["connectedWorkerCount"]=self->connected_workers_locked();
  for (auto& [id, workspace] : self->workspaces) {
    Json row{{"workspaceId", id}, {"clientIds", workspace.clients}, {"ready", workspace.ready}, {"private", workspace.private_mode}, {"removing", workspace.removing}};
    row["displayName"]=workspace.display_name;row["createdByClientId"]=workspace.creator;row["agentsCanCloseTabs"]=workspace.agents_close_tabs;row["access"]=Json::object();
    for(const auto& [client,access]:workspace.access){row["access"][client]=access.json();row["access"][client]["effectivePermissions"]=self->effective(client,id).json();}
    if (workspace.removing) row["removalStatus"] = workspace.removal_retry ? "retry" : workspace.removal_active ? "closing" : "draining";
    if (!workspace.removal_error.empty()) row["removalError"] = workspace.removal_error;
    result["workspaces"].push_back(std::move(row));
  }
  for (auto& [id, tab] : self->tabs) result["tabs"].push_back(self->tab_json(id, tab));
  for (auto& grant : self->account_grants) result["accountGrants"].push_back({{"clientId", grant.client}, {"workspaceId", grant.workspace}, {"accountId", grant.account}, {"origin", grant.origin}});
  return result;
}
Json Broker::recent_activity() const {
  std::lock_guard lock(impl_->mutex);
  Json rows = Json::array();
  for (const auto& row : impl_->recent_activity)
    if (impl_->workspaces.contains(field(row,"workspaceId")) && !impl_->removed_workspaces.contains(field(row,"workspaceId")))
      rows.push_back(row);
  return rows;
}
bool Broker::approve_pairing(const std::string& id) {
  std::string unused;
  return approve_impl(id, {}, false, unused);
}
std::string Broker::approve_setup(const std::string& id, const std::string& name, bool interaction) {
  std::string workspace;
  if (name.empty() || !approve_impl(id, name, interaction, workspace)) return {};
  return workspace;
}
bool Broker::approve_impl(const std::string& id, const std::string& expected_name, bool interaction, std::string& workspace) {
  Impl::UiChange notification{impl_.get()};
  auto self = impl_; Reply reply; Json result;
  { std::lock_guard lock(self->mutex); auto pair = self->pairings.find(id); if (pair == self->pairings.end()) return false;
    auto client = identifier("client_"), token = local_security::random_hex(32);
    ClientPolicy policy;
    if (!expected_name.empty()) {
      if (self->stopping || pair->second.name != expected_name) return false;
      for (const auto& [other_id, other] : self->pairings)
        if (other_id != id && other.name == expected_name) return false;
      policy.capabilities.interaction = interaction;
      workspace = identifier("ws_");
      Impl::Workspace isolated{{client}, false};
      isolated.display_name = expected_name;
      isolated.agents_close_tabs = false;
      isolated.access[client].capabilities.interaction = interaction;
      self->workspaces.emplace(workspace, std::move(isolated));
    }
    self->clients.emplace(client, Impl::Client{pair->second.name, local_security::sha256(token), policy});
    try { self->persist_locked(); } catch (...) {
      self->clients.erase(client);
      if (!workspace.empty()) self->workspaces.erase(workspace);
      return false;
    }
    self->connections[pair->second.connection] = client; reply = std::move(pair->second.reply); self->pairings.erase(pair);
    result = success({{"clientId", client}, {"token", token}});
  } if (reply) reply(std::move(result)); return true;
}
bool Broker::deny_pairing(const std::string& id) {
  Impl::UiChange notification{impl_.get()};
  Reply reply; { std::lock_guard lock(impl_->mutex); auto found = impl_->pairings.find(id); if (found == impl_->pairings.end()) return false; reply = std::move(found->second.reply); impl_->pairings.erase(found); }
  if (reply) reply(failure("PAIRING_DENIED", "Pairing was declined in the browser")); return true;
}
bool Broker::share_workspace(const std::string& workspace, const std::string& client) {
  Impl::UiChange notification{impl_.get()};
  std::lock_guard lock(impl_->mutex); auto found = impl_->workspaces.find(workspace); if (found == impl_->workspaces.end() || impl_->removed_workspaces.contains(workspace) || found->second.private_mode || !impl_->clients.contains(client)) return false;
  bool inserted = found->second.clients.insert(client).second;
  if(inserted)found->second.access[client]=WorkspaceAccess{};
  try { impl_->persist_locked(); } catch (...) { if (inserted){found->second.clients.erase(client);found->second.access.erase(client);} return false; } return true;
}
bool Broker::configure_client(const std::string& client,const ClientPolicy& policy) {
  if(!policy.valid())return false;
  Impl::UiChange notification{impl_.get()};std::vector<Delivery> output;
  {std::lock_guard lock(impl_->mutex);auto found=impl_->clients.find(client);if(found==impl_->clients.end())return false;
    const auto old=found->second.policy;found->second.policy=policy;
    try{impl_->persist_locked();}catch(...){found->second.policy=old;return false;}
    impl_->invalidate_policy_locked(client,output);
  }deliver(std::move(output));return true;
}
bool Broker::configure_workspace_client(const std::string& workspace,const std::string& client,std::optional<WorkspaceAccess> access) {
  Impl::UiChange notification{impl_.get()};std::vector<Delivery> output;
  {std::lock_guard lock(impl_->mutex);auto found=impl_->workspaces.find(workspace);
    if(found==impl_->workspaces.end()||found->second.private_mode||impl_->removed_workspaces.contains(workspace)||!impl_->clients.contains(client))return false;
    const auto old=found->second.access;const auto old_clients=found->second.clients;const auto old_accounts=impl_->account_grants;
    if(access){found->second.clients.insert(client);found->second.access[client]=*access;}
    else {found->second.clients.erase(client);found->second.access.erase(client);}
    if(!access)std::erase_if(impl_->account_grants,[&](const auto& grant){return grant.client==client&&grant.workspace==workspace;});
    try{impl_->persist_locked();}catch(...){found->second.access=old;found->second.clients=old_clients;impl_->account_grants=old_accounts;return false;}
    impl_->invalidate_policy_locked(client,output);impl_->persist_async();
  }deliver(std::move(output));return true;
}
bool Broker::rename_workspace(const std::string& workspace,const std::string& name) {
  if(!valid_workspace_name(name))return false;
  Impl::UiChange notification{impl_.get()};std::lock_guard lock(impl_->mutex);auto found=impl_->workspaces.find(workspace);
  if(found==impl_->workspaces.end()||impl_->removed_workspaces.contains(workspace))return false;
  auto old=found->second.display_name;found->second.display_name=name;
  try{impl_->persist_locked();}catch(...){found->second.display_name=old;return false;}return true;
}
bool Broker::set_agents_close_tabs(const std::string& workspace,bool allowed) {
  Impl::UiChange notification{impl_.get()};std::lock_guard lock(impl_->mutex);auto found=impl_->workspaces.find(workspace);
  if(found==impl_->workspaces.end()||found->second.removing||impl_->removed_workspaces.contains(workspace))return false;
  const auto old=found->second.agents_close_tabs;found->second.agents_close_tabs=allowed;
  try{impl_->persist_locked();}catch(...){found->second.agents_close_tabs=old;return false;}return true;
}
bool Broker::grant_client_account(const std::string& client,const std::string& account,const std::string& origin) {
  if(account.empty()||account.size()>160||!exact_https_origin(origin))return false;
  Impl::UiChange notification{impl_.get()};std::lock_guard lock(impl_->mutex);if(!impl_->clients.contains(client))return false;
  for(const auto& grant:impl_->account_grants)if(grant.client==client&&grant.workspace.empty()&&grant.account==account&&grant.origin==origin)return true;
  impl_->account_grants.push_back({client,"",account,origin});
  try{impl_->persist_locked();}catch(...){impl_->account_grants.pop_back();return false;}return true;
}
bool Broker::revoke_account(const std::string& client,const std::string& workspace,const std::string& account) {
  Impl::UiChange notification{impl_.get()};std::vector<Delivery> output;bool saved=true;
  {std::lock_guard lock(impl_->mutex);std::erase_if(impl_->account_grants,[&](const auto& grant){return grant.client==client&&grant.workspace==workspace&&grant.account==account;});
    impl_->invalidate_policy_locked(client,output);try{impl_->persist_locked();}catch(...){saved=false;}}
  deliver(std::move(output));return saved;
}
void Broker::resource_changed(const std::string& client) {
  Impl::UiChange notification{impl_.get()};std::vector<Delivery> output;
  {std::lock_guard lock(impl_->mutex);if(client.empty()){for(const auto& [id,value]:impl_->clients)impl_->invalidate_policy_locked(id,output);}else impl_->invalidate_policy_locked(client,output);}
  deliver(std::move(output));
}
bool Broker::human_controls(const std::string& id) const {
  std::lock_guard lock(impl_->mutex);auto tab=impl_->tabs.find(id);
  return tab!=impl_->tabs.end()&&!impl_->removed_workspaces.contains(tab->second.workspace)&&!tab->second.frozen&&
    tab->second.owner=="human"&&!tab->second.pending_owner;
}
bool Broker::chooser_owner_status(const std::string& id, const std::string& session_id,
                                  uint64_t generation, bool& uploads_allowed) const {
  uploads_allowed = false;
  std::lock_guard lock(impl_->mutex);
  if (impl_->stopping || session_id.empty()) return false;
  auto tab = impl_->tabs.find(id);
  if (tab == impl_->tabs.end() || impl_->removed_workspaces.contains(tab->second.workspace) ||
      tab->second.closing || tab->second.frozen || tab->second.pending_owner ||
      tab->second.protected_auth || impl_->human_paused_locked(tab->second) ||
      tab->second.owner != session_id || tab->second.generation != generation) {
    return false;
  }
  auto worker = impl_->workers.find(session_id);
  if (worker == impl_->workers.end() || !worker->second.connected || worker->second.retiring ||
      !impl_->clients.contains(worker->second.client) || !impl_->granted(worker->second.client, tab->second.workspace)) {
    return false;
  }
  uploads_allowed = impl_->effective(worker->second.client, tab->second.workspace).uploads;
  return true;
}
bool Broker::allow_download(const std::string& id) const {
  std::lock_guard lock(impl_->mutex);auto tab=impl_->tabs.find(id);
  if(tab==impl_->tabs.end()||impl_->removed_workspaces.contains(tab->second.workspace)||tab->second.protected_auth)return false;
  if(tab->second.owner=="human")return true;
  auto worker=impl_->workers.find(tab->second.owner);
  return !impl_->stopping&&worker!=impl_->workers.end()&&worker->second.connected&&!worker->second.retiring&&
    impl_->effective(worker->second.client,tab->second.workspace).downloads;
}
void Broker::set_ui_state_callback(std::function<void()> callback) {std::lock_guard lock(impl_->mutex);impl_->ui_state_callback=std::move(callback);}
void Broker::set_account_directory(AccountDirectory directory) {
  Impl::UiChange notification{impl_.get()};std::vector<Delivery> output;
  {std::lock_guard lock(impl_->mutex);impl_->account_directory=std::move(directory);
    for(const auto& [id,value]:impl_->clients)impl_->invalidate_policy_locked(id,output);}
  deliver(std::move(output));
}
std::vector<std::string> Broker::account_clients(const std::string& workspace,const std::string& account) const {
  std::lock_guard lock(impl_->mutex);std::vector<std::string> result;
  if(account.empty()||!impl_->workspaces.contains(workspace)||impl_->removed_workspaces.contains(workspace))return result;
  for(const auto& [id,client]:impl_->clients)if(impl_->granted(id,workspace)&&!impl_->account_origin(id,workspace,account).empty())result.push_back(id);
  return result;
}
bool Broker::grant_account(const std::string& client, const std::string& workspace, const std::string& account, const std::string& origin) {
  if (account.empty() || account.size() > 160 || !exact_https_origin(origin)) return false;
  std::lock_guard lock(impl_->mutex); if (!impl_->granted(client, workspace)) return false;
  for (auto& grant : impl_->account_grants) if (grant.client == client && grant.workspace == workspace && grant.account == account && grant.origin == origin) return true;
  impl_->account_grants.push_back({client, workspace, account, origin});
  try { impl_->persist_locked(); } catch (...) { impl_->account_grants.pop_back(); return false; } return true;
}
Broker::RevocationStatus Broker::revoke_client(const std::string& client) {
  Impl::UiChange notification{impl_.get()};
  std::vector<std::string> connections;
  auto status = RevocationStatus::pending;
  { std::lock_guard lock(impl_->mutex);
    auto found = impl_->clients.find(client);
    if (found == impl_->clients.end() && !impl_->pending_revocations.contains(client)) return RevocationStatus::missing;
    if (found != impl_->clients.end()) {
      impl_->pending_revocations[client] = found->second.name;
      impl_->clients.erase(found);
    }
    for (auto& [id, workspace] : impl_->workspaces){workspace.clients.erase(client);workspace.access.erase(client);}
    std::erase_if(impl_->account_grants, [&](auto& grant) { return grant.client == client; });
    for (auto& [id, owner] : impl_->connections) if (owner == client) connections.push_back(id);
    try {
      impl_->persist_locked(); impl_->pending_revocations.erase(client); status = RevocationStatus::durable;
    } catch (...) { /* Keep denial active and expose the unsaved revocation for retry. */ }
  }
  for (auto& connection : connections) disconnect(connection);
  return status;
}
std::vector<std::string> Broker::removed_workspaces() const {
  std::lock_guard lock(impl_->mutex);
  return {impl_->removed_workspaces.begin(), impl_->removed_workspaces.end()};
}
void Broker::remove_workspace(const std::string& id, Reply reply) {
  Impl::UiChange notification{impl_.get()};
  auto self = impl_; std::vector<Delivery> output;
  {
    std::lock_guard lock(self->mutex);
    if (id == "native-default") {
      output.emplace_back(std::move(reply), failure("WORKSPACE_PROTECTED", "Personal is the browser's default workspace and cannot be removed. Remove another workspace instead."));
    } else if (self->stopping) {
      output.emplace_back(std::move(reply), failure("STOPPED", "Browser control is stopped; saved removals will be cleaned up at the next start"));
    } else if (auto found = self->workspaces.find(id); found != self->workspaces.end()) {
      auto& workspace = found->second;
      bool durable = workspace.removing;
      if (!durable) {
        self->removed_workspaces.insert(id);
        // A single atomic recovery record removes grants and adds the marker.
        // No live authorization or engine state changes until it is durable.
        try { self->persist_locked(); durable = true; }
        catch (...) {
          self->removed_workspaces.erase(id);
          output.emplace_back(std::move(reply), failure("PERSISTENCE_FAILED", "Workspace was not removed because its recovery record could not be saved. Retry after storage is available."));
        }
      }
      if (durable) {
        workspace.removing = true; workspace.ready = false;
        workspace.removal_retry = false; workspace.removal_error.clear();
        workspace.removal_waiters.push_back(std::move(reply)); workspace.clients.clear();
        std::erase_if(self->account_grants, [&](const auto& grant) { return grant.workspace == id; });
        for (auto& [operation_id, operation] : self->operations) {
          if (operation.workspace == id && !operation.result.is_null()) operation.result = removed_workspace_result(operation.result);
        }
        std::vector<std::string> retired;
        for (const auto& [session, worker] : self->workers) if (worker.workspace == id && !worker.retiring) retired.push_back(session);
        for (const auto& session : retired) self->deactivate_worker_locked(session, true, output);
        std::set<std::string> groups;
        for (auto& [tab_id, tab] : self->tabs) if (tab.workspace == id && groups.insert(tab.group).second)
          self->begin_transfer_locked(tab, "", output, "WORKSPACE_REMOVED");
        self->cleanup_workers_locked(); self->schedule_removals_locked();
      }
    } else {
      output.emplace_back(std::move(reply), self->removed_workspaces.contains(id)
        ? success({{"workspaceId", id}, {"status", "removed"}, {"profileCleanup", "next_start"}})
        : failure("WORKSPACE_UNKNOWN", "Workspace is no longer available"));
    }
  }
  deliver(std::move(output));
}
void Broker::human_acquire(const std::string& id) {
  Impl::UiChange notification{impl_.get()};
  std::vector<Delivery> output; { std::lock_guard lock(impl_->mutex); auto found = impl_->tabs.find(id); if (found == impl_->tabs.end()) return;
    if (impl_->removed_workspaces.contains(found->second.workspace)) return;
    impl_->begin_transfer_locked(found->second, "human", output, "HUMAN_CONTROL");
  } deliver(std::move(output));
}
void Broker::human_release(const std::string& id, const std::string& session) {
  Impl::UiChange notification{impl_.get()};
  std::vector<Delivery> output; { std::lock_guard lock(impl_->mutex); auto found = impl_->tabs.find(id); auto target = impl_->workers.find(session);
  if (found == impl_->tabs.end() || found->second.owner != "human" || target == impl_->workers.end() || !target->second.connected || target->second.retiring || !impl_->granted(target->second.client, found->second.workspace)||!impl_->effective(target->second.client,found->second.workspace).interaction) return;
  impl_->begin_transfer_locked(found->second, session, output, "OWNERSHIP_CHANGED"); } deliver(std::move(output));
}
void Broker::attention_seen(const std::string& id) {
  Impl::UiChange notification{impl_.get()};
  std::lock_guard lock(impl_->mutex); auto found = impl_->tabs.find(id);
  if (found != impl_->tabs.end() && impl_->attention_active_locked(found->second)) found->second.attention->seen = true;
}
void Broker::dismiss_attention(const std::string& id) {
  Impl::UiChange notification{impl_.get()};
  std::lock_guard lock(impl_->mutex); auto found = impl_->tabs.find(id);
  if (found != impl_->tabs.end()) { found->second.attention.reset(); impl_->ready_condition.notify_all(); }
}
void Broker::set_human_help_hold(const std::string& id, bool hold) {
  Impl::UiChange notification{impl_.get()};
  std::vector<Delivery> output;
  bool wake{};
  {
    std::lock_guard lock(impl_->mutex);
    auto found = impl_->tabs.find(id);
    if (found == impl_->tabs.end()) return;
    auto& tab = found->second;
    if (hold) {
      if (!impl_->attention_active_locked(tab) && !tab.human_busy) return;
      tab.human_help_hold = true;
      tab.human_pause_until.reset();
      ++tab.state_epoch;
      ++tab.human_epoch;
      tab.observations.clear();
      impl_->cancel_chooser_locked(id, tab);
      impl_->cancel_queued_locked(tab, output, "HUMAN_ACTIVITY");
    } else if (tab.human_help_hold) {
      tab.human_help_hold = false;
      impl_->transfer_if_ready_locked(tab);
      impl_->schedule_removals_locked();
      wake = true;
    }
    impl_->ready_condition.notify_all();
  }
  deliver(std::move(output));
  if (wake) impl_->pump(id);
}
void Broker::complete_human_help(const std::string& id) {
  Impl::UiChange notification{impl_.get()};
  bool wake{};
  {
    std::lock_guard lock(impl_->mutex);
    auto found = impl_->tabs.find(id);
    if (found == impl_->tabs.end()) return;
    auto& tab = found->second;
    tab.attention.reset();
    tab.human_help_hold = false;
    tab.human_busy = false;
    tab.human_pause_until.reset();
    ++tab.state_epoch;
    ++tab.human_help_resolved_epoch;
    if (tab.human_epoch == 0) ++tab.human_epoch;
    tab.observations.clear();
    impl_->transfer_if_ready_locked(tab);
    impl_->schedule_removals_locked();
    impl_->ready_condition.notify_all();
    wake = true;
  }
  if (wake) impl_->pump(id);
}
void Broker::set_connection_event_sink(ConnectionEventSink sink) {
  std::lock_guard lock(impl_->mutex);
  impl_->connection_event_sink = std::move(sink);
  impl_->last_pushed_activity.clear();
}
void Broker::close_tabs(const std::vector<std::string>& ids, Reply reply) {
  Impl::UiChange notification{impl_.get()};
  auto self = impl_; std::vector<Delivery> output; bool empty{};
  auto request = std::make_shared<Impl::CloseRequest>(); request->reply = std::move(reply);
  {
    std::lock_guard lock(self->mutex);
    for (const auto& id : ids) { auto found = self->tabs.find(id); if (found != self->tabs.end() && !self->removed_workspaces.contains(found->second.workspace)) request->tabs.insert(id); }
    std::set<std::string> groups; for (const auto& id : request->tabs) groups.insert(self->tabs.at(id).group);
    for (const auto& group : groups) {
      // A control group closed in full is claimed for the human, so its agent
      // input drains and nothing new dispatches. A partly closed group keeps
      // its owner; only the closing members drop and refuse queued work.
      const bool whole = std::all_of(self->tabs.begin(), self->tabs.end(), [&](const auto& item) { return item.second.group != group || request->tabs.contains(item.first); });
      for (auto& [id, tab] : self->tabs) if (tab.group == group && request->tabs.contains(id)) { tab.closing = true; self->cancel_queued_locked(tab, output, "TAB_CLOSED"); }
      if (whole) for (auto& [id, tab] : self->tabs) if (tab.group == group) { self->begin_transfer_locked(tab, "human", output, "TAB_CLOSED"); break; }
    }
    empty = request->tabs.empty();
    if (!empty) { self->close_requests.push_back(request); self->schedule_removals_locked(); }
  }
  deliver(std::move(output));
  if (empty && request->reply) request->reply(success({{"closed", 0}}));
}
void Broker::close_workspace_tabs(const std::string& workspace, Reply reply) {
  std::vector<std::string> ids; bool available{};
  {
    std::lock_guard lock(impl_->mutex);
    const auto found = impl_->workspaces.find(workspace);
    available = found != impl_->workspaces.end() && !found->second.removing && !impl_->removed_workspaces.contains(workspace);
    if (available) for (const auto& [id, tab] : impl_->tabs) if (tab.workspace == workspace) ids.push_back(id);
  }
  if (!available) { reply(failure("WORKSPACE_UNAVAILABLE", "Select an available workspace")); return; }
  close_tabs(ids, std::move(reply));
}
std::string Broker::tab_move_blocker(const std::string& tab_id, const std::string& workspace) const {
  std::lock_guard lock(impl_->mutex);
  return impl_->move_blocker_locked(tab_id, workspace);
}
void Broker::move_tab_to_workspace(const std::string& tab_id, const std::string& workspace, const std::string& url, Reply reply) {
  if (!safe_web_url(url)) { reply(failure("URL_DENIED", "Only ordinary web pages can move between workspaces")); return; }
  {
    std::lock_guard lock(impl_->mutex);
    const auto blocker = impl_->move_blocker_locked(tab_id, workspace);
    if (!blocker.empty()) { reply(failure(blocker, Impl::move_blocker_message(blocker))); return; }
  }
  std::weak_ptr<Impl> weak = impl_;
  open_human_tab(workspace, url, [weak, tab_id, workspace, reply](Json opened) {
    auto self = weak.lock();
    if (!self || !opened.value("ok", false)) { reply(std::move(opened)); return; }
    bool close{};
    {
      // The person or an agent may have changed the original while the copy
      // opened. Close it only if moving is still permitted; never close a tab
      // an agent has started controlling.
      std::lock_guard lock(self->mutex);
      close = self->move_blocker_locked(tab_id, workspace).empty();
    }
    auto result = opened.value("result", Json::object());
    result["movedFromTabId"] = tab_id; result["originalClosed"] = close;
    if (close) self->execute_safe("tabs.close_native", {{"tabIds", Json::array({tab_id})}, {"force", false}}, [](Json) {});
    reply(success(std::move(result)));
  });
}
void Broker::disconnect(const std::string& connection) {
  Impl::UiChange notification{impl_.get()};
  std::vector<Delivery> output; { std::lock_guard lock(impl_->mutex); impl_->connections.erase(connection);
    for (auto it = impl_->pairings.begin(); it != impl_->pairings.end();) { if (it->second.connection == connection) it = impl_->pairings.erase(it); else ++it; }
    std::vector<std::string> sessions;for(const auto& [id,worker]:impl_->workers)if(worker.connection==connection && worker.connected)sessions.push_back(id);
    for(const auto& id:sessions)impl_->deactivate_worker_locked(id,false,output);
    impl_->cleanup_workers_locked();
  } deliver(std::move(output));
}
void Broker::stop_all() {
  Impl::UiChange notification{impl_.get()};
  std::vector<Delivery> output; { std::lock_guard lock(impl_->mutex); impl_->stopping = true;
    std::set<std::string> groups;
    for (auto& [id, tab] : impl_->tabs) if (groups.insert(tab.group).second) impl_->begin_transfer_locked(tab, "human", output, "STOPPED");
    for (auto& [id, pair] : impl_->pairings) output.emplace_back(std::move(pair.reply), failure("STOPPED", "Browser control stopped")); impl_->pairings.clear();
    for (auto& [id, workspace] : impl_->workspaces) {
      for (auto& waiter : workspace.removal_waiters) output.emplace_back(std::move(waiter), failure("REMOVAL_PENDING_RESTART", "Workspace removal is saved and will finish during the next browser start"));
      workspace.removal_waiters.clear();
    }
    impl_->check_ready_waiters_locked(output);
    impl_->ready_condition.notify_all();
  } deliver(std::move(output));
}
void Broker::open_human_workspace(const std::string& url, Reply reply, bool private_mode, const std::string& name) { open_human_workspace_impl(url, std::move(reply), private_mode, false,name); }
void Broker::open_initial_human_workspace(const std::string& url, Reply reply) { open_human_workspace_impl(url, std::move(reply), false, true); }
void Broker::open_human_tab(const std::string& workspace,const std::string& url,Reply reply) {
  if(!safe_web_url(url)){reply(failure("URL_DENIED","Only ordinary web pages are allowed"));return;}
  auto self=impl_;Impl::UiChange notification{self.get()};const auto id=identifier("tab_");
  bool unavailable=false;
  {std::lock_guard lock(self->mutex);auto found=self->workspaces.find(workspace);
    unavailable=found==self->workspaces.end()||self->removed_workspaces.contains(workspace)||self->tabs.size()>=Impl::max_tabs;
    if(!unavailable){Impl::Tab tab;tab.workspace=workspace;tab.owner="human";tab.group=id;self->tabs.emplace(id,std::move(tab));++found->second.pending_creates;}
  }
  if(unavailable){reply(failure("WORKSPACE_UNAVAILABLE","Select an available workspace with room for a new tab"));return;}
  self->execute_safe("workspace.ensure",{{"workspaceId",workspace}},[self,workspace,id,url,reply](Json ready){
    {std::lock_guard lock(self->mutex);if(self->removed_workspaces.contains(workspace))ready=failure("WORKSPACE_REMOVED","Workspace was removed");
      if(!ready.value("ok",false)){self->tabs.erase(id);self->finish_create_locked(workspace);}else self->workspaces.at(workspace).ready=true;}
    if(!ready.value("ok",false)){reply(std::move(ready));return;}
    self->execute_safe("tabs.create",{{"workspaceId",workspace},{"tabId",id},{"url",url},{"nativeHuman",true}},[self,workspace,id,reply](Json value){
      {std::lock_guard lock(self->mutex);if(!value.value("ok",false))self->tabs.erase(id);self->finish_create_locked(workspace);}
      self->notify_ui();reply(std::move(value));
    });
  });
}
void Broker::open_human_workspace_impl(const std::string& url, Reply reply, bool private_mode, bool initial, const std::string& name) {
  Impl::UiChange notification{impl_.get()};
  if (!safe_web_url(url)) { reply(failure("URL_DENIED", "Only ordinary web pages are allowed")); return; }
  if(!name.empty()&&!valid_workspace_name(name)){reply(failure("INVALID_NAME","Workspace names must contain at most 80 characters and no control characters"));return;}
  auto self = impl_; auto workspace = initial ? std::string("native-default") : identifier("ws_"), id = identifier("tab_");
  Json rejected;
  {
    std::lock_guard lock(self->mutex);
    if (self->stopping || self->removed_workspaces.contains(workspace)) rejected = failure("WORKSPACE_UNAVAILABLE", "Workspace cannot be opened");
    else {
      const auto [entry, inserted] = self->workspaces.try_emplace(workspace, Impl::Workspace{{}, false, private_mode});
      // Workspaces the person creates keep agent tabs open by default.
      if (inserted) entry->second.agents_close_tabs = false;
      if(entry->second.display_name.empty())entry->second.display_name=initial?"Personal":private_mode?"Private workspace":"Workspace "+std::to_string(self->workspaces.size());
      if(!name.empty())entry->second.display_name=name;
      Impl::Tab tab; tab.workspace = workspace; tab.owner = "human"; tab.group = id; self->tabs.emplace(id, std::move(tab));
      try { self->persist_locked(); ++entry->second.pending_creates; }
      catch (...) { self->tabs.erase(id); if (inserted) self->workspaces.erase(entry); rejected = failure("PERSISTENCE_FAILED", "Workspace could not be saved"); }
    }
  }
  if (!rejected.is_null()) { reply(std::move(rejected)); return; }
  self->execute_safe("workspace.ensure", {{"workspaceId", workspace}, {"private", private_mode}}, [self, workspace, id, url, private_mode, reply](Json result) {
    {
      std::lock_guard lock(self->mutex);
      if (self->stopping || self->removed_workspaces.contains(workspace) || !self->workspaces.contains(workspace))
        result = failure("WORKSPACE_REMOVED", "Workspace was removed or closed while initialization was pending");
      if (!result.value("ok", false)) { self->tabs.erase(id); self->finish_create_locked(workspace); }
      else self->workspaces.at(workspace).ready = true;
    }
    if (!result.value("ok", false)) { reply(std::move(result)); return; }
    self->execute_safe("tabs.create", {{"workspaceId", workspace}, {"tabId", id}, {"url", url}, {"private", private_mode},{"nativeHuman",true}}, [self, workspace, id, reply](Json value) {
      {
        std::lock_guard lock(self->mutex);
        if (!value.value("ok", false)) self->tabs.erase(id);
        if (self->stopping || self->removed_workspaces.contains(workspace)) value = failure("WORKSPACE_REMOVED", "Workspace was removed or closed while the tab was being created");
        self->finish_create_locked(workspace);
      }
      self->notify_ui();reply(std::move(value));
    });
  });
}
}
