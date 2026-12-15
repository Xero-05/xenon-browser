#include "xenon/broker.hpp"
#include "xenon/operation_journal.hpp"
#include "xenon/agent_setup.hpp"
#include <sqlite3.h>
#include "xenon/local_security.hpp"
#include "xenon/pipe_server.hpp"
#include "xenon/dialog_notices.hpp"
#include "xenon/attention_notices.hpp"
#include <algorithm>
#include <filesystem>
#include <chrono>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace xenon;
namespace {
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
std::string code(const Json& value) { return value.contains("error") ? value["error"].value("code", std::string{}) : std::string{}; }
void human_dialog_notices() {
  const auto tab=[](const char* id,const char* owner,bool protected_auth=false){return Json{{"tabId",id},{"ownerSessionId",owner},{"protected",protected_auth}};};
  const auto dialog=[](const char* id){return Json{{"tabId",id},{"type","confirm"},{"message","Synthetic logout confirmation"},{"origin","https://fixture.example.invalid"}};};
  Json state{{"tabs",Json::array({tab("human","human",true),tab("agent","worker-one"),tab("idle","")})}};
  Json dialogs=Json::array({dialog("human"),dialog("agent"),dialog("idle"),dialog("missing")});
  DialogNotices notices;
  for(const char* id:{"agent","idle","missing","human","human"})notices.notify(id);
  require(!notices.take(state,dialogs,true),"Held physical input postpones dialog surfacing");
  auto notice=notices.take(state,dialogs,false);
  require(notice&&notice->tab_id=="human"&&notice->protected_auth,"Only the current human-owned dialog surfaces, preserving protection context");
  require(notice->type=="confirm"&&notice->message=="Synthetic logout confirmation"&&notice->origin=="https://fixture.example.invalid","Native notice preserves exact dialog context");
  require(!notices.take(state,dialogs,false),"Repeated polling does not reopen an already surfaced dialog");

  DialogNotices ownership_race;ownership_race.notify("human");state["tabs"][0]["ownerSessionId"]="worker-two";
  require(!ownership_race.take(state,dialogs,false),"A human-to-agent handoff before delivery prevents any native notice");
  state["tabs"][0]["ownerSessionId"]="human";
  require(!ownership_race.take(state,dialogs,false),"A discarded ownership-race notice is not replayed after a later takeover");
  DialogNotices close_race;close_race.notify("human");
  require(!close_race.take(state,Json::array({dialog("agent")}),false),"A dialog answered before delivery does not open Controls");
  close_race.notify("missing");require(!close_race.take(state,dialogs,false),"A closed or unknown tab cannot open Controls");

  DialogNotices sequence;state["tabs"].push_back(tab("second","human"));dialogs.push_back(dialog("second"));
  sequence.notify("human");sequence.notify("second");
  require(sequence.take(state,dialogs,false)->tab_id=="human","The first pending human dialog is selected");
  require(!sequence.take(state,dialogs,false),"A second tab does not replace a dialog while the user is reading it");
  auto next=sequence.take(state,Json::array({dialog("second")}),false);
  require(next&&next->tab_id=="second","The next dialog is surfaced after the previous one is answered");
  sequence.notify("second");
  require(sequence.take(state,Json::array({dialog("second")}),false).has_value(),"A new chained dialog in the same tab can surface again");

  DialogNotices paused_worker;
  Json worker_state{{"tabs",Json::array({{{"tabId","paused-worker"},{"ownerSessionId","worker-one"},{"humanPaused",true},{"protected",false}},tab("unpaused-worker","worker-two")})}};
  const auto worker_dialogs=Json::array({dialog("paused-worker"),dialog("unpaused-worker")});
  paused_worker.notify("unpaused-worker");paused_worker.notify("paused-worker");
  const auto paused_notice=paused_worker.take(worker_state,worker_dialogs,false);
  require(paused_notice&&paused_notice->tab_id=="paused-worker","A human-triggered dialog surfaces on a physically paused agent-owned tab");
  require(!paused_worker.take(worker_state,worker_dialogs,false),"Unpaused agent-owned dialogs do not surface as human activity");
}
void attention_notices() {
  const auto tab=[](bool requested,uint64_t sequence,bool seen=false){Json value{{"attentionRequested",requested},{"attentionSeen",seen}};if(requested)value["attentionSequence"]=sequence;return value;};
  AttentionNotices notices;std::map<std::string,Json> tabs{{"a",tab(false,0)},{"b",tab(true,4)}};
  auto arrivals=notices.update(tabs,1000);
  require(arrivals.size()==1&&arrivals[0].tab_id=="b"&&arrivals[0].sequence==4,"A new help request arrives once");
  require(notices.update(tabs,1100).empty(),"Polling the same request does not alert again");
  require(!notices.acknowledge("b",900)&&!notices.acknowledge("b",1000),"Input before the request arrived does not acknowledge it");
  require(notices.acknowledge("b",1001)&&!notices.acknowledge("b",1500),"Input after arrival acknowledges a request once");
  require(!notices.acknowledge("a",2000)&&!notices.acknowledge("missing",2000),"A tab without a request is never acknowledged");
  tabs["b"]=tab(true,4,true);require(notices.update(tabs,1200).empty(),"Seeing a request is not a new arrival");
  tabs["b"]=tab(false,0);notices.update(tabs,1300);tabs["b"]=tab(true,9);
  arrivals=notices.update(tabs,1400);require(arrivals.size()==1&&arrivals[0].sequence==9,"A later request on the same tab arrives again");
  require(!notices.acknowledge("b",1350)&&notices.acknowledge("b",1401),"A new request needs input after its own arrival");
  tabs["c"]=tab(true,10,true);require(notices.update(tabs,1500).empty(),"An already seen request does not alert");
  require(AttentionNotices::pending(tab(true,1))&&!AttentionNotices::pending(tab(true,1,true))&&!AttentionNotices::pending(tab(false,0)),"Only unseen requests flash");
  AttentionNotices wrapped;std::map<std::string,Json> one{{"w",tab(true,1)}};
  require(wrapped.update(one,0xfffffff0u).size()==1&&!wrapped.acknowledge("w",0xffffffe0u)&&wrapped.acknowledge("w",0x10u),"Input tick comparisons survive wraparound");
  require(notices.allow_alert("b",0)&&!notices.allow_alert("b",59999)&&notices.allow_alert("b",60000),"Alerts for one tab are limited to one a minute");
  require(notices.allow_alert("c",60001),"Each tab has its own alert limit");
  tabs.erase("b");notices.update(tabs,1600);require(notices.allow_alert("b",60001),"A closed tab's alert limit is forgotten");
}
struct FakeEngine final : BrowserEngine {
  struct Pending { std::string command; Json params; Reply reply; };
  EventSink sink;
  std::vector<std::string> calls;
  std::map<std::string, Pending> pending;
  std::mutex mutex;
  unsigned observations{};
  bool delay_observe{};
  bool delay_metadata{};
  bool delay_guard{};
  std::string delay_create,throw_command;
  std::vector<Pending> held_creates;
  struct Guarded { std::string command; Json params; std::function<bool()> permit; Reply reply; };
  std::map<std::string, Guarded> guards;
  std::map<std::string, Reply> held_metadata;
  std::map<std::string, Reply> held_removals;
  std::vector<Pending> held_closes;
  Reply held_observation;
  Json held_observation_value;
  void set_event_sink(EventSink target) override { sink = std::move(target); }
  void execute_guarded(const std::string& command, const Json& params, std::function<bool()> permit, Reply reply) override {
    if (!delay_guard) { BrowserEngine::execute_guarded(command, params, std::move(permit), std::move(reply)); return; }
    std::lock_guard lock(mutex); guards.emplace(params.at("operationId").get<std::string>(), Guarded{command, params, std::move(permit), std::move(reply)});
  }
  void wait_guard(const std::string& id) {
    for (unsigned i = 0; i < 1000; ++i) { { std::lock_guard lock(mutex); if (guards.contains(id)) return; } std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    throw std::runtime_error("Timed out waiting for engine UI dispatch queue");
  }
  void dispatch_guard(const std::string& id) {
    Guarded value; { std::lock_guard lock(mutex); auto it = guards.find(id); require(it != guards.end(), "Expected queued UI dispatch"); value = std::move(it->second); guards.erase(it); }
    if (!value.permit()) { value.reply(failure("DISPATCH_CANCELLED", "Control changed before dispatch")); return; }
    execute(value.command, value.params, std::move(value.reply));
  }
  std::function<bool()> guard_permit(const std::string& id) {
    std::lock_guard lock(mutex); return guards.at(id).permit;
  }
  void execute(const std::string& command, const Json& params, Reply reply) override {
    { std::lock_guard lock(mutex); calls.push_back(command); }
    if(command==throw_command)throw std::runtime_error("Synthetic engine failure");
    if(command=="workspace.remove") { std::lock_guard lock(mutex); held_removals.emplace(params.at("workspaceId").get<std::string>(),std::move(reply)); return; }
    if(command=="tabs.close_native") { std::lock_guard lock(mutex); held_closes.push_back({command,params,std::move(reply)}); return; }
    if(command==delay_create){held_creates.push_back({command,params,std::move(reply)});return;}
    if (command == "workspace.ensure" || command == "tabs.create") { reply(success(params)); return; }
    if (command == "page.observe" || command == "page.inspect") {
      auto value = success({{"observationId", "snapshot_" + std::to_string(++observations)}, {"nodes", Json::array()}});
      if (delay_observe) { held_observation = std::move(reply); held_observation_value = std::move(value); } else reply(std::move(value)); return;
    }
    if (command == "page.screenshot") { reply(success({{"mimeType", "image/png"}, {"data", "test"}})); return; }
    if ((command == "auth.accounts" || command == "files.downloads") && delay_metadata) { held_metadata.emplace(command, std::move(reply)); return; }
    if (command == "auth.accounts") { reply(success({{"accounts", Json::array({{{"accountId", "allowed-account"}, {"origin", "https://example.test"}, {"label", "Allowed"}, {"username", "must-not-cross"}}, {{"accountId", "other-account"}, {"origin", "https://other.test"}, {"label", "Other"}}})}})); return; }
    if (!params.contains("operationId")) { reply(failure("UNSUPPORTED", "Fake engine deliberately rejects unsupported commands")); return; }
    std::lock_guard lock(mutex); pending.emplace(params.at("operationId").get<std::string>(), Pending{command, params, std::move(reply)});
  }
  size_t call_count() { std::lock_guard lock(mutex); return calls.size(); }
  size_t removal_count() { std::lock_guard lock(mutex); return held_removals.size(); }
  size_t command_count(const std::string& command) { std::lock_guard lock(mutex); return static_cast<size_t>(std::count(calls.begin(),calls.end(),command)); }
  void wait_removal() { for(unsigned i=0;i<1000;++i){if(removal_count())return;std::this_thread::sleep_for(std::chrono::milliseconds(5));}throw std::runtime_error("Timed out waiting for workspace removal"); }
  void complete_removal(const std::string& workspace,Json result=success()) {
    Reply reply; {std::lock_guard lock(mutex);auto found=held_removals.find(workspace);require(found!=held_removals.end(),"Expected a workspace closure request");reply=std::move(found->second);held_removals.erase(found);}reply(std::move(result));
  }
  size_t close_count() { std::lock_guard lock(mutex); return held_closes.size(); }
  Json wait_close() { for(unsigned i=0;i<1000;++i){{std::lock_guard lock(mutex);if(!held_closes.empty())return held_closes.front().params;}std::this_thread::sleep_for(std::chrono::milliseconds(5));}throw std::runtime_error("Timed out waiting for native tab closure"); }
  void complete_close(Json result) { Reply reply; {std::lock_guard lock(mutex);require(!held_closes.empty(),"Expected a native tab closure");reply=std::move(held_closes.front().reply);held_closes.erase(held_closes.begin());} reply(std::move(result)); }
  size_t pending_count() { std::lock_guard lock(mutex); return pending.size(); }
  void wait_pending(size_t count) { for (unsigned i = 0; i < 1000; ++i) { if (pending_count() == count) return; std::this_thread::sleep_for(std::chrono::milliseconds(5)); } throw std::runtime_error("Timed out waiting for concurrent engine dispatch"); }
  void complete(const std::string& id, Json result = success()) {
    Reply reply;
    { std::lock_guard lock(mutex); auto it = pending.find(id); require(it != pending.end(), "Expected a dispatched engine operation"); reply = std::move(it->second.reply); pending.erase(it); }
    reply(std::move(result));
  }
  void event(const std::string& type, Json data) { data["type"] = type; if (sink) sink(data); }
  void complete_observation() { auto reply = std::move(held_observation); require(static_cast<bool>(reply), "Expected an observation in flight"); reply(held_observation_value); }
  Json pending_params(const std::string& id) { std::lock_guard lock(mutex); return pending.at(id).params; }
  void complete_create(){require(!held_creates.empty(),"Expected delayed creation");auto held=std::move(held_creates.front());held_creates.erase(held_creates.begin());held.reply(success(held.params));}
};
Json call(Broker& broker, const std::string& connection, const std::string& method, Json params = Json::object()) {
  Json output;
  broker.dispatch(connection, {{"method", method}, {"params", params}}, [&](Json value) { output = std::move(value); });
  require(!output.is_null(), "Expected a synchronous control result"); return output;
}
Json pair(Broker& broker, const std::string& connection, const std::string& name) {
  Json output;
  broker.dispatch(connection, {{"method", "pair.request"}, {"params", {{"name", name}}}}, [&](Json value) { output = std::move(value); });
  require(output.is_null(), "Pairing must await native approval");
  auto pending = broker.state()["pairings"];
  require(pending.size() == 1, "Pairing appears in native state");
  require(broker.approve_pairing(pending[0]["requestId"]), "Native pairing approval succeeds");
  require(output.value("ok", false), "Pairing returns credentials only after approval");
  require(broker.configure_client(output["result"]["clientId"],ClientPolicy::legacy(256)),"Synthetic fixture explicitly enables agent capabilities");
  return output["result"];
}
bool share_fixture(Broker& broker,const std::string& workspace,const std::string& client) {
  return broker.share_workspace(workspace,client)&&broker.configure_workspace_client(workspace,client,WorkspaceAccess::legacy());
}
struct Worker {
  std::string connection, session, workspace;
  Json tab;
  Json base() const { return {{"agentSessionId", session}, {"workspaceId", workspace}, {"tabId", tab.value("tabId", std::string{})}}; }
};
Worker worker(Broker& broker, const std::string& connection, const std::string& name, const std::string& workspace = {}) {
  Json params{{"name", name}}; if (!workspace.empty()) params["workspaceId"] = workspace;
  auto result = call(broker, connection, "workers.create", params); require(result.value("ok", false), "Worker creation succeeds");
  Worker value{connection, result["result"]["agentSessionId"], result["result"]["workspaceId"], Json::object()};
  auto tab = call(broker, connection, "tabs.create", {{"agentSessionId", value.session}, {"workspaceId", value.workspace}, {"url", "https://example.test/"}});
  require(tab.value("ok", false), "Tab creation succeeds"); value.tab = tab["result"]; return value;
}
Json action_params(Broker& broker, const Worker& worker, const std::string& operation) {
  auto base = worker.base(); auto status = call(broker, worker.connection, "control.status", base); require(status.value("ok", false), "Control status succeeds");
  auto snapshot = call(broker, worker.connection, "page.observe", base); require(snapshot.value("ok", false), "Observation succeeds");
  base["operationId"] = operation; base["ownershipGeneration"] = status["result"]["ownershipGeneration"];
  base["observationId"] = snapshot["result"]["observationId"]; base["elementRef"] = "node_1"; return base;
}
Json batch_params(Broker& broker, const Worker& worker, const std::string& operation) {
  auto params = action_params(broker, worker, operation); params.erase("elementRef");
  params["steps"] = Json::array({{{"action", "fill"}, {"elementRef", "field-one"}, {"text", "Synthetic draft"}},
    {{"action", "check"}, {"elementRef", "checkbox"}, {"checked", true}}, {{"action", "click"}, {"elementRef", "button"}}});
  return params;
}
std::future<Json> submit(Broker& broker, const Worker& worker, const std::string& method, const Json& params) {
  auto promise = std::make_shared<std::promise<Json>>(); auto future = promise->get_future();
  broker.dispatch(worker.connection, {{"method", method}, {"params", params}}, [promise](Json result) { promise->set_value(std::move(result)); });
  return future;
}
Json await_result(std::future<Json>& future);
void batch_operations(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine, directory); pair(broker, "batch", "Batch fixture");
  auto a = worker(broker, "batch", "batch-owner");
  auto params = batch_params(broker, a, "batch-ordered");
  const auto before = engine.call_count();
  for (auto steps : {Json::array(), Json::array({{{"action", "key"}, {"elementRef", "field"}, {"key", "Enter"}}}),
      Json::array({{{"action", "fill"}, {"elementRef", "field"}}}),
      Json::array({{{"action", "check"}, {"elementRef", "field"}, {"checked", "true"}}}),
      Json::array({{{"action", "select"}, {"elementRef", "field"}, {"values", Json::array()}}}),
      Json::array({params["steps"][0], {{"action", "click"}, {"elementRef", "button"}, {"workspaceId", "forged"}}}),
      Json::array({{{"action", "fill"}, {"elementRef", "field"}, {"text", std::string(65536, 'x')}}})}) {
    auto invalid = params; invalid["steps"] = std::move(steps);
    require(code(call(broker, a.connection, "page.batch", invalid)) == "INVALID_BATCH", "Native batch validation rejects malformed plans before any effect");
  }
  auto too_many = params; for (size_t i = 3; i < 17; ++i) too_many["steps"].push_back(params["steps"][2]);
  require(code(call(broker, a.connection, "page.batch", too_many)) == "INVALID_BATCH", "Native batch size is bounded");
  auto no_evidence = params; no_evidence["observationId"] = "forged";
  require(code(call(broker, a.connection, "page.batch", no_evidence)) == "OBSERVATION_REQUIRED", "A batch requires the owner's current observation");
  require(engine.call_count() == before, "Invalid plans dispatch no prefix");
  auto final = submit(broker, a, "page.batch", params); engine.wait_pending(1);
  auto duplicate = submit(broker, a, "page.batch", params);
  auto conflict = params; conflict["steps"][0]["text"] = "different";
  require(code(call(broker, a.connection, "page.batch", conflict)) == "OPERATION_CONFLICT", "Batch IDs bind the complete plan");
  auto single = params; single.erase("steps"); single["elementRef"] = "other-button"; single["operationId"] = "after-batch";
  auto queued = submit(broker, a, "page.click", single);
  std::this_thread::sleep_for(std::chrono::milliseconds(25));
  require(engine.pending_params("batch-ordered")["text"] == "Synthetic draft", "First field is filled first");
  engine.complete("batch-ordered"); engine.wait_pending(1);
  require(engine.pending_params("batch-ordered")["checked"] == true, "Second step executes after first completion");
  engine.complete("batch-ordered"); engine.wait_pending(1);
  require(engine.pending_params("batch-ordered")["elementRef"] == "button", "Third step retains the original target");
  engine.complete("batch-ordered"); const auto result = await_result(final);
  require(result["timing"]["queueMs"].get<double>() >= 0 && result["timing"]["executionMs"].get<double>() >= 0 &&
          result["timing"]["totalMs"].get<double>() >= result["timing"]["executionMs"].get<double>(), "Native monotonic timing separates queue and execution");
  for (const auto& step : result["result"]["steps"]) require(step["durationMs"].get<double>() >= 0, "Batch reports each attempted step duration");
  require(result["result"]["status"] == "completed" && result["result"]["steps"].size() == 3, "Batch reports all ordered outcomes");
  require(await_result(duplicate) == result, "In-flight duplicate shares outcomes without replay");
  engine.wait_pending(1); engine.complete("after-batch"); const auto queued_result = await_result(queued);
  require(queued_result.value("ok", false), "Other input cannot interleave with a batch");
  require(queued_result["timing"]["queueMs"].get<double>() >= 25 && result["result"]["steps"][0]["durationMs"].get<double>() >= 25,
          "A held batch step contributes to execution duration and the following operation's queue duration");
  const auto completed_calls = engine.call_count();
  require(call(broker, a.connection, "page.batch", params) == result && engine.call_count() == completed_calls, "Completed duplicate does not repeat any step");

  for (const auto* error : {"stale_element", "input_uncertain"}) {
    auto plan = batch_params(broker, a, std::string("batch-") + error); auto stopped = submit(broker, a, "page.batch", plan);
    engine.wait_pending(1); engine.complete(plan["operationId"]); engine.wait_pending(1);
    engine.complete(plan["operationId"], failure(error, "Synthetic failure")); const auto value = await_result(stopped);
    require(value["result"]["status"] == (std::string(error) == "input_uncertain" ? "outcome_unknown" : "stopped"), "Batch preserves uncertainty separately from a stopped plan");
    require(value["result"]["stoppedAt"] == 1 && value["result"]["steps"][2]["status"] == "skipped" && engine.pending_count() == 0, "The suffix has no effects after a failure");
    const auto status = call(broker, a.connection, "operations.get", {{"operationId", plan["operationId"]}});
    require(status["result"]["state"] == (std::string(error) == "input_uncertain" ? "outcome_unknown" : "failed"), "Recovery journal reflects batch outcome");
  }
  auto unknown_params = batch_params(broker, a, "batch-unknown-withheld"); auto unknown = submit(broker, a, "page.batch", unknown_params); engine.wait_pending(1);
  auto restricted = ClientPolicy::legacy(256); restricted.capabilities.interaction = false;
  require(broker.configure_client(broker.state()["clients"][0]["clientId"], restricted), "Permissions change while a batch step has an uncertain result");
  engine.complete("batch-unknown-withheld", failure("input_uncertain", "Synthetic uncertain input"));
  require(code(await_result(unknown)) == "PERMISSION_CHANGED", "Revocation withholds uncertain batch page details");
  require(call(broker, a.connection, "operations.get", {{"operationId", "batch-unknown-withheld"}})["result"]["state"] == "outcome_unknown", "Withholding details cannot turn uncertainty into a known failure");
}
void scoped_diagnostics_and_inspection(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine, directory);
  const auto principal = pair(broker, "scope", "Scope fixture");
  auto a = worker(broker, "scope", "owner"), b = worker(broker, "scope", "other");
  auto malformed = a.base(); malformed["agentSessionId"] = "not an opaque ID";
  const auto calls = engine.call_count();
  require(code(call(broker, "scope", "page.observe", malformed)) == "INVALID_HANDLE", "Native malformed handles are rejected clearly before engine access");
  malformed = a.base(); malformed["tabId"] = 42;
  require(code(call(broker, "scope", "page.observe", malformed)) == "INVALID_HANDLE", "Non-string IDs cannot silently substitute handles");
  auto missing = a.base(); missing.erase("workspaceId");
  require(code(call(broker, "scope", "page.observe", missing)) == "INVALID_SCOPE", "Missing scope is distinct from permission denial");
  auto mixed = a.base(); mixed["tabId"] = b.tab["tabId"];
  require(code(call(broker, "scope", "page.observe", mixed)) == "SCOPE_MISMATCH", "Authorized tab/workspace mismatch is diagnosed safely");
  require(call(broker, "other-connection", "hello", principal).value("ok", false), "The same principal opens another connection");
  require(code(call(broker, "other-connection", "page.observe", a.base())) == "SESSION_CONNECTION_MISMATCH", "Connected workers stay bound to their original connection");
  require(engine.call_count() == calls, "Scope errors cause no engine operations");
  const auto inspection = call(broker, "scope", "page.inspect", a.base());
  require(inspection["result"]["control"]["ownerSessionId"] == a.session && inspection["result"]["control"]["tabId"] == a.tab["tabId"], "Inspection control metadata comes from the broker's checked tab");
  engine.delay_observe = true;
  std::promise<Json> result; auto future = result.get_future();
  broker.dispatch("scope", {{"method", "page.inspect"}, {"params", a.base()}}, [&](Json value) { result.set_value(std::move(value)); });
  broker.human_acquire(a.tab["tabId"]);
  engine.complete_observation();
  require(code(future.get()) == "OWNERSHIP_CHANGED", "A combined inspection withholds late evidence after ownership changes");
}
void batch_boundaries(const std::filesystem::path& directory) {
  for (const auto* boundary : {"handoff", "human", "navigation", "protection", "disconnect", "retire", "policy", "revoke", "remove"}) {
    FakeEngine engine; Broker broker(engine, directory / boundary); const auto principal = pair(broker, "batch", "Batch fixture");
    std::future<Json> removal;
    auto a = worker(broker, "batch", "owner"), b = worker(broker, "batch", "recipient", a.workspace);
    auto params = batch_params(broker, a, "batch-boundary"); engine.delay_guard = true; auto final = submit(broker, a, "page.batch", params);
    engine.wait_guard("batch-boundary"); const auto continuation = engine.guard_permit("batch-boundary");
    engine.dispatch_guard("batch-boundary"); engine.wait_pending(1); engine.delay_guard = false;
    const auto before = engine.call_count(); const std::string kind = boundary;
    if (kind == "handoff") {
      auto transfer = a.base(); transfer["expectedGeneration"] = a.tab["ownershipGeneration"]; transfer["toSessionId"] = b.session;
      require(call(broker, a.connection, "control.handoff", transfer).value("ok", false), "Handoff begins while a batch gesture drains");
    } else if (kind == "human") {
      engine.event("human.input", {{"tabId", a.tab["tabId"]}, {"busy", true}});
      engine.event("human.idle", {{"tabId", a.tab["tabId"]}});
    } else if (kind == "navigation") engine.event("tab.navigated", {{"tabId", a.tab["tabId"]}, {"documentId", "new-document"}});
    else if (kind == "protection") engine.event("auth.protected", {{"tabId", a.tab["tabId"]}, {"protected", true}});
    else if (kind == "disconnect") broker.disconnect(a.connection);
    else if (kind == "retire") require(call(broker, a.connection, "workers.retire", {{"agentSessionId", a.session}}).value("ok", false), "Worker retires during a batch");
    else if (kind == "revoke") require(broker.revoke_client(principal["clientId"]) == Broker::RevocationStatus::durable, "Native client revocation cancels a partial batch");
    else if (kind == "remove") {
      auto promise = std::make_shared<std::promise<Json>>(); removal = promise->get_future();
      broker.remove_workspace(a.workspace, [promise](Json value) { promise->set_value(std::move(value)); });
    }
    else {
      auto policy = ClientPolicy::legacy(256); policy.capabilities.interaction = false;
      require(broker.configure_client(broker.state()["clients"][0]["clientId"], policy), "Native interaction policy changes during a batch");
    }
    require(continuation() == (kind == "handoff"), "Only an already-started handoff gesture may continue; other boundaries invalidate it");
    engine.complete("batch-boundary"); const auto result = await_result(final);
    require(engine.command_count("page.fill") == 1 && engine.command_count("page.check") == 0 && engine.command_count("page.click") == 0 && engine.pending_count() == 0, "Authority or document changes cancel all later batch steps");
    if (kind != "remove") require(engine.call_count() == before, "Boundary cancellation adds no engine calls");
    if (kind == "policy" || kind == "revoke") require(code(result) == "PERMISSION_CHANGED", "Revoked page results are withheld");
    else if (kind == "remove") {
      require(result["result"]["resultWithheld"] == true && result["result"]["status"] == "stopped" && !result["result"].contains("steps"), "Removal withholds batch details without inventing completion");
      engine.wait_removal(); engine.complete_removal(a.workspace); require(await_result(removal).value("ok", false), "Workspace removal waits for the current batch gesture");
    }
    else require(result["result"]["status"] == "stopped" && result["result"]["steps"][1]["dispatchStatus"] == "not_dispatched" && result["result"]["steps"][2]["status"] == "skipped", "Boundary result identifies the unstarted suffix");
    if (kind == "handoff") require(call(broker, a.connection, "control.status", a.base())["result"]["ownerSessionId"] == b.session, "Handoff settles after current gesture without dispatching the plan suffix");
  }
  FakeEngine engine; Broker broker(engine, directory / "engine-queue"); pair(broker, "batch", "Batch fixture"); auto a = worker(broker, "batch", "owner");
  auto params = batch_params(broker, a, "batch-ui-queue"); engine.delay_guard = true; auto result = submit(broker, a, "page.batch", params);
  engine.wait_guard("batch-ui-queue"); engine.dispatch_guard("batch-ui-queue"); engine.wait_pending(1);
  engine.complete("batch-ui-queue"); engine.wait_guard("batch-ui-queue");
  engine.event("human.input", {{"tabId", a.tab["tabId"]}, {"busy", true}}); engine.dispatch_guard("batch-ui-queue");
  const auto value = await_result(result);
  require(value["result"]["steps"][0]["dispatchStatus"] == "dispatched" && value["result"]["steps"][1]["dispatchStatus"] == "not_dispatched", "Every step rechecks permission on actual engine dispatch");
}
void batch_recovery(const std::filesystem::path& directory) {
  Json principal;
  {
    FakeEngine engine; Broker broker(engine, directory); principal = pair(broker, "batch", "Recovery fixture"); auto a = worker(broker, "batch", "owner");
    auto params = batch_params(broker, a, "batch-recovery"); params["steps"][0]["text"] = "synthetic-input-must-not-persist";
    broker.dispatch(a.connection, {{"method", "page.batch"}, {"params", params}}, [](Json) {});
    engine.wait_pending(1); engine.complete("batch-recovery"); engine.wait_pending(1);
    // Destroy the engine with the second step unresolved, as with process exit.
  }
  std::ifstream file(directory / "broker-state.json"); std::string saved((std::istreambuf_iterator<char>(file)), {});
  require(saved.find("synthetic-input-must-not-persist") == std::string::npos && saved.find("field-one") == std::string::npos, "Batch recovery persists no input values or target references");
  FakeEngine engine; Broker broker(engine, directory); require(call(broker, "reconnected", "hello", principal).value("ok", false), "Batch principal survives restart");
  const auto operation = call(broker, "reconnected", "operations.get", {{"operationId", "batch-recovery"}});
  require(operation["result"]["state"] == "outcome_unknown" && code(operation["result"]["response"]) == "OUTCOME_UNKNOWN", "Interrupted batches remain unknown after restart without an invented step breakdown");
  require(engine.call_count() == 0, "Batch recovery never replays a prefix or suffix");
}
Json create_only(Broker& broker,const std::string& connection,const std::string& workspace={}) {
  Json params{{"name","lifecycle"}};if(!workspace.empty())params["workspaceId"]=workspace;
  return call(broker,connection,"workers.create",params);
}
Json worker_row(Broker& broker,const std::string& id) {
  const auto state=broker.state();for(const auto& row:state["workers"])if(row["agentSessionId"]==id)return row;return Json{};
}
void client_policy_boundaries(const std::filesystem::path& directory){
  FakeEngine engine;Broker broker(engine,directory);
  Json paired;broker.dispatch("new-client",{{"method","pair.request"},{"params",{{"name","Read-only fixture"}}}},[&](Json value){paired=value;});
  require(broker.approve_pairing(broker.state()["pairings"][0]["requestId"]),"New client is paired natively");
  const auto client=paired["result"]["clientId"].get<std::string>();
  const auto policy=broker.state()["clients"][0]["policy"];
  require(!policy["interaction"].get<bool>()&&!policy["automaticWorkspaces"].get<bool>()&&policy["maxWorkers"]==4&&policy["maxAutomaticWorkspaces"]==4,"New client defaults to read-only with four-worker/four-workspace quotas");
  require(code(create_only(broker,"new-client"))=="WORKSPACE_CREATION_DENIED","Automatic workspaces require explicit native permission");
  Json human;broker.open_human_workspace("about:blank",[&](Json value){human=value;},false,"Named on creation");
  const auto workspace=human["result"]["workspaceId"].get<std::string>();
  require(broker.state()["workspaces"][0]["displayName"]=="Named on creation","Workspace name is durable at creation");
  require(broker.rename_workspace(workspace,"Research workspace"),"Human may rename a workspace");
  require(!broker.rename_workspace(workspace,"\ninvalid"),"Control characters are rejected in names");
  require(broker.share_workspace(workspace,client),"Human shares workspace read-only");
  auto reader=create_only(broker,"new-client",workspace);require(reader.value("ok",false),"Read-only worker can attach to shared workspace");
  Json base={{"workspaceId",workspace},{"agentSessionId",reader["result"]["agentSessionId"]},{"tabId",human["result"]["tabId"]}};
  require(code(call(broker,"new-client","tabs.create",base))=="PERMISSION_DENIED","Read-only client cannot create tabs");
  require(code(call(broker,"new-client","control.acquire",base))=="PERMISSION_DENIED","Read-only client cannot acquire writable control");
  require(code(call(broker,"new-client","page.batch",base))=="PERMISSION_DENIED","Native batch admission enforces read-only client and workspace policy");
  ClientPolicy enabled{Capabilities::full(),true,2,1};require(broker.configure_client(client,enabled),"Client ceiling is configured natively");
  require(code(call(broker,"new-client","tabs.create",base))=="PERMISSION_DENIED","Client policy alone does not widen read-only workspace access");
  require(broker.configure_workspace_client(workspace,client,WorkspaceAccess::automatic(enabled)),"Workspace permissions explicitly intersect the client ceiling");
  auto second=create_only(broker,"new-client");require(second.value("ok",false),"Enabled client creates one automatic workspace");
  require(code(create_only(broker,"new-client"))=="CLIENT_LIMIT_EXCEEDED","Client worker quota counts all its connections");
  require(call(broker,"new-client","workers.retire",{{"agentSessionId",second["result"]["agentSessionId"]}}).value("ok",false),"Retirement releases worker capacity");
  require(code(create_only(broker,"new-client"))=="CLIENT_LIMIT_EXCEEDED","Automatic workspace quota counts persisted creators, including disconnected workspaces");
  require(broker.grant_client_account(client,"allowed-account","https://example.test"),"Native client account grant succeeds");
  auto accounts=call(broker,"new-client","auth.accounts",base);
  require(accounts.value("ok",false)&&accounts["result"]["accounts"].size()==1,"Automatic inheritance makes only permitted exact-origin account metadata available");
  WorkspaceAccess restricted=WorkspaceAccess::automatic(enabled);restricted.restrict_accounts=true;
  require(broker.configure_workspace_client(workspace,client,restricted),"Empty resource restriction is accepted");
  require(call(broker,"new-client","auth.accounts",base)["result"]["accounts"].empty(),"Empty account selection grants no inherited accounts");
  restricted.account_ids.insert("allowed-account");require(broker.configure_workspace_client(workspace,client,restricted),"Selected account restriction is saved");
  engine.delay_metadata=true;Json late;broker.dispatch("new-client",{{"method","auth.accounts"},{"params",base}},[&](Json value){late=value;});
  require(broker.revoke_account(client,"","allowed-account"),"Revocation of client resource is saved");
  auto finish=std::move(engine.held_metadata.at("auth.accounts"));engine.held_metadata.clear();finish(success({{"accounts",Json::array({{{"accountId","allowed-account"},{"origin","https://example.test"},{"label","Synthetic"}}})}}));
  require(code(late)=="PERMISSION_CHANGED","Late account metadata is withheld after inherited resource revocation");
  engine.delay_metadata=false;
  require(call(broker,"new-client","auth.accounts",base)["result"]["accounts"].empty(),"Revoked inherited account disappears everywhere");
  auto workerTab=worker(broker,"new-client","writer",workspace); // Reader is the other active worker.
  require(broker.allow_download(workerTab.tab["tabId"]),"Agent-owned downloads require enabled effective permission");
  enabled.capabilities.downloads=false;require(broker.configure_client(client,enabled),"Download ceiling can be narrowed");
  require(!broker.allow_download(workerTab.tab["tabId"]),"Actual CEF download gate follows client ceiling");
  require(broker.allow_download(human["result"]["tabId"]),"Human-owned browsing retains native downloads");
  auto listed=call(broker,"new-client","workspaces.list");bool named=false;for(const auto& row:listed["result"]["workspaces"])if(row["workspaceId"]==workspace)named=row["displayName"]=="Research workspace"&&!row["effectivePermissions"]["downloads"].get<bool>();require(named,"Authorized workspace listing exposes names and intersected permissions");
  require(broker.state()["workspaces"].size()==2,"Manual workspace does not consume the automatic quota");
}
void default_account_group(const std::filesystem::path& directory){
  // Synthetic vault metadata. The fake engine lists allowed-account at
  // https://example.test and other-account at https://other.test.
  std::map<std::string,AccountMetadata> accounts{{"allowed-account",{"https://example.test",AccountGroup::default_group}},{"other-account",{"https://other.test",AccountGroup::sensitive}},
    {"portal-account",{"https://portal.example.test:8443",AccountGroup::default_group}}};
  std::mutex accounts_mutex;bool vault_locked=false;
  const auto lookup=[&](const std::string& id)->std::optional<AccountMetadata>{
    std::lock_guard lock(accounts_mutex);if(vault_locked)return std::nullopt;auto found=accounts.find(id);if(found==accounts.end())return std::nullopt;return found->second;};
  const auto ids=[](const Json& reply){std::set<std::string> result;for(const auto& account:reply["result"]["accounts"])result.insert(account["accountId"].get<std::string>());return result;};
  std::string client,shared;
  {
    FakeEngine engine;Broker broker(engine,directory);
    client=pair(broker,"group","Group client")["clientId"].get<std::string>();auto agent=worker(broker,"group","Group worker");
    require(ids(call(broker,"group","auth.accounts",agent.base())).empty(),"Without a group grant Default accounts stay unavailable");
    auto policy=ClientPolicy::legacy(256);policy.default_accounts=true;require(broker.configure_client(client,policy),"Client Default-group grant is saved natively");
    require(ids(call(broker,"group","auth.accounts",agent.base())).empty(),"A Default-group grant needs the native vault directory");
    broker.set_account_directory(lookup);
    require(ids(call(broker,"group","auth.accounts",agent.base()))==std::set<std::string>{"allowed-account"},"An automatic workspace inherits the client's Default group, never Sensitive accounts");
    require(broker.account_clients(agent.workspace,"allowed-account")==std::vector<std::string>{client}&&broker.account_clients(agent.workspace,"other-account").empty(),"Native access summary uses the same evaluation");
    auto login=action_params(broker,agent,"default-login");login["accountId"]="allowed-account";login["grantedOrigin"]="https://attacker.test";Json login_result;
    broker.dispatch("group",{{"method","auth.login"},{"params",login}},[&](Json value){login_result=std::move(value);});engine.wait_pending(1);
    require(engine.pending_params("default-login")["grantedOrigin"]=="https://example.test","Default-group login uses the vault's exact origin, never a claimed one");
    engine.complete("default-login");require(login_result.value("ok",false),"Default-group login reaches the protected engine path");
    auto portal=action_params(broker,agent,"portal-login");portal["accountId"]="portal-account";Json portal_result;
    broker.dispatch("group",{{"method","auth.login"},{"params",portal}},[&](Json value){portal_result=std::move(value);});engine.wait_pending(1);
    require(engine.pending_params("portal-login")["grantedOrigin"]=="https://portal.example.test:8443","Each Default account keeps its own exact origin and port");
    engine.complete("portal-login");require(portal_result.value("ok",false),"A second Default account needs no additional grant");
    auto sensitive=action_params(broker,agent,"sensitive-login");sensitive["accountId"]="other-account";
    require(code(call(broker,"group","auth.login",sensitive))=="ACCOUNT_DENIED","Sensitive accounts are excluded from the Default group");
    require(broker.grant_client_account(client,"other-account","https://other.test"),"A Sensitive account can still be granted individually");
    require(ids(call(broker,"group","auth.accounts",agent.base()))==std::set<std::string>{"allowed-account","other-account"},"Individual and Default-group grants combine");
    engine.delay_metadata=true;Json relocated;broker.dispatch("group",{{"method","auth.accounts"},{"params",agent.base()}},[&](Json value){relocated=std::move(value);});
    {auto finish=std::move(engine.held_metadata.at("auth.accounts"));engine.held_metadata.clear();finish(success({{"accounts",Json::array({{{"accountId","allowed-account"},{"origin","https://attacker.test"},{"label","Synthetic"}}})}}));}
    require(relocated.value("ok",false)&&relocated["result"]["accounts"].empty(),"Default-group access is bound to the origin stored in the vault");
    engine.delay_metadata=false;engine.delay_guard=true;
    auto queued=action_params(broker,agent,"reclassified-login");queued["accountId"]="allowed-account";Json reclassified;
    broker.dispatch("group",{{"method","auth.login"},{"params",queued}},[&](Json value){reclassified=std::move(value);});engine.wait_guard("reclassified-login");
    {std::lock_guard lock(accounts_mutex);accounts["allowed-account"].group=AccountGroup::sensitive;}
    engine.dispatch_guard("reclassified-login");engine.delay_guard=false;
    require(code(reclassified)=="DISPATCH_CANCELLED"&&reclassified["dispatchStatus"]=="not_dispatched","Moving an account to Sensitive stops a queued Default-group login before dispatch");
    require(ids(call(broker,"group","auth.accounts",agent.base()))==std::set<std::string>{"other-account"},"Reclassification removes group access at once while individual grants remain");
    {std::lock_guard lock(accounts_mutex);accounts["allowed-account"].group=AccountGroup::default_group;vault_locked=true;}
    require(ids(call(broker,"group","auth.accounts",agent.base()))==std::set<std::string>{"other-account"},"A locked vault grants no Default-group access");
    {std::lock_guard lock(accounts_mutex);vault_locked=false;}
    Json human;broker.open_human_workspace("about:blank",[&](Json value){human=value;},false,"Shared");shared=human["result"]["workspaceId"].get<std::string>();
    require(broker.share_workspace(shared,client),"Workspace is shared with the client");
    WorkspaceAccess access;access.capabilities=Capabilities::full();require(broker.configure_workspace_client(shared,client,access),"Workspace access without account inheritance");
    auto peer=worker(broker,"group","Shared worker",shared);
    require(ids(call(broker,"group","auth.accounts",peer.base())).empty(),"A client's Default group reaches only workspaces that inherit client accounts");
    access.default_accounts=true;require(broker.configure_workspace_client(shared,client,access),"Workspace Default-group grant is saved");
    require(ids(call(broker,"group","auth.accounts",peer.base()))==std::set<std::string>{"allowed-account"},"A workspace Default group covers Default accounts without inheriting individual client grants");
    access.restrict_accounts=true;require(broker.configure_workspace_client(shared,client,access),"Empty account restriction is saved");
    require(ids(call(broker,"group","auth.accounts",peer.base())).empty(),"Workspace restrictions also narrow the Default group");
    access.capabilities.saved_accounts=false;access.restrict_accounts=false;require(broker.configure_workspace_client(shared,client,access),"Saved-account use is disabled for the workspace");
    require(broker.account_clients(shared,"allowed-account").empty(),"The Default group requires the saved-account capability");
    access.capabilities.saved_accounts=true;access.restrict_accounts=true;access.account_ids.insert("allowed-account");require(broker.configure_workspace_client(shared,client,access),"Restriction selecting a Default account is saved");
    require(ids(call(broker,"group","auth.accounts",peer.base()))==std::set<std::string>{"allowed-account"},"A restriction can select a Default account");
    broker.set_account_directory([](const std::string&)->std::optional<AccountMetadata>{throw std::runtime_error("Synthetic vault failure");});
    require(ids(call(broker,"group","auth.accounts",peer.base())).empty()&&broker.account_clients(shared,"allowed-account").empty(),"A failing vault lookup denies instead of failing open");
  }
  FakeEngine engine;Broker restarted(engine,directory);const auto state=restarted.state();bool client_saved=false,workspace_saved=false;
  for(const auto& row:state["clients"])if(row["clientId"]==client)client_saved=row["policy"].value("defaultAccounts",false);
  for(const auto& row:state["workspaces"])if(row["workspaceId"]==shared)workspace_saved=row["access"].value(client,Json::object()).value("defaultAccounts",false);
  require(client_saved&&workspace_saved,"Client and workspace Default-group grants persist across restart");
  require(restarted.account_clients(shared,"allowed-account").empty(),"After restart, Default-group access waits for the vault directory");
  restarted.set_account_directory(lookup);
  require(restarted.account_clients(shared,"allowed-account")==std::vector<std::string>{client}&&restarted.account_clients(shared,"other-account").empty(),"Restored Default-group grant follows the vault again");
}
void legacy_policy_migration(const std::filesystem::path& directory){
  std::filesystem::create_directories(directory);const auto token=local_security::random_hex(32);
  {std::ofstream file(directory/"broker-state.json");file<<Json{{"version",1},{"clients",Json::array({{{"id","legacy"},{"name","Legacy fixture"},{"tokenHash",local_security::sha256(token)}}})},{"workspaces",Json::array({{{"id","historical"},{"clients",Json::array({"legacy"})}}})}};}
  {FakeEngine engine;Broker broker(engine,directory,Broker::Limits{8});
    require(call(broker,"legacy-wire","hello",{{"clientId","legacy"},{"token",token}}).value("ok",false),"Existing pairing token survives migration");
    const auto policy=broker.state()["clients"][0]["policy"];require(policy["interaction"].get<bool>()&&policy["maxWorkers"]==8&&policy["maxAutomaticWorkspaces"]==0,"Legacy client retains capabilities and global worker limit");
    require(broker.state()["clients"][0]["automaticWorkspaces"]==0,"Historical workspace is exempt without creator metadata");
    require(broker.rename_workspace("historical","Retained research"),"Name change writes versioned state atomically");
  }
  {FakeEngine engine;Broker broker(engine,directory);require(broker.state()["workspaces"][0]["displayName"]=="Retained research","Workspace name survives restart");require(broker.state()["workspaces"][0]["workspaceId"]=="historical","Migration preserves opaque IDs");}
}
void worker_capacity_and_churn(const std::filesystem::path& directory) {
  for(size_t invalid:{size_t{0},size_t{257}}){FakeEngine e;bool rejected=false;try{Broker b(e,directory/"invalid",Broker::Limits{invalid});}catch(const std::invalid_argument&){rejected=true;}require(rejected,"Worker configuration accepts only 1..256");}
  {FakeEngine e;Broker b(e,directory/"maximum",Broker::Limits{256});require(b.state()["limits"]["connectedWorkers"]==256,"Upper configured worker limit is supported");}
  FakeEngine engine;Broker broker(engine,directory/"churn",Broker::Limits{1});auto principal=pair(broker,"a","Owner"),other=pair(broker,"b","Other");
  require(call(broker,"same-client","hello",principal).value("ok",false),"Same client may authenticate a separate connection");
  std::string workspace;Json retained_tab;
  for(int i=0;i<1025;++i){
    auto created=create_only(broker,"a",workspace);require(created.value("ok",false),"Retirement/recreation churn must not hit a lifetime quota");
    const auto id=created["result"]["agentSessionId"].get<std::string>();workspace=created["result"]["workspaceId"];
    if(i==0){
      require(code(create_only(broker,"b"))=="CAPACITY_EXCEEDED","Concurrent cap is global across clients");
      require(code(call(broker,"b","workers.retire",{{"agentSessionId",id}}))=="SESSION_DENIED","Another client cannot retire a worker");
      require(code(call(broker,"same-client","workers.retire",{{"agentSessionId",id}}))=="SESSION_CONNECTED","Another live attachment cannot retire the worker");
      require(call(broker,"a","workers.resume",{{"agentSessionId",id}}).value("ok",false),"Idempotent same-attachment resume works at full capacity");
      auto tab=call(broker,"a","tabs.create",{{"agentSessionId",id},{"workspaceId",workspace}});retained_tab=tab["result"];
      engine.event("tab.navigated",{{"tabId",retained_tab["tabId"]},{"documentId","unchanged-live-document"}});
      const auto info=call(broker,"a","workers.list")["result"];
      require(info["limits"]["connectedWorkers"]==1 && info["limits"]["disconnectedCache"]==256 && info["connectedWorkerCount"]==1,"Worker list exposes configured admission limits");
    }
    const auto calls=engine.call_count();const auto retired=call(broker,"a","workers.retire",{{"agentSessionId",id}});
    require(retired["result"]["status"]=="retired" && broker.state()["workers"].empty(),"Quiescent retirement immediately erases only worker metadata");
    require(engine.call_count()==calls,"Retirement makes zero browser engine calls");
    require(code(call(broker,"a","workers.resume",{{"agentSessionId",id}}))=="SESSION_DENIED","Retired worker cannot resume");
    const auto tabs=broker.state()["tabs"];require(tabs.size()==1 && tabs[0]["tabId"]==retained_tab["tabId"] && tabs[0]["documentId"]=="unchanged-live-document" && tabs[0]["ownerSessionId"]=="","Churn preserves live tab identity/document/workspace");
  }
  std::string oldest,recent;
  for(int i=0;i<260;++i){
    auto created=create_only(broker,"a",workspace);require(created.value("ok",false),"Disconnected churn retains reusable concurrent admission");
    recent=created["result"]["agentSessionId"];if(!i)oldest=recent;
    broker.disconnect("a");require(call(broker,"a","hello",principal).value("ok",false),"Fixture reconnect succeeds");
    require(broker.state()["workers"].size()<=256,"Disconnected quiescent cache is bounded");
  }
  require(code(call(broker,"a","workers.resume",{{"agentSessionId",oldest}}))=="SESSION_DENIED","Oldest quiescent disconnected handle is evicted");
  require(call(broker,"a","workers.resume",{{"agentSessionId",recent}}).value("ok",false),"Newest disconnected handle remains resumable");
  broker.disconnect("a");call(broker,"a","hello",principal);auto fresh=create_only(broker,"a",workspace);require(fresh.value("ok",false),"Disconnect frees concurrent capacity");
  require(code(call(broker,"a","workers.resume",{{"agentSessionId",recent}}))=="CAPACITY_EXCEEDED","Resuming a disconnected worker consumes concurrent capacity");
  call(broker,"a","workers.retire",{{"agentSessionId",fresh["result"]["agentSessionId"]}});
  require(call(broker,"a","workers.resume",{{"agentSessionId",recent}}).value("ok",false),"Retirement makes admission available for resume");
}
void worker_retirement_boundaries(const std::filesystem::path& directory) {
  FakeEngine engine;Broker broker(engine,directory,Broker::Limits{2});pair(broker,"host","Owner");auto a=worker(broker,"host","A");
  auto second=create_only(broker,"host",a.workspace);const std::string b=second["result"]["agentSessionId"];
  auto params=action_params(broker,a,"retire-active");Json active,queued;
  broker.dispatch("host",{{"method","page.click"},{"params",params}},[&](Json value){active=std::move(value);});engine.wait_pending(1);
  auto next=params;next["operationId"]="retire-queued";broker.dispatch("host",{{"method","page.click"},{"params",next}},[&](Json value){queued=std::move(value);});
  auto before=engine.call_count();auto retired=call(broker,"host","workers.retire",{{"agentSessionId",a.session}});
  require(retired["result"]["status"]=="retiring" && worker_row(broker,a.session)["state"]=="retiring","In-flight retirement stays visible until input balances");
  require(code(queued)=="SESSION_RETIRED" && queued["dispatchStatus"]=="not_dispatched","Retirement cancels queued input honestly");
  require(code(call(broker,"host","workers.resume",{{"agentSessionId",a.session}}))=="SESSION_RETIRED","Draining worker cannot resume");
  engine.event("tab.created",{{"tabId","late-retirement-popup"},{"workspaceId",a.workspace},{"openerTabId",a.tab["tabId"]}});
  auto third=create_only(broker,"host",a.workspace);require(third.value("ok",false),"Retiring worker no longer consumes connected admission");
  require(engine.call_count()==before+1,"Retirement and late popup handling issue no engine calls");
  engine.complete("retire-active");require(active.value("ok",false),"Already dispatched gesture retains actual completion");
  require(worker_row(broker,a.session).is_null(),"Retiring worker is erased after clean input completion");
  const auto drained=broker.state();for(const auto& tab:drained["tabs"])require(tab["ownerSessionId"]=="" && !tab["handoffPending"].get<bool>(),"Late popup drains with its original control group");
  require(call(broker,"host","operations.get",{{"operationId","retire-active"}})["result"]["state"]=="completed","Retirement preserves the operation journal outcome");
  call(broker,"host","workers.retire",{{"agentSessionId",third["result"]["agentSessionId"]}});
  auto d=worker(broker,"host","D",a.workspace);auto dp=action_params(broker,d,"outgoing-transfer");
  broker.dispatch("host",{{"method","page.click"},{"params",dp}},[](Json){});engine.wait_pending(1);
  auto handoff=d.base();handoff["expectedGeneration"]=d.tab["ownershipGeneration"];handoff["toSessionId"]=b;
  require(call(broker,"host","control.handoff",handoff)["result"]["handoffPending"],"Fixture transfer waits for active input");
  before=engine.call_count();call(broker,"host","workers.retire",{{"agentSessionId",d.session}});
  require(engine.call_count()==before,"Retiring outgoing owner does not operate the browser");engine.complete("outgoing-transfer");
  Worker target{"host",b,a.workspace,d.tab};require(call(broker,"host","control.status",target.base())["result"]["ownerSessionId"]==b,"Retiring outgoing owner preserves a valid accepted recipient");
  auto bp=action_params(broker,target,"incoming-transfer");broker.dispatch("host",{{"method","page.click"},{"params",bp}},[](Json){});engine.wait_pending(1);
  const auto incoming=create_only(broker,"host",a.workspace);const std::string incoming_id=incoming["result"]["agentSessionId"];
  handoff=target.base();handoff["expectedGeneration"]=bp["ownershipGeneration"];handoff["toSessionId"]=incoming_id;call(broker,"host","control.handoff",handoff);
  before=engine.call_count();call(broker,"host","workers.retire",{{"agentSessionId",incoming_id}});require(engine.call_count()==before,"Retiring incoming recipient is metadata-only");
  engine.event("tab.created",{{"tabId","late-incoming-popup"},{"workspaceId",a.workspace},{"openerTabId",d.tab["tabId"]}});engine.complete("incoming-transfer");
  require(call(broker,"host","control.status",target.base())["result"]["ownerSessionId"]=="","Retired incoming recipient cannot receive ownership");
  require(worker_row(broker,incoming_id).is_null(),"No dangling retired recipient remains");
  auto acquisition=target.base();auto status=call(broker,"host","control.status",target.base())["result"];acquisition["expectedGeneration"]=status["ownershipGeneration"];call(broker,"host","control.acquire",acquisition);
  auto guarded=action_params(broker,target,"retire-before-engine");engine.delay_guard=true;Json guard_result;
  broker.dispatch("host",{{"method","page.click"},{"params",guarded}},[&](Json value){guard_result=std::move(value);});engine.wait_guard("retire-before-engine");
  before=engine.call_count();call(broker,"host","workers.retire",{{"agentSessionId",b}});engine.dispatch_guard("retire-before-engine");
  require(code(guard_result)=="DISPATCH_CANCELLED" && guard_result["dispatchStatus"]=="not_dispatched" && engine.call_count()==before,"Retirement cancels already-queued UI dispatch without input");
  require(worker_row(broker,b).is_null(),"Cancelled engine reservation does not pin retired metadata");
}
void worker_late_callbacks(const std::filesystem::path& directory) {
  FakeEngine engine;Broker broker(engine,directory,Broker::Limits{2});auto principal=pair(broker,"old","Callback owner");auto a=worker(broker,"old","A");
  engine.delay_observe=true;Json read;
  broker.dispatch("old",{{"method","page.observe"},{"params",a.base()}},[&](Json value){read=std::move(value);});
  broker.disconnect("old");call(broker,"new","hello",principal);require(call(broker,"new","workers.resume",{{"agentSessionId",a.session}}).value("ok",false),"Disconnected observer can resume on a new attachment");
  engine.complete_observation();require(code(read)=="SESSION_CHANGED","Old observation cannot cross disconnect/resume attachment generations");engine.delay_observe=false;a.connection="new";
  auto before=engine.call_count();broker.disconnect("new");call(broker,"new","hello",principal);
  require(call(broker,"new","workers.retire",{{"agentSessionId",a.session}})["result"]["status"]=="retired","Same client may retire a disconnected session");require(engine.call_count()==before,"Disconnected retirement is browser-invisible");
  auto b=worker(broker,"new","B",a.workspace);engine.delay_metadata=true;Json metadata;
  broker.dispatch("new",{{"method","files.downloads"},{"params",b.base()}},[&](Json value){metadata=std::move(value);});
  require(call(broker,"new","workers.retire",{{"agentSessionId",b.session}})["result"]["status"]=="retiring","Metadata callback pins retiring identity until it is rejected");
  engine.held_metadata.at("files.downloads")(success({{"downloads",Json::array({{{"name","must-be-withheld"}}})}}));
  require(code(metadata)=="SESSION_RETIRED" && metadata.dump().find("must-be-withheld")==std::string::npos && worker_row(broker,b.session).is_null(),"Retirement withholds late metadata and then reclaims worker");engine.delay_metadata=false;
  engine.delay_create="workspace.ensure";Json created;
  broker.dispatch("new",{{"method","workers.create"},{"params",{{"name","pending"},{"workspaceId",a.workspace}}}},[&](Json value){created=std::move(value);});
  auto rows=call(broker,"new","workers.list")["result"]["workers"];require(rows.size()==1,"Pending worker is tracked");const std::string pending=rows[0]["agentSessionId"];
  call(broker,"new","workers.retire",{{"agentSessionId",pending}});engine.complete_create();
  require(code(created)=="SESSION_RETIRED" && worker_row(broker,pending).is_null(),"Late workspace initialization cannot resurrect retired worker");engine.delay_create.clear();
  auto c=worker(broker,"new","C",a.workspace);engine.delay_create="tabs.create";Json late_tab;
  broker.dispatch("new",{{"method","tabs.create"},{"params",{{"agentSessionId",c.session},{"workspaceId",c.workspace}}}},[&](Json value){late_tab=std::move(value);});
  const std::string late_id=engine.held_creates.front().params["tabId"];call(broker,"new","workers.retire",{{"agentSessionId",c.session}});
  engine.event("tab.created",{{"tabId",late_id},{"workspaceId",c.workspace}});engine.complete_create();engine.delay_create.clear();
  require(code(late_tab)=="SESSION_RETIRED" && worker_row(broker,c.session).is_null(),"Late tab reply is not delivered to a retired worker");
  const auto created_state=broker.state();bool retained=false;for(const auto& tab:created_state["tabs"])if(tab["tabId"]==late_id){retained=true;require(tab["ownerSessionId"]=="","Late-created page cannot resurrect retired ownership");}require(retained,"Retirement preserves an already accepted new tab");
  auto d=worker(broker,"new","D",a.workspace);engine.throw_command="page.observe";
  require(code(call(broker,"new","page.observe",d.base()))=="OUTCOME_UNKNOWN","Thrown read engine failure is reported");engine.throw_command.clear();
  require(call(broker,"new","workers.retire",{{"agentSessionId",d.session}})["result"]["status"]=="retired","Thrown read cannot strand callback references");
  auto e=worker(broker,"new","E",a.workspace);auto params=action_params(broker,e,"malformed-lifecycle-completion");Json mutation;
  broker.dispatch("new",{{"method","page.click"},{"params",params}},[&](Json value){mutation=std::move(value);});engine.wait_pending(1);
  require(call(broker,"new","workers.retire",{{"agentSessionId",e.session}})["result"]["status"]=="retiring","Malformed completion fixture first waits for accepted input");
  engine.complete("malformed-lifecycle-completion",{{"ok","bad"}});
  require(code(mutation)=="OUTCOME_UNKNOWN" && mutation["dispatchStatus"]=="dispatched","Malformed post-dispatch completion does not imply that no input happened");
  require(worker_row(broker,e.session).is_null(),"Malformed engine completion does not strand retiring identity");
  const auto completed_state=broker.state();for(const auto& tab:completed_state["tabs"])require(!tab["inputBusy"].get<bool>() && !tab["handoffPending"].get<bool>(),"Malformed completion drains the ownership/input barrier");
}
void security_and_handoff(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine, directory);
  require(code(call(broker, "unpaired", "workers.list")) == "UNAUTHORIZED", "Unpaired connection cannot list workers");
  auto alice = pair(broker, "alice", "Alice host"); auto bob = pair(broker, "bob", "Bob host");
  auto first = worker(broker, "alice", "worker 1"), second = worker(broker, "bob", "worker 2");
  require(first.workspace != second.workspace, "Workers receive isolated persistent workspaces");
  auto forged = first.base(); forged["clientId"] = alice["clientId"];
  require(code(call(broker, "bob", "tabs.list", forged)) == "SESSION_DENIED", "Claimed client identity cannot forge a worker");
  auto shared = second.base(); shared["workspaceId"] = first.workspace; shared["tabId"] = first.tab["tabId"];
  require(code(call(broker, "bob", "page.observe", shared)) == "WORKSPACE_DENIED", "Workspace access defaults to deny");
  auto handoff = first.base(); handoff["toSessionId"] = second.session; handoff["expectedGeneration"] = first.tab["ownershipGeneration"];
  require(code(call(broker, "alice", "control.handoff", handoff)) == "HANDOFF_DENIED", "Handoff never grants workspace permission itself");
  require(share_fixture(broker,first.workspace, bob["clientId"]), "Human grants workspace access");
  auto parameters = action_params(broker, first, "first-input"); Json first_reply, queued_reply;
  auto account_scope = first.base();
  require(call(broker, "alice", "auth.accounts", account_scope)["result"]["accounts"].empty(), "Pairing does not grant vault accounts");
  auto login = parameters; login["operationId"] = "login-without-grant"; login["accountId"] = "allowed-account";
  require(code(call(broker, "alice", "auth.login", login)) == "ACCOUNT_DENIED", "Login requires a native account grant");
  require(broker.grant_account(alice["clientId"], first.workspace, "allowed-account", "https://example.test"), "Native account grant can bind an exact origin");
  auto accounts = call(broker, "alice", "auth.accounts", account_scope)["result"]["accounts"];
  require(accounts.size() == 1 && accounts[0]["accountId"] == "allowed-account" && !accounts[0].contains("username"), "Account listing exposes only granted metadata");
  require(!broker.grant_account(alice["clientId"], first.workspace, "allowed-account", "http://example.test"), "Credential grants require HTTPS origins");
  login["operationId"] = "granted-login"; login["grantedOrigin"] = "https://attacker.test"; Json login_result;
  broker.dispatch("alice", {{"method", "auth.login"}, {"params", login}}, [&](Json result) { login_result = std::move(result); });
  engine.wait_pending(1);
  require(engine.pending_params("granted-login")["grantedOrigin"] == "https://example.test", "Engine receives broker-validated origin, never a claimed origin");
  engine.complete("granted-login"); require(login_result.value("ok", false), "Granted login can reach protected engine path");
  parameters = action_params(broker, first, "first-input");
  broker.dispatch("alice", {{"method", "page.click"}, {"params", parameters}}, [&](Json result) { first_reply = std::move(result); });
  auto queued = parameters; queued["operationId"] = "queued-input";
  broker.dispatch("alice", {{"method", "page.click"}, {"params", queued}}, [&](Json result) { queued_reply = std::move(result); });
  engine.wait_pending(1);
  auto count = engine.call_count(); auto transfer = call(broker, "alice", "control.handoff", handoff);
  require(transfer["result"]["handoffPending"], "Transfer waits for finite input to balance");
  require(code(queued_reply) == "OWNERSHIP_CHANGED" && queued_reply["dispatchStatus"] == "not_dispatched", "Handoff cancels only undispatched commands");
  require(engine.call_count() == count, "Handoff issues no engine operation");
  engine.complete("first-input");
  auto state = call(broker, "bob", "control.status", shared)["result"];
  require(state["ownerSessionId"] == second.session && !state["handoffPending"], "Owner changes after active transaction finishes");
  require(state["workspaceId"] == first.workspace && state["tabId"] == first.tab["tabId"], "Transfer preserves source workspace and loaded tab");
  require(engine.call_count() == count, "Ownership commit does not focus, reload, observe, or change frame pacing");
  auto new_action = shared; new_action["operationId"] = "needs-observation"; new_action["ownershipGeneration"] = state["ownershipGeneration"]; new_action["observationId"] = parameters["observationId"];
  require(code(call(broker, "bob", "page.click", new_action)) == "OBSERVATION_REQUIRED", "Recipient must observe separately after handoff");
  auto snapshot = call(broker, "bob", "page.observe", shared);
  new_action["observationId"] = snapshot["result"]["observationId"]; new_action["operationId"] = "second-input";
  Json second_reply; broker.dispatch("bob", {{"method", "page.click"}, {"params", new_action}}, [&](Json result) { second_reply = std::move(result); });
  engine.wait_pending(1); engine.complete("second-input"); require(second_reply.value("ok", false), "Recipient can use the same loaded tab");
  auto retry_count = engine.call_count(); auto retry = call(broker, "bob", "page.click", new_action);
  require(retry == second_reply && engine.call_count() == retry_count, "Operation retry returns journal entry without second dispatch");
  auto conflict = new_action; conflict["elementRef"] = "different";
  require(code(call(broker, "bob", "page.click", conflict)) == "OPERATION_CONFLICT", "Operation ID cannot be reused for different work");
  engine.event("auth.protected", {{"tabId", first.tab["tabId"]}, {"protected", true}});
  require(code(call(broker, "bob", "page.screenshot", shared)) == "SENSITIVE_AUTH_IN_PROGRESS", "Protected document prevents screenshots");
  require(code(call(broker, "bob", "page.observe", shared)) == "SENSITIVE_AUTH_IN_PROGRESS", "Protected document prevents detailed observations");
  engine.event("auth.protected", {{"tabId", first.tab["tabId"]}, {"protected", false}});
  auto nav = shared; nav["operationId"] = "bad-navigation"; nav["ownershipGeneration"] = state["ownershipGeneration"]; nav["url"] = "file:///C:/private";
  require(code(call(broker, "bob", "page.navigate", nav)) == "URL_DENIED", "File navigation is not delegated");
  require(!broker.human_controls(first.tab["tabId"]), "An agent-owned tab keeps the passkey gate");
  count = engine.call_count(); broker.human_acquire(first.tab["tabId"]);
  require(engine.call_count() == count, "Human ownership acquisition changes only broker metadata");
  require(call(broker, "bob", "control.status", shared)["result"]["ownerSessionId"] == "human", "Human can take control");
  require(broker.human_controls(first.tab["tabId"]), "A human-owned tab uses passkeys without the agent gate");
  broker.human_release(first.tab["tabId"], second.session);
  require(engine.call_count() == count, "Human release changes only broker metadata");
  require(!broker.human_controls(first.tab["tabId"]), "Releasing to an agent restores the passkey gate");
  require(!broker.human_controls("missing-tab"), "Unknown tabs are never human-controlled");
  const auto before_refusal = call(broker, "bob", "control.status", shared)["result"];
  require(!before_refusal["passkeyNeedsHuman"].get<bool>(), "No passkey request has been refused yet");
  engine.event("passkey.refused", {{"tabId", first.tab["tabId"]}});
  const auto after_refusal = call(broker, "bob", "control.status", shared)["result"];
  require(after_refusal["passkeyNeedsHuman"].get<bool>(), "A refused passkey request tells the agent that the human must act");
  require(after_refusal["ownerSessionId"] == before_refusal["ownerSessionId"] && after_refusal["ownershipGeneration"] == before_refusal["ownershipGeneration"],
    "A refused passkey request does not change ownership");
  engine.event("tab.navigated", {{"tabId", first.tab["tabId"]}, {"documentId", "after-passkey-refusal"}});
  require(!call(broker, "bob", "control.status", shared)["result"]["passkeyNeedsHuman"].get<bool>(), "Navigation clears the passkey notice");
  std::ifstream file(directory / "broker-state.json"); std::string saved((std::istreambuf_iterator<char>(file)), {});
  require(saved.find(alice["token"].get<std::string>()) == std::string::npos, "Pair token is not persisted in plaintext");
}
Json native_tab(Broker& broker,const Json& tab_id) {
  const auto state=broker.state();
  for(const auto& row:state["tabs"])if(row["tabId"]==tab_id)return row;
  throw std::runtime_error("Expected the tab in native state");
}
void attention_requests(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine, directory);
  const auto owner_client = pair(broker, "attention", "Attention host"); const auto peer_client = pair(broker, "attention-peer", "Peer host");
  auto owner = worker(broker, "attention", "Owner");
  require(share_fixture(broker, owner.workspace, peer_client["clientId"]), "Human shares the workspace with another client");
  auto peer = worker(broker, "attention-peer", "Peer", owner.workspace);
  const auto tab_id = owner.tab["tabId"];
  auto status = call(broker, "attention", "control.status", owner.base())["result"];
  require(!status["attentionRequested"].get<bool>() && !status["attentionSeen"].get<bool>() && !native_tab(broker, tab_id)["attentionRequested"].get<bool>(), "No help request exists by default");
  auto request = owner.base(); request["ownershipGeneration"] = status["ownershipGeneration"]; request["reason"] = "Solve the CAPTCHA, then tell me to continue.";
  const auto calls = engine.call_count();
  auto shared = peer.base(); shared["tabId"] = tab_id;
  auto foreign = shared; foreign["ownershipGeneration"] = status["ownershipGeneration"];
  require(code(call(broker, "attention-peer", "attention.request", foreign)) == "NOT_OWNER" && code(call(broker, "attention-peer", "attention.clear", foreign)) == "NOT_OWNER", "Only the owner can ask for or withdraw help on a shared tab");
  auto stale = request; stale["ownershipGeneration"] = status["ownershipGeneration"].get<uint64_t>() + 1;
  require(code(call(broker, "attention", "attention.request", stale)) == "OWNERSHIP_CHANGED", "A stale generation cannot raise a request");
  auto missing = request; missing.erase("ownershipGeneration");
  require(code(call(broker, "attention", "attention.request", missing)) == "OWNERSHIP_CHANGED", "A request requires the current generation");
  for (const Json& reason : {Json(""), Json("   "), Json("two\nlines"), Json("tab\tseparated"), Json("\xE2\x80\xAE" "desrever"), Json("hidden\xE2\x80\x8B" "space"), Json(std::string(201, 'a')), Json("\xC0\xAF"), Json(5)}) {
    auto invalid = request; invalid["reason"] = reason;
    require(code(call(broker, "attention", "attention.request", invalid)) == "INVALID_REASON", "Malformed, multi-line, invisible or oversized notes are refused");
  }
  require(!native_tab(broker, tab_id)["attentionRequested"].get<bool>(), "Refused requests leave no help request behind");
  for (const auto* reason : {"\xE9\x9C\x80\xE8\xA6\x81\xE6\x82\xA8\xE5\xAE\x8C\xE6\x88\x90\xE9\xAA\x8C\xE8\xAF\x81", "\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB ready"}) {
    auto valid = request; valid["reason"] = reason;
    require(call(broker, "attention", "attention.request", valid).value("ok", false), "Ordinary Unicode notes, including joined emoji, are accepted");
    require(call(broker, "attention", "attention.clear", valid).value("ok", false), "The owner can withdraw a request");
  }
  auto longest = request; longest["reason"] = std::string(200, 'a');
  require(call(broker, "attention", "attention.request", longest).value("ok", false) && call(broker, "attention", "attention.clear", longest).value("ok", false), "A 200-character note is accepted");
  const auto requested = call(broker, "attention", "attention.request", request);
  require(requested.value("ok", false) && requested["result"]["attentionRequested"].get<bool>() && !requested["result"]["attentionSeen"].get<bool>() && requested["result"]["attentionReason"] == request["reason"],
    "The owner's request is reported with its note");
  require(!requested["result"].contains("attentionSequence"), "Native notification bookkeeping is not returned to agents");
  require(engine.call_count() == calls, "Asking for help sends no browser command");
  auto row = native_tab(broker, tab_id);
  require(row["attentionRequested"].get<bool>() && row["attentionReason"] == request["reason"] && row["attentionSequence"].is_number_unsigned() && row["ownerSessionId"] == owner.session,
    "Native UI receives the request, note and owner for its notification");
  const auto sequence = row["attentionSequence"].get<uint64_t>();
  const auto peer_view = call(broker, "attention-peer", "control.status", shared)["result"];
  require(peer_view["attentionRequested"].get<bool>() && !peer_view.contains("attentionReason"), "Another client sees that help was requested, never the agent's note");
  require(call(broker, "attention", "tabs.list", {{"agentSessionId", owner.session}, {"workspaceId", owner.workspace}}).dump().find("Solve the CAPTCHA") != std::string::npos, "The requester reads its own note in tab listings");
  request["reason"] = "Updated note";
  require(call(broker, "attention", "attention.request", request).value("ok", false), "Repeating an active request succeeds");
  row = native_tab(broker, tab_id);
  require(row["attentionSequence"] == sequence && row["attentionReason"] == "Updated note", "Repeating an active request updates its note without a new notification");
  engine.event("human.input", {{"tabId", tab_id}, {"busy", true}, {"pauseUntil", nullptr}});
  require(native_tab(broker, tab_id)["attentionRequested"].get<bool>(), "The person's page input while helping keeps the request and ownership");
  engine.event("human.idle", {{"tabId", tab_id}});
  broker.attention_seen("missing-tab");
  broker.attention_seen(tab_id);
  status = call(broker, "attention", "control.status", owner.base())["result"];
  require(status["attentionRequested"].get<bool>() && status["attentionSeen"].get<bool>(), "Native presence marks the request seen without withdrawing it");
  require(call(broker, "attention", "attention.request", request)["result"]["attentionSeen"].get<bool>(), "Repeating a seen request keeps it seen");
  require(call(broker, "attention", "attention.clear", request).value("ok", false) && !call(broker, "attention", "control.status", owner.base())["result"]["attentionRequested"].get<bool>(), "Clearing withdraws the request");
  require(call(broker, "attention", "attention.clear", request).value("ok", false), "Clearing with no request is harmless");
  require(call(broker, "attention", "attention.request", request).value("ok", false), "The owner can ask again");
  row = native_tab(broker, tab_id);
  require(row["attentionSequence"].get<uint64_t>() > sequence && !row["attentionSeen"].get<bool>(), "A new request is distinct and unseen");
  broker.dismiss_attention(tab_id);
  require(!native_tab(broker, tab_id)["attentionRequested"].get<bool>(), "The person can dismiss a request natively");
  require(call(broker, "attention", "attention.request", request).value("ok", false), "Dismissal does not revoke the owner's ability to ask again");
  broker.human_acquire(tab_id);
  require(!native_tab(broker, tab_id)["attentionRequested"].get<bool>() && code(call(broker, "attention", "attention.request", request)) == "OWNERSHIP_CHANGED", "Taking ownership ends the request");
  broker.human_release(tab_id, owner.session);
  status = call(broker, "attention", "control.status", owner.base())["result"];
  require(status["ownerSessionId"] == owner.session && !status["attentionRequested"].get<bool>(), "A request does not return with an ownership round trip");
  request["ownershipGeneration"] = status["ownershipGeneration"];
  require(call(broker, "attention", "attention.request", request).value("ok", false), "The returned owner can ask with its new generation");
  ClientPolicy read_only; read_only.capabilities = {};
  require(broker.configure_client(owner_client["clientId"], read_only), "The person narrows the client to read-only");
  require(!native_tab(broker, tab_id)["attentionRequested"].get<bool>(), "Losing interaction permission ends the request");
  require(code(call(broker, "attention", "attention.request", request)) == "PERMISSION_DENIED", "A read-only client cannot ask for help");
  status = call(broker, "attention-peer", "control.status", peer.base())["result"];
  auto peer_request = peer.base(); peer_request["ownershipGeneration"] = status["ownershipGeneration"];
  require(call(broker, "attention-peer", "attention.request", peer_request).value("ok", false) && native_tab(broker, peer.tab["tabId"])["attentionRequested"].get<bool>(), "A request without a note is allowed");
  require(!native_tab(broker, peer.tab["tabId"]).contains("attentionReason"), "No note is reported when none was given");
  broker.disconnect("attention-peer");
  require(!native_tab(broker, peer.tab["tabId"])["attentionRequested"].get<bool>(), "Disconnecting the worker ends its request");
  require(engine.call_count() == calls, "Requests, dismissals and their lapses never send browser commands");
}
void persistent_attention(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine, directory);
  const auto credentials = pair(broker, "review", "Review host");
  auto owner = worker(broker, "review", "Reviewer");
  const auto marked = owner.tab["tabId"];
  auto scratch = owner; scratch.tab = call(broker, "review", "tabs.create", {{"agentSessionId", owner.session}, {"workspaceId", owner.workspace}})["result"];
  auto revoked = owner; revoked.tab = call(broker, "review", "tabs.create", {{"agentSessionId", owner.session}, {"workspaceId", owner.workspace}})["result"];
  auto dismissed = owner; dismissed.tab = call(broker, "review", "tabs.create", {{"agentSessionId", owner.session}, {"workspaceId", owner.workspace}})["result"];
  auto request = owner.base(); request["ownershipGeneration"] = call(broker, "review", "control.status", owner.base())["result"]["ownershipGeneration"];
  request["reason"] = "Application form filled; ready for your review"; request["persist"] = "yes";
  require(code(call(broker, "review", "attention.request", request)) == "INVALID_REQUEST" && !native_tab(broker, marked)["attentionRequested"].get<bool>(), "persist must be a boolean and a refused request leaves no mark");
  request["persist"] = true;
  const auto calls = engine.call_count();
  const auto requested = call(broker, "review", "attention.request", request);
  require(requested.value("ok", false) && requested["result"]["attentionPersists"].get<bool>(), "The owner can mark a tab for review after it finishes");
  require(!requested["result"].contains("attentionSessionId"), "Native bookkeeping about the requester is not returned to agents");
  auto help = scratch.base(); help["ownershipGeneration"] = scratch.tab["ownershipGeneration"]; help["reason"] = "Solve the CAPTCHA";
  require(call(broker, "review", "attention.request", help).value("ok", false) && !native_tab(broker, scratch.tab["tabId"])["attentionPersists"].get<bool>(), "Ordinary help requests do not persist by default");
  auto lapsing = revoked.base(); lapsing["ownershipGeneration"] = revoked.tab["ownershipGeneration"]; lapsing["persist"] = true;
  require(call(broker, "review", "attention.request", lapsing).value("ok", false), "A second tab can be marked");
  auto dismissal = dismissed.base(); dismissal["ownershipGeneration"] = dismissed.tab["ownershipGeneration"]; dismissal["persist"] = true;
  require(call(broker, "review", "attention.request", dismissal).value("ok", false), "A third tab can be marked");

  broker.disconnect("review");
  auto row = native_tab(broker, marked);
  require(row["attentionRequested"].get<bool>() && row["attentionPersists"].get<bool>() && row["ownerSessionId"] == "" && row["attentionReason"] == request["reason"] && row["attentionSessionId"] == owner.session,
    "A marked request outlives its worker disconnecting and releasing the tab, and native UI still names the requester and note");
  require(!native_tab(broker, scratch.tab["tabId"])["attentionRequested"].get<bool>(), "Unmarked tabs stop asking for help when the worker leaves, so they do not all flash");
  broker.attention_seen(marked);
  require(native_tab(broker, marked)["attentionSeen"].get<bool>() && native_tab(broker, marked)["attentionRequested"].get<bool>(), "Seeing a marked tab keeps the mark until the person dismisses it");

  require(call(broker, "review-2", "hello", {{"clientId", credentials["clientId"]}, {"token", credentials["token"]}}).value("ok", false), "The host reconnects");
  require(call(broker, "review-2", "workers.resume", {{"agentSessionId", owner.session}}).value("ok", false), "The worker resumes");
  owner.connection = "review-2";
  auto status = call(broker, "review-2", "control.status", owner.base())["result"];
  require(call(broker, "review-2", "control.acquire", {{"agentSessionId", owner.session}, {"workspaceId", owner.workspace}, {"tabId", marked}, {"expectedGeneration", status["ownershipGeneration"]}}).value("ok", false), "The returning worker reacquires its tab");
  status = call(broker, "review-2", "control.status", owner.base())["result"];
  require(status["attentionRequested"].get<bool>() && status["attentionReason"] == request["reason"], "The mark stays when its own worker comes back to the tab");
  request["ownershipGeneration"] = status["ownershipGeneration"];
  require(call(broker, "review-2", "attention.clear", request).value("ok", false) && !native_tab(broker, marked)["attentionRequested"].get<bool>(), "The returning owner can withdraw its own mark");

  require(call(broker, "review-2", "attention.request", request).value("ok", false), "The owner marks the tab again");
  require(call(broker, "review-2", "workers.retire", {{"agentSessionId", owner.session}}).value("ok", false), "The worker retires");
  require(native_tab(broker, marked)["attentionRequested"].get<bool>(), "A marked request outlives its worker retiring");
  auto other = call(broker, "review-2", "workers.create", {{"name", "Next"}, {"workspaceId", owner.workspace}})["result"];
  auto taken = native_tab(broker, marked);
  require(call(broker, "review-2", "control.acquire", {{"agentSessionId", other["agentSessionId"]}, {"workspaceId", owner.workspace}, {"tabId", marked}, {"expectedGeneration", taken["ownershipGeneration"]}}).value("ok", false), "Another worker may take the released tab");
  require(!native_tab(broker, marked)["attentionRequested"].get<bool>(), "Another worker taking control ends the mark");
  taken = native_tab(broker, marked);
  require(call(broker, "review-2", "control.release", {{"agentSessionId", other["agentSessionId"]}, {"workspaceId", owner.workspace}, {"tabId", marked}, {"expectedGeneration", taken["ownershipGeneration"]}}).value("ok", false) &&
    !native_tab(broker, marked)["attentionRequested"].get<bool>(), "An ended mark does not return when the tab is released again");

  require(native_tab(broker, dismissed.tab["tabId"])["attentionRequested"].get<bool>(), "Other marked tabs are still waiting");
  broker.dismiss_attention(dismissed.tab["tabId"]);
  require(!native_tab(broker, dismissed.tab["tabId"])["attentionRequested"].get<bool>(), "The person dismisses a mark left behind");
  require(native_tab(broker, revoked.tab["tabId"])["attentionRequested"].get<bool>(), "Dismissing one mark leaves the others");
  ClientPolicy read_only; read_only.capabilities = {};
  require(broker.configure_client(credentials["clientId"], read_only) && !native_tab(broker, revoked.tab["tabId"])["attentionRequested"].get<bool>(), "Removing the client's interaction permission ends a mark left behind");
  require(broker.configure_client(credentials["clientId"], ClientPolicy::legacy(256)) && !native_tab(broker, revoked.tab["tabId"])["attentionRequested"].get<bool>(), "Restoring permission does not revive an ended mark");
  require(engine.call_count() == calls + 1, "Marks, their persistence and their ending send no browser command; only the new worker's workspace check did");
}
void agent_tab_close_setting(const std::filesystem::path& directory) {
  const auto setting = [](Broker& broker, const std::string& workspace) {
    const auto state = broker.state();
    for (const auto& row : state["workspaces"]) if (row["workspaceId"] == workspace) return row["agentsCanCloseTabs"].get<bool>();
    throw std::runtime_error("Expected the workspace in native state");
  };
  std::string automatic, human;
  {
    FakeEngine engine; Broker broker(engine, directory); pair(broker, "closer", "Closing host");
    auto agent = worker(broker, "closer", "Closer");
    automatic = agent.workspace;
    require(setting(broker, automatic), "Workspaces created automatically for agents allow agent closes by default");
    const auto listed = call(broker, "closer", "workspaces.list")["result"]["workspaces"];
    require(listed.size() == 1 && listed[0]["agentsCanCloseTabs"].get<bool>(), "Agents can read the setting before trying to close");
    Json opened; broker.open_human_workspace("about:blank", [&](Json value) { opened = std::move(value); }, false, "Handoff");
    require(opened.value("ok", false), "The person creates a workspace");
    const auto state = broker.state();
    for (const auto& row : state["workspaces"]) if (row["displayName"] == "Handoff") human = row["workspaceId"];
    require(!human.empty() && !setting(broker, human), "Workspaces the person creates keep agent tabs open by default");
    require(!broker.set_agents_close_tabs("missing-workspace", false), "Unknown workspaces cannot be configured");

    require(broker.set_agents_close_tabs(automatic, false) && !setting(broker, automatic), "The person turns agent closes off");
    auto close = agent.base(); close["ownershipGeneration"] = agent.tab["ownershipGeneration"]; close["operationId"] = "close-refused";
    const auto before = engine.call_count();
    require(code(call(broker, "closer", "tabs.close", close)) == "TAB_CLOSE_DISABLED", "The broker refuses an agent close when the workspace keeps tabs open");
    require(engine.call_count() == before && native_tab(broker, agent.tab["tabId"])["ownerSessionId"] == agent.session, "A refused close sends no browser command and leaves the tab and its owner unchanged");

    require(broker.set_agents_close_tabs(automatic, true), "The person allows agent closes again");
    engine.delay_guard = true; Json queued;
    close["operationId"] = "close-raced";
    broker.dispatch("closer", {{"method", "tabs.close"}, {"params", close}}, [&](Json value) { queued = std::move(value); });
    engine.wait_guard("close-raced");
    require(broker.set_agents_close_tabs(automatic, false), "The person turns agent closes off while one is queued");
    engine.dispatch_guard("close-raced");
    require(code(queued) == "DISPATCH_CANCELLED" && queued["dispatchStatus"] == "not_dispatched" && engine.command_count("tabs.close") == 0, "The setting is rechecked before dispatch, so a queued close never reaches the browser");
    engine.delay_guard = false;

    Json closed; broker.close_tabs({agent.tab["tabId"].get<std::string>()}, [&](Json value) { closed = std::move(value); });
    engine.wait_close(); engine.complete_close(success({{"closed", 1}}));
    require(closed.value("ok", false), "The person's own close is unaffected by the setting");
  }
  {
    FakeEngine engine; Broker broker(engine, directory);
    require(!setting(broker, automatic) && !setting(broker, human), "The setting survives a browser restart");
  }
  const auto path = directory / "broker-state.json";
  Json saved; { std::ifstream file(path); file >> saved; }
  for (auto& row : saved["workspaces"]) row.erase("agentsCanCloseTabs");
  { std::ofstream file(path, std::ios::binary | std::ios::trunc); file << saved.dump(2); }
  {
    FakeEngine engine; Broker broker(engine, directory);
    require(setting(broker, automatic) && setting(broker, human), "Workspaces saved before the setting existed keep allowing agent closes");
  }
}
void observation_races(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine, directory); pair(broker, "observer", "Observation host"); auto agent = worker(broker, "observer", "reader");
  auto params = action_params(broker, agent, "while-observing"); engine.delay_observe = true; Json read;
  broker.dispatch("observer", {{"method", "page.observe"}, {"params", agent.base()}}, [&](Json result) { read = std::move(result); });
  broker.dispatch("observer", {{"method", "page.click"}, {"params", params}}, [](Json) {});
  engine.wait_pending(1); engine.complete("while-observing"); engine.complete_observation();
  require(code(read) == "OBSERVATION_CHANGED", "Capture racing a dispatched action never returns stale evidence as current");
  broker.dispatch("observer", {{"method", "page.observe"}, {"params", agent.base()}}, [&](Json result) { read = std::move(result); });
  engine.event("auth.protected", {{"tabId", agent.tab["tabId"]}, {"protected", true}}); engine.complete_observation();
  require(code(read) == "SENSITIVE_AUTH_IN_PROGRESS", "In-flight observation is withheld when authentication begins");
  engine.event("auth.protected", {{"tabId", agent.tab["tabId"]}, {"protected", false}});
  broker.dispatch("observer", {{"method", "page.observe"}, {"params", agent.base()}}, [&](Json result) { read = std::move(result); });
  broker.human_acquire(agent.tab["tabId"]); engine.complete_observation();
  require(code(read) == "OWNERSHIP_CHANGED", "Capture racing human takeover requires a new observation");
}
void concurrent_workers_and_disconnect(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine, directory); auto credentials = pair(broker, "host", "Shared multi-agent host");
  std::vector<Worker> workers;
  std::vector<Json> results(12);
  std::vector<Json> parameters;
  for (unsigned agent = 0; agent < 4; ++agent) {
    auto one = worker(broker, "host", "agent " + std::to_string(agent));
    for (unsigned tab = 0; tab < 3; ++tab) {
      if (tab) { auto result = call(broker, "host", "tabs.create", {{"agentSessionId", one.session}, {"workspaceId", one.workspace}}); require(result.value("ok", false), "Parallel worker can open another tab"); one.tab = result["result"]; }
      workers.push_back(one); parameters.push_back(action_params(broker, one, "parallel_" + std::to_string(agent * 3 + tab)));
    }
  }
  for (size_t i = 0; i < workers.size(); ++i) broker.dispatch("host", {{"method", "page.click"}, {"params", parameters[i]}}, [&, i](Json result) { results[i] = std::move(result); });
  engine.wait_pending(12);
  broker.disconnect("host");
  auto hello = call(broker, "reconnected", "hello", credentials); require(hello.value("ok", false), "Paired client reconnects with persisted token");
  require(code(call(broker, "reconnected", "page.observe", workers[0].base())) == "SESSION_DISCONNECTED", "Disconnected worker requires explicit resume");
  for (int i = 11; i >= 0; --i) engine.complete("parallel_" + std::to_string(i));
  for (size_t i = 0; i < results.size(); ++i) require(results[i].value("ok", false), "Already dispatched commands report their actual completion");
  auto journal = call(broker, "reconnected", "operations.get", {{"operationId", "parallel_0"}});
  require(journal["result"]["state"] == "completed", "Reconnect can inspect prior operation outcome");
  auto resumed = call(broker, "reconnected", "workers.resume", {{"agentSessionId", workers[0].session}}); require(resumed.value("ok", false), "Worker can resume after disconnect");
  auto status = call(broker, "reconnected", "control.status", workers[0].base());
  require(status["result"]["ownerSessionId"] == "", "Disconnected workers do not silently regain control");
  auto acquisition = workers[0].base(); acquisition["expectedGeneration"] = status["result"]["ownershipGeneration"];
  auto acquire = call(broker, "reconnected", "control.acquire", acquisition); require(acquire.value("ok", false), "Resumed worker explicitly reacquires tab");
}
void revoked_metadata(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine, directory); auto principal = pair(broker, "metadata", "Metadata client"); auto agent = worker(broker, "metadata", "reader");
  require(broker.grant_account(principal["clientId"], agent.workspace, "allowed-account", "https://example.test"), "Metadata fixture grants an account");
  engine.delay_metadata = true; Json accounts, downloads;
  broker.dispatch("metadata", {{"method", "auth.accounts"}, {"params", agent.base()}}, [&](Json value) { accounts = std::move(value); });
  broker.dispatch("metadata", {{"method", "files.downloads"}, {"params", agent.base()}}, [&](Json value) { downloads = std::move(value); });
  require(broker.revoke_client(principal["clientId"]) == Broker::RevocationStatus::durable, "Native client revocation succeeds while reads are pending");
  engine.held_metadata.at("auth.accounts")(success({{"accounts", Json::array({{{"accountId", "allowed-account"}, {"origin", "https://example.test"}, {"label", "Private"}}})}}));
  engine.held_metadata.at("files.downloads")(success({{"downloads", Json::array({{{"name", "private-name.txt"}}})}}));
  require(code(accounts) == "ACCESS_REVOKED" && !accounts.contains("result"), "In-flight account metadata is withheld after revocation");
  require(code(downloads) == "ACCESS_REVOKED" && !downloads.contains("result"), "In-flight workspace metadata is withheld after revocation");
}
void popup_group_and_dialog(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine, directory); pair(broker, "group", "Group owner"); auto other = pair(broker, "other", "Recipient");
  auto source = worker(broker, "group", "source"), recipient = worker(broker, "other", "recipient");
  require(share_fixture(broker,source.workspace, other["clientId"]), "Popup recipient is granted source workspace");
  engine.event("tab.created", {{"tabId", "popup-existing"}, {"workspaceId", source.workspace}, {"openerTabId", source.tab["tabId"]}});
  Worker popup = source; popup.tab = {{"tabId", "popup-existing"}};
  auto parent_params = action_params(broker, source, "group-parent"), popup_params = action_params(broker, popup, "group-popup");
  broker.dispatch("group", {{"method", "page.click"}, {"params", parent_params}}, [](Json) {});
  broker.dispatch("group", {{"method", "page.click"}, {"params", popup_params}}, [](Json) {}); engine.wait_pending(2);
  Json queued_result; popup_params["operationId"] = "queued-popup";
  broker.dispatch("group", {{"method", "page.click"}, {"params", popup_params}}, [&](Json value) { queued_result = std::move(value); });
  auto transfer = source.base(); transfer["toSessionId"] = recipient.session; transfer["expectedGeneration"] = source.tab["ownershipGeneration"];
  const auto count = engine.call_count(); require(call(broker, "group", "control.handoff", transfer)["result"]["handoffPending"], "Group transfer waits for all accepted gestures");
  require(code(queued_result) == "OWNERSHIP_CHANGED" && queued_result["dispatchStatus"] == "not_dispatched", "Group transfer cancels popup queue");
  engine.event("tab.created", {{"tabId", "popup-late"}, {"workspaceId", source.workspace}, {"openerTabId", "popup-existing"}});
  auto late = source.base(); late["tabId"] = "popup-late";
  require(call(broker, "group", "control.status", late)["result"]["handoffPending"], "Popup arriving during transfer inherits pending barrier");
  engine.complete("group-parent"); require(call(broker, "group", "control.status", source.base())["result"]["handoffPending"], "Parent completion cannot strand active popup under old owner");
  engine.complete("group-popup");
  for (auto scope : {source.base(), popup.base(), late}) {
    const auto state = call(broker, "group", "control.status", scope)["result"];
    require(state["ownerSessionId"] == recipient.session && !state["handoffPending"] && state["controlGroupId"] == source.tab["tabId"], "All live group members commit atomically");
  }
  require(engine.call_count() == count, "Popup group ownership commit performs no engine operation");
  broker.human_acquire("popup-late");
  require(call(broker, "group", "control.status", source.base())["result"]["ownerSessionId"] == "human", "Human takeover from a popup covers the group");
  broker.human_release("popup-existing", source.session);
  parent_params = action_params(broker, source, "dialog-opening-click");
  broker.dispatch("group", {{"method", "page.click"}, {"params", parent_params}}, [](Json) {}); engine.wait_pending(1);
  auto dialog = source.base(); dialog["ownershipGeneration"] = parent_params["ownershipGeneration"]; dialog["operationId"] = "dialog-answer"; dialog["accept"] = true;
  broker.dispatch("group", {{"method", "page.dialog"}, {"params", dialog}}, [](Json) {}); engine.wait_pending(2);
  transfer["expectedGeneration"] = parent_params["ownershipGeneration"];
  require(call(broker, "group", "control.handoff", transfer)["result"]["handoffPending"], "Dialog response is part of the group input barrier");
  dialog["operationId"] = "dialog-after-freeze";
  require(code(call(broker, "group", "page.dialog", dialog)) == "NOT_OWNER", "Dialog side lane never bypasses frozen ownership");
  engine.complete("dialog-opening-click"); require(call(broker, "group", "control.status", source.base())["result"]["handoffPending"], "Handoff waits for dialog side reservation too");
  engine.complete("dialog-answer"); require(!call(broker, "group", "control.status", source.base())["result"]["handoffPending"].get<bool>(), "Dialog and input completion allow handoff");
}
void queued_engine_guard(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine, directory); pair(broker, "guard", "Guard owner"); auto source = worker(broker, "guard", "source");
  auto params = action_params(broker, source, "queued-ui-action"); engine.delay_guard = true; Json result;
  broker.dispatch("guard", {{"method", "page.click"}, {"params", params}}, [&](Json value) { result = std::move(value); }); engine.wait_guard("queued-ui-action");
  const auto count = engine.call_count(); engine.event("human.input", {{"tabId", source.tab["tabId"]}}); engine.event("human.idle", {{"tabId", source.tab["tabId"]}});
  engine.dispatch_guard("queued-ui-action");
  require(code(result) == "DISPATCH_CANCELLED" && result["dispatchStatus"] == "not_dispatched", "UI-thread permit cancels work interrupted after broker scheduling");
  require(engine.call_count() == count && engine.pending_count() == 0, "Denied engine permit sends no browser command");
  const auto status=call(broker, "guard", "control.status", source.base())["result"];
  require(status["ownerSessionId"] == source.session && status["ownershipGeneration"] == params["ownershipGeneration"] && !status["humanPaused"].get<bool>(), "Physical activity and idle preserve the worker's ownership and generation");
  require(status["requiresFreshObservation"].get<bool>(), "Cancelled queued engine operation still requires fresh evidence after idle");
}
void human_activity_pause(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine,directory); const auto principal=pair(broker,"activity","Activity owner");
  const auto other_principal=pair(broker,"other-activity","Other client");
  auto a=worker(broker,"activity","Main"),independent=worker(broker,"activity","Independent"),other=worker(broker,"other-activity","Other");
  require(share_fixture(broker,a.workspace,other_principal["clientId"]),"Another client may observe the shared workspace without owning this tab");
  auto peer=worker(broker,"other-activity","Shared peer",a.workspace);
  const auto initial=call(broker,a.connection,"control.status",a.base())["result"];
  require(initial["ownerSessionId"]==a.session && initial["humanActivityEpoch"]==0 && !initial["humanPaused"].get<bool>(),"Creating a tab automatically grants its worker ownership without a human pause");
  require(code(call(broker,"unauthenticated","control.activity"))=="UNAUTHORIZED","Activity notices require client authentication");
  const auto activity_before=call(broker,a.connection,"control.activity")["result"]["tabs"];
  require(activity_before.size()==2,"Client activity covers only its connected workers' owned tabs");

  auto params=action_params(broker,a,"activity-running"); engine.delay_guard=true; Json result,queued;
  broker.dispatch(a.connection,{{"method","page.click"},{"params",params}},[&](Json value){result=std::move(value);});
  engine.wait_guard("activity-running"); auto permit=engine.guard_permit("activity-running"); engine.dispatch_guard("activity-running");
  auto next=params;next["operationId"]="activity-queued";
  broker.dispatch(a.connection,{{"method","page.click"},{"params",next}},[&](Json value){queued=std::move(value);});
  const auto calls_before=engine.call_count();
  engine.event("human.input",{{"tabId",a.tab["tabId"]},{"busy",true},{"pauseUntil",nullptr},{"text","must-not-enter-activity-notices"}});
  auto paused=call(broker,a.connection,"control.status",a.base())["result"];
  require(paused["ownerSessionId"]==a.session && paused["ownershipGeneration"]==initial["ownershipGeneration"] && !paused["handoffPending"].get<bool>(),"Physical page input does not transfer or freeze ownership");
  require(paused["humanActivityEpoch"]==1 && paused["humanPaused"].get<bool>() && paused["humanPauseUntil"].is_null() && paused["requiresFreshObservation"].get<bool>(),"Held input reports a pause without a false idle deadline and invalidates evidence");
  require(code(queued)=="HUMAN_ACTIVITY" && queued["dispatchStatus"]=="not_dispatched","Human activity cancels queued mutations without replay");
  require(!permit(),"An in-flight continuation is denied immediately after physical activity");
  require(engine.call_count()==calls_before,"Recording human activity sends no synthetic browser command");
  auto rejected=params;rejected["operationId"]="activity-rejected";
  require(code(call(broker,a.connection,"page.click",rejected))=="HUMAN_INPUT_PAUSED","Mutation admission distinguishes temporary physical pause from lost ownership");
  require(code(call(broker,a.connection,"page.observe",a.base()))=="HUMAN_INPUT_PAUSED" && code(call(broker,a.connection,"page.screenshot",a.base()))=="HUMAN_INPUT_PAUSED","Snapshots cannot become fresh evidence during held activity");
  auto independent_params=action_params(broker,independent,"unrelated-action");
  broker.dispatch(independent.connection,{{"method","page.click"},{"params",independent_params}},[](Json){});engine.wait_guard("unrelated-action");engine.dispatch_guard("unrelated-action");engine.complete("unrelated-action");
  require(!call(broker,independent.connection,"control.status",independent.base())["result"]["humanPaused"].get<bool>(),"Unrelated tabs remain usable during a physical pause");

  constexpr int64_t deadline=2000000000123;
  engine.event("human.input",{{"tabId",a.tab["tabId"]},{"busy",false},{"pauseUntil",deadline}});
  paused=call(broker,a.connection,"control.status",a.base())["result"];
  require(paused["humanActivityEpoch"]==2 && paused["humanPauseUntil"]==deadline && paused["humanPaused"].get<bool>(),"Release records the engine's advisory cooldown deadline without ending the pause");
  const auto notices=call(broker,a.connection,"control.activity");
  require(notices.dump().find("must-not-enter-activity-notices")==std::string::npos && notices.dump().find("https://")==std::string::npos,"Activity notices contain trusted status only, never input text or page URLs");
  const auto other_notices=call(broker,other.connection,"control.activity");
  for(const auto& row:other_notices["result"]["tabs"])
    require(row["tabId"]!=a.tab["tabId"],"Workspace sharing does not disclose another client's owned-tab activity feed");
  const auto before_idle=engine.call_count();engine.event("human.idle",{{"tabId",a.tab["tabId"]}});
  require(engine.call_count()==before_idle && !permit(),"Idle neither replays input nor revives an interrupted continuation");
  engine.complete("activity-running",failure("input_interrupted","Physical activity interrupted this action"));
  require(result["dispatchStatus"]=="dispatched" && call(broker,a.connection,"operations.get",{{"operationId","activity-running"}})["result"]["state"]=="outcome_unknown","Interrupted dispatched input retains an honest uncertain outcome");
  const auto after_idle=call(broker,a.connection,"control.status",a.base())["result"];
  require(after_idle["ownerSessionId"]==a.session && after_idle["ownershipGeneration"]==initial["ownershipGeneration"] && !after_idle["humanPaused"].get<bool>() && after_idle["humanPauseUntil"].is_null() && after_idle["humanActivityEpoch"]==2,"Activity status remains available after idle without changing ownership");
  auto navigate=a.base();navigate["operationId"]="after-human-navigation";navigate["ownershipGeneration"]=initial["ownershipGeneration"];navigate["url"]="https://example.test/fresh";
  require(code(call(broker,a.connection,"page.navigate",navigate))=="OBSERVATION_REQUIRED","Navigation also requires new evidence after physical activity");
  require(code(call(broker,a.connection,"page.click",rejected))=="OBSERVATION_REQUIRED","Old element evidence cannot resume input after idle");
  auto peer_read=peer.base();peer_read["tabId"]=a.tab["tabId"];
  require(call(broker,peer.connection,"page.observe",peer_read).value("ok",false),"Authorized peers can inspect an idle shared tab");
  require(call(broker,a.connection,"control.status",a.base())["result"]["requiresFreshObservation"].get<bool>(),"Another worker's observation does not satisfy the owner's fresh-evidence requirement");
  require(!call(broker,peer.connection,"control.status",peer_read)["result"]["requiresFreshObservation"].get<bool>(),"Fresh-evidence status is specific to the requesting worker");
  require(call(broker,a.connection,"page.observe",a.base()).value("ok",false),"The unchanged owner can observe again after the pause");
  require(!call(broker,a.connection,"control.status",a.base())["result"]["requiresFreshObservation"].get<bool>(),"A fresh observation permits the unchanged owner to continue");
  broker.dispatch(a.connection,{{"method","page.navigate"},{"params",navigate}},[](Json){});engine.wait_guard("after-human-navigation");engine.dispatch_guard("after-human-navigation");engine.complete("after-human-navigation");
  require(engine.command_count("page.navigate")==1,"Fresh evidence permits exactly the newly requested navigation");

  engine.delay_observe=true;Json read;
  broker.dispatch(a.connection,{{"method","page.observe"},{"params",a.base()}},[&](Json value){read=std::move(value);});
  engine.event("human.input",{{"tabId",a.tab["tabId"]},{"busy",true}});engine.complete_observation();
  require(code(read)=="HUMAN_INPUT_PAUSED","An observation in flight when physical input starts is withheld");
  engine.event("human.idle",{{"tabId",a.tab["tabId"]}});engine.delay_observe=false;
  broker.human_acquire(a.tab["tabId"]);
  const auto taken=call(broker,a.connection,"control.status",a.base())["result"];
  require(taken["ownerSessionId"]=="human" && taken["ownershipGeneration"].get<uint64_t>()>initial["ownershipGeneration"].get<uint64_t>(),"Explicit native takeover still changes ownership and generation");
  const auto notices_after_takeover=call(broker,a.connection,"control.activity");
  for(const auto& row:notices_after_takeover["result"]["tabs"])
    require(row["tabId"]!=a.tab["tabId"],"Explicitly human-owned tabs are removed from the worker activity feed");
  broker.human_release(a.tab["tabId"],a.session);
  require(broker.revoke_client(principal["clientId"])==Broker::RevocationStatus::durable,"Physical-pause behavior preserves durable client revocation");
  require(code(call(broker,a.connection,"control.activity"))=="UNAUTHORIZED","Revoked clients cannot read activity notices");
}
void continuation_engine_guard(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine, directory); auto principal = pair(broker, "continue", "Continuation owner");
  auto source = worker(broker, "continue", "source");
  auto params = action_params(broker, source, "continued-action"); engine.delay_guard = true; Json result;
  broker.dispatch(source.connection, {{"method", "page.click"}, {"params", params}}, [&](Json value) { result = std::move(value); });
  engine.wait_guard("continued-action"); auto permit = engine.guard_permit("continued-action"); engine.dispatch_guard("continued-action");
  const auto operation = call(broker, source.connection, "operations.get", {{"operationId", "continued-action"}});
  const auto status = call(broker, source.connection, "control.status", source.base()); const auto count = engine.call_count();
  for (unsigned i = 0; i < 8; ++i) require(permit(), "An active operation can recheck its existing authority");
  require(engine.call_count() == count, "Continuation checks do not send extra browser commands");
  require(call(broker, source.connection, "operations.get", {{"operationId", "continued-action"}}) == operation &&
          call(broker, source.connection, "control.status", source.base()) == status,
          "Repeated permits preserve the existing dispatch and ownership metadata");
  engine.complete("continued-action"); require(result.value("ok", false) && result["dispatchStatus"] == "dispatched", "Repeated checks complete one dispatched operation");
  engine.delay_observe = true; Json observed;
  broker.dispatch(source.connection, {{"method", "page.observe"}, {"params", source.base()}}, [&](Json value) { observed = std::move(value); });
  require(observed.is_null(), "A fresh observation is pending after action completion");
  require(!permit() && !permit(), "A completed operation cannot continue using its retained permit");
  engine.complete_observation(); require(observed.value("ok", false), "Denied stale permits cannot invalidate a fresh observation");
  engine.delay_observe = false;

  params = action_params(broker, source, "handoff-continuation"); result = Json{};
  broker.dispatch(source.connection, {{"method", "page.click"}, {"params", params}}, [&](Json value) { result = std::move(value); });
  engine.wait_guard("handoff-continuation"); auto handoff_permit = engine.guard_permit("handoff-continuation"); engine.dispatch_guard("handoff-continuation");
  broker.human_acquire(source.tab["tabId"]);
  require(handoff_permit(), "Explicit takeover lets an already dispatched finite action drain under its unchanged authority");
  require(call(broker, source.connection, "control.status", source.base())["result"]["handoffPending"], "Explicit takeover retains the finite operation barrier until completion");
  engine.complete("handoff-continuation");
  require(result.value("ok",false) && result["dispatchStatus"] == "dispatched", "Explicit takeover retains the actual completion of already dispatched input");
  require(call(broker, source.connection, "control.status", source.base())["result"]["ownerSessionId"] == "human", "Engine completion releases the takeover barrier");
  require(!handoff_permit(), "The completed old operation cannot continue after takeover commits");
  broker.human_release(source.tab["tabId"], source.session);

  params = action_params(broker, source, "revoked-continuation"); result = Json{};
  broker.dispatch(source.connection, {{"method", "files.upload"}, {"params", params}}, [&](Json value) { result = std::move(value); });
  engine.wait_guard("revoked-continuation"); auto revoked_permit = engine.guard_permit("revoked-continuation"); engine.dispatch_guard("revoked-continuation");
  const auto before_revoke = engine.call_count();
  require(broker.revoke_client(principal["clientId"]) == Broker::RevocationStatus::durable, "Client revocation persists during an in-flight action");
  require(!revoked_permit() && !revoked_permit(), "Revoked clients cannot continue an already dispatched upload");
  require(engine.call_count() == before_revoke && result.is_null(), "Revocation checks issue no browser command and wait for engine cleanup");
  engine.complete("revoked-continuation", failure("input_interrupted", "Synthetic continuation stopped"));
  require(result["dispatchStatus"] == "dispatched", "Revoked continuation retains honest dispatch history after cleanup");
  const auto final_state = broker.state();
  require(final_state["tabs"].size() == 1 && final_state["tabs"][0]["ownerSessionId"] == "" && !final_state["tabs"][0]["handoffPending"].get<bool>(),
          "Revoked operation completion releases the group without granting a new owner");
}
void human_workspace_persistence(const std::filesystem::path& directory) {
  std::string private_id;
  { FakeEngine engine; Broker broker(engine, directory); Json value;
    broker.open_initial_human_workspace("about:blank", [&](Json result) { value = std::move(result); }); require(value.value("ok", false), "Initial human workspace opens");
    broker.open_initial_human_workspace("about:blank", [&](Json result) { value = std::move(result); }); require(broker.state()["workspaces"].size() == 1, "Initial human workspace uses stable profile identity");
    broker.open_human_workspace("about:blank", [&](Json result) { value = std::move(result); }, true); require(value["result"]["private"], "Native private flag reaches engine"); private_id = value["result"]["workspaceId"];
    auto principal = pair(broker, "private", "Agent"); require(!share_fixture(broker,private_id, principal["clientId"]), "Private human workspace cannot gain persistent agent grants");
  }
  { FakeEngine engine; Broker broker(engine, directory); auto state = broker.state(); require(state["workspaces"].size() == 1 && state["workspaces"][0]["workspaceId"] == "native-default", "Private workspaces are excluded from persistent broker metadata"); }
}
Json workspace_row(Broker& broker,const std::string& id) {
  const auto state=broker.state();for(const auto& row:state["workspaces"])if(row["workspaceId"]==id)return row;
  return Json{};
}
Json await_result(std::future<Json>& result) {
  require(result.wait_for(std::chrono::seconds(5))==std::future_status::ready,"Asynchronous workspace removal must complete");
  return result.get();
}
void workspace_removal_boundary(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine,directory);
  const auto first=pair(broker,"remove-a","First"),second=pair(broker,"remove-b","Second");
  auto a=worker(broker,"remove-a","Removing"),b=worker(broker,"remove-b","Keep");
  require(share_fixture(broker,a.workspace,second["clientId"]),"Second principal has a workspace grant before removal");
  require(broker.grant_account(first["clientId"],a.workspace,"account-a","https://example.test"),"Removed workspace has an account grant");
  require(broker.grant_account(second["clientId"],b.workspace,"account-b","https://example.test"),"Other workspace has a retained account grant");
  auto old=action_params(broker,a,"remove-closed-dialog");old["action"]="inspect";Json old_result;
  broker.dispatch(a.connection,{{"method","page.dialog"},{"params",old}},[&](Json value){old_result=std::move(value);});engine.wait_pending(1);
  engine.complete("remove-closed-dialog",success({{"dialog",{{"message","closed-tab-dialog-canary"}}}}));
  require(old_result.dump().find("closed-tab-dialog-canary")!=std::string::npos,"Fixture retains a completed website result before removal");
  engine.event("tab.closed",{{"tabId",a.tab["tabId"]}});
  a.tab=call(broker,a.connection,"tabs.create",{{"agentSessionId",a.session},{"workspaceId",a.workspace},{"url","https://example.test/"}})["result"];
  engine.event("tab.navigated",{{"tabId",b.tab["tabId"]},{"documentId","retained-document"}});
  const auto other_before=call(broker,b.connection,"control.status",b.base())["result"];
  require(code(call(broker,a.connection,"workspaces.remove",{{"workspaceId",a.workspace}}))=="HUMAN_REQUIRED","MCP cannot remove workspaces");
  Json denied; broker.remove_workspace("native-default",[&](Json value){denied=std::move(value);});
  require(code(denied)=="WORKSPACE_PROTECTED","Personal workspace cannot be removed");
  broker.remove_workspace("missing",[&](Json value){denied=std::move(value);});require(code(denied)=="WORKSPACE_UNKNOWN","Missing workspace is reported honestly");
  auto params=action_params(broker,a,"remove-active");Json active,queued;
  broker.dispatch(a.connection,{{"method","page.drag"},{"params",params}},[&](Json value){active=std::move(value);});engine.wait_pending(1);
  auto next=params;next["operationId"]="remove-queued";
  broker.dispatch(a.connection,{{"method","page.click"},{"params",next}},[&](Json value){queued=std::move(value);});
  auto handoff=a.base();handoff["expectedGeneration"]=a.tab["ownershipGeneration"];handoff["toSessionId"]=b.session;
  require(call(broker,a.connection,"control.handoff",handoff)["result"]["handoffPending"],"Outgoing transfer waits for the accepted gesture");
  auto removed=std::make_shared<std::promise<Json>>();auto final=removed->get_future();
  const auto engine_before=engine.call_count();
  broker.remove_workspace(a.workspace,[removed](Json value){removed->set_value(std::move(value));});
  require(final.wait_for(std::chrono::milliseconds(20))==std::future_status::timeout,"Removal waits for accepted finite input");
  require(engine.call_count()==engine_before && engine.removal_count()==0,"Removal does not close or inject input while a gesture is active");
  require(queued["dispatchStatus"]=="not_dispatched","Queued mutation is never replayed during removal");
  require(workspace_row(broker,a.workspace)["removalStatus"]=="draining","Native UI can display the input drain");
  require(!share_fixture(broker,a.workspace,first["clientId"]) && !broker.grant_account(first["clientId"],a.workspace,"new","https://example.test"),"Removed workspace cannot be re-granted");
  require(code(create_only(broker,b.connection,a.workspace))=="WORKSPACE_DENIED","Another live worker cannot reopen a removed workspace");
  require(call(broker,a.connection,"workspaces.list")["result"]["workspaces"].empty(),"Removed workspace immediately disappears from MCP grants");
  const auto old_status=call(broker,a.connection,"operations.get",{{"operationId","remove-closed-dialog"}});
  require(old_status["result"]["state"]=="completed" && old_status.dump().find("closed-tab-dialog-canary")==std::string::npos,"Removal scrubs retained content from already-closed tabs without losing outcome metadata");
  Json saved;std::ifstream(directory/"broker-state.json")>>saved;
  require(saved["removedWorkspaces"]==Json::array({a.workspace}),"Deletion marker is durable before browser closure");
  require(saved["workspaces"].size()==1 && saved["accountGrants"].size()==1,"Same durable record revokes workspace and account grants");
  engine.event("tab.created",{{"tabId","late-removal-popup"},{"workspaceId",a.workspace},{"openerTabId",a.tab["tabId"]}});
  engine.complete("remove-active",success({{"observation",{{"observationId","late-sensitive-snapshot"},{"text","removed-page-canary"}}}}));engine.wait_removal();
  require(active.value("ok",false) && active["dispatchStatus"]=="dispatched","Accepted gesture retains factual completion");
  require(active.dump().find("removed-page-canary")==std::string::npos && active["result"]["resultWithheld"].get<bool>(),"Late mutation retains outcome but never discloses removed workspace page data");
  require(workspace_row(broker,a.workspace)["removalStatus"]=="closing","Closure starts only after the finite gesture callback");
  engine.complete_removal(a.workspace,failure("close_failed","Synthetic close failure"));
  require(code(await_result(final))=="WORKSPACE_CLOSE_FAILED","Engine failure never reports a completed removal");
  require(workspace_row(broker,a.workspace)["removalStatus"]=="retry","Failed closure remains selectable for retry");
  auto retried=std::make_shared<std::promise<Json>>();auto retry=retried->get_future();broker.remove_workspace(a.workspace,[retried](Json value){retried->set_value(std::move(value));});
  engine.wait_removal();engine.complete_removal(a.workspace);
  const auto done=await_result(retry);require(done["result"]["status"]=="removed" && done["result"]["profileCleanup"]=="next_start","Completion distinguishes tab removal from next-start profile cleanup");
  require(workspace_row(broker,a.workspace).is_null() && broker.state()["tabs"].size()==1,"Late popup and original tabs disappear only on engine confirmation");
  require(call(broker,b.connection,"control.status",b.base())["result"]==other_before,"Removing one workspace preserves another live tab and its ownership");
  require(broker.state()["clients"].size()==2 && broker.state()["accountGrants"].size()==1,"Pairings and unrelated credential grants survive");
  require(call(broker,a.connection,"operations.get",{{"operationId","remove-active"}})["result"]["state"]=="completed","Operation outcome survives workspace removal");
  broker.remove_workspace(a.workspace,[&](Json value){denied=std::move(value);});require(denied["result"]["status"]=="removed","Repeated completed removal is idempotent");
}
void workspace_tab_cleanup(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine, directory); const auto principal = pair(broker, "cleanup", "Cleanup");
  auto a = worker(broker, "cleanup", "cleanup-agent"), keep = worker(broker, "cleanup", "other-workspace");
  Json opened; broker.open_human_tab(a.workspace, "https://example.test/human", [&](Json value) { opened = std::move(value); });
  require(opened.value("ok", false), "Human tab opens beside the agent's tab");
  const std::string human_tab = opened["result"]["tabId"];
  auto params = action_params(broker, a, "cleanup-active"); Json active, queued;
  broker.dispatch(a.connection, {{"method", "page.drag"}, {"params", params}}, [&](Json value) { active = std::move(value); }); engine.wait_pending(1);
  auto next = params; next["operationId"] = "cleanup-queued";
  broker.dispatch(a.connection, {{"method", "page.click"}, {"params", next}}, [&](Json value) { queued = std::move(value); });
  Json missing; broker.close_workspace_tabs("missing-workspace", [&](Json value) { missing = std::move(value); });
  require(code(missing) == "WORKSPACE_UNAVAILABLE", "Cleanup of an unknown workspace is refused honestly");
  auto closed = std::make_shared<std::promise<Json>>(); auto final = closed->get_future();
  broker.close_workspace_tabs(a.workspace, [closed](Json value) { closed->set_value(std::move(value)); });
  require(queued["dispatchStatus"] == "not_dispatched", "Cleanup cancels queued agent work before closing");
  auto late = params; late["operationId"] = "cleanup-late";
  require(code(call(broker, a.connection, "page.click", late)) == "NOT_OWNER", "Cleanup refuses new agent work for closing tabs");
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  require(engine.close_count() == 0 && final.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout, "Tabs close only after accepted finite input drains");
  engine.complete("cleanup-active");
  require(active.value("ok", false) && active["dispatchStatus"] == "dispatched", "The accepted gesture keeps its factual outcome");
  const auto request = engine.wait_close();
  require(request["tabIds"].size() == 2 && !request.contains("force"), "One native closure covers every tab in the workspace");
  for (const auto& id : {a.tab["tabId"].get<std::string>(), human_tab}) require(std::find(request["tabIds"].begin(), request["tabIds"].end(), id) != request["tabIds"].end(), "Cleanup lists the workspace's agent and human tabs");
  require(call(broker, a.connection, "control.status", a.base())["result"]["ownerSessionId"] == "human", "A fully closed control group is claimed for the human first");
  require(call(broker, keep.connection, "control.status", keep.base())["result"]["ownerSessionId"] == keep.session, "Another workspace keeps its agent owner");
  engine.complete_close(success({{"closed", 2}}));
  require(await_result(final)["result"]["closed"] == 2, "Cleanup reports the engine's closure result");
  require(!workspace_row(broker, a.workspace).is_null() && broker.state()["clients"].size() == 1, "Cleanup keeps the workspace and its client pairing");
  require(call(broker, a.connection, "workspaces.list")["result"]["workspaces"].size() == 2, "Cleanup keeps workspace grants");
  // Closing part of a popup group keeps the opener's owner; only the closing
  // member refuses new work.
  engine.event("tab.created", {{"tabId", "cleanup-popup"}, {"workspaceId", keep.workspace}, {"openerTabId", keep.tab["tabId"]}});
  auto popup = keep; popup.tab = {{"tabId", "cleanup-popup"}};
  auto popup_params = action_params(broker, popup, "cleanup-popup-click");
  Json partial; broker.close_tabs({"cleanup-popup"}, [&](Json value) { partial = std::move(value); });
  require(code(call(broker, keep.connection, "page.click", popup_params)) == "TAB_CLOSING", "A closing popup refuses new agent work");
  require(engine.wait_close()["tabIds"] == Json::array({"cleanup-popup"}), "Only the requested popup is closed");
  require(call(broker, keep.connection, "control.status", keep.base())["result"]["ownerSessionId"] == keep.session, "Closing part of a group keeps the opener's owner");
  engine.complete_close(success({{"closed", 1}})); require(partial.value("ok", false), "Partial close completes");
  Json none; broker.close_tabs({"not-a-tab"}, [&](Json value) { none = std::move(value); });
  require(none["result"]["closed"] == 0 && engine.close_count() == 0, "Unknown tabs never reach the engine");
}
void tab_workspace_move(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine, directory); pair(broker, "move", "Mover");
  Json value; broker.open_initial_human_workspace("about:blank", [&](Json result) { value = std::move(result); });
  const std::string personal_tab = value["result"]["tabId"];
  auto a = worker(broker, "move", "move-agent");
  require(broker.tab_move_blocker(a.tab["tabId"], "native-default") == "AGENT_CONNECTED", "An agent-owned tab cannot change workspace");
  const auto creates = engine.command_count("tabs.create");
  broker.move_tab_to_workspace(a.tab["tabId"], "native-default", "https://example.test/", [&](Json result) { value = std::move(result); });
  require(code(value) == "AGENT_CONNECTED" && engine.command_count("tabs.create") == creates, "A refused move opens nothing");
  require(broker.tab_move_blocker(personal_tab, "native-default") == "SAME_WORKSPACE", "Moving within a workspace is not a workspace move");
  require(broker.tab_move_blocker(personal_tab, "missing") == "WORKSPACE_UNAVAILABLE", "Unknown targets are refused");
  broker.open_human_workspace("about:blank", [&](Json result) { value = std::move(result); }, true);
  const std::string private_workspace = value["result"]["workspaceId"], private_tab = value["result"]["tabId"];
  require(broker.tab_move_blocker(personal_tab, private_workspace) == "PRIVATE_WORKSPACE" && broker.tab_move_blocker(private_tab, "native-default") == "PRIVATE_WORKSPACE", "Private workspace tabs never cross workspaces");
  engine.event("auth.protected", {{"tabId", personal_tab}, {"protected", true}});
  require(broker.tab_move_blocker(personal_tab, a.workspace) == "PROTECTED_AUTH", "Protected sign-in tabs stay put");
  engine.event("auth.protected", {{"tabId", personal_tab}, {"protected", false}});
  require(broker.tab_move_blocker(personal_tab, a.workspace).empty(), "A human-owned tab may move to an available workspace");
  broker.move_tab_to_workspace(personal_tab, a.workspace, "javascript:alert(1)", [&](Json result) { value = std::move(result); });
  require(code(value) == "URL_DENIED", "Only ordinary web addresses are reopened");
  broker.move_tab_to_workspace(personal_tab, a.workspace, "https://example.test/moved", [&](Json result) { value = std::move(result); });
  require(value.value("ok", false) && value["result"]["originalClosed"] == true && value["result"]["workspaceId"] == a.workspace, "The page reopens in the target and the original closes");
  const auto close = engine.wait_close();
  require(close["tabIds"] == Json::array({personal_tab}) && close["force"] == false, "The original closes normally so the page can warn about unsaved work");
  engine.complete_close(success({{"closed", 1}}));
  // An agent that disconnects leaves its tab ownerless, which is movable.
  broker.disconnect(a.connection);
  require(broker.tab_move_blocker(a.tab["tabId"], "native-default").empty(), "A tab with no agent owner may move");
  broker.human_acquire(a.tab["tabId"]);
  require(broker.tab_move_blocker(a.tab["tabId"], "native-default").empty(), "Taking ownership makes an agent tab movable");
}
void workspace_removal_pending_creates(const std::filesystem::path& directory) {
  for(const auto& method:{std::string("workspace.ensure"),std::string("tabs.create")}) {
    FakeEngine engine;Broker broker(engine,directory/method);pair(broker,"create","Pending creation");
    auto existing=create_only(broker,"create");const std::string workspace=existing["result"]["workspaceId"],session=existing["result"]["agentSessionId"];
    engine.delay_create=method;Json created;
    const auto api=method=="workspace.ensure"?"workers.create":"tabs.create";
    Json args{{"workspaceId",workspace},{"agentSessionId",session},{"name","Pending"}};
    broker.dispatch("create",{{"method",api},{"params",args}},[&](Json value){created=std::move(value);});
    require(created.is_null(),"Fixture creation callback is pending");
    auto result=std::make_shared<std::promise<Json>>();auto completed=result->get_future();broker.remove_workspace(workspace,[result](Json value){result->set_value(std::move(value));});
    require(completed.wait_for(std::chrono::milliseconds(20))==std::future_status::timeout && engine.removal_count()==0,"Removal waits for pending context/tab creation");
    engine.complete_create();require(!created.value("ok",false),"Late creation cannot return a usable removed workspace or tab");
    engine.wait_removal();engine.complete_removal(workspace);require(await_result(completed).value("ok",false),"Pending creation drains before closure");
    require(broker.state()["tabs"].empty() && broker.state()["workers"].empty(),"Late create does not resurrect tab or worker metadata");
  }
  FakeEngine engine;Broker broker(engine,directory/"native");engine.delay_create="workspace.ensure";Json opened;
  broker.open_human_workspace("about:blank",[&](Json value){opened=std::move(value);},true);
  const auto workspace=broker.state()["workspaces"][0]["workspaceId"].get<std::string>();
  auto removed=std::make_shared<std::promise<Json>>();auto final=removed->get_future();broker.remove_workspace(workspace,[removed](Json value){removed->set_value(std::move(value));});
  engine.complete_create();require(code(opened)=="WORKSPACE_REMOVED" && engine.command_count("tabs.create")==0,"Late native context initialization never starts a removed tab");
  engine.wait_removal();engine.complete_removal(workspace,success({{"profileCleanup","memory_only"},{"filePermissionsCleanupPending",true}}));
  const auto private_result=await_result(final);require(private_result.value("ok",false),"Private workspace removal is supported");
  require(private_result["result"]["profileCleanup"]=="memory_only" && private_result["result"]["filePermissionsCleanupPending"].get<bool>(),"Removal preserves native cleanup metadata without claiming disk deletion");
}
void workspace_removal_reads_and_human_input(const std::filesystem::path& directory) {
  FakeEngine engine;Broker broker(engine,directory);pair(broker,"read","Read owner");auto a=worker(broker,"read","Reader");
  engine.delay_observe=true;Json read;broker.dispatch(a.connection,{{"method","page.observe"},{"params",a.base()}},[&](Json value){read=std::move(value);});
  engine.event("human.input",{{"tabId",a.tab["tabId"]}});
  auto removed=std::make_shared<std::promise<Json>>();auto final=removed->get_future();broker.remove_workspace(a.workspace,[removed](Json value){removed->set_value(std::move(value));});
  require(final.wait_for(std::chrono::milliseconds(20))==std::future_status::timeout && engine.removal_count()==0,"Physical held input blocks closure");
  engine.event("human.idle",{{"tabId",a.tab["tabId"]}});engine.wait_removal();
  require(read.is_null(),"Slow read need not complete before closing a workspace");
  engine.complete_removal(a.workspace);require(await_result(final).value("ok",false),"Human idle releases the removal barrier");
  engine.complete_observation();require(code(read)=="ACCESS_REVOKED","Read completion after removal never discloses stale content");
  require(broker.state()["workers"].empty(),"Late read releases retired callback bookkeeping");
}
void workspace_removal_engine_queue(const std::filesystem::path& directory) {
  FakeEngine engine;Broker broker(engine,directory);pair(broker,"guard","Guard owner");auto a=worker(broker,"guard","Queued");
  auto params=action_params(broker,a,"remove-before-dispatch");engine.delay_guard=true;Json result,queued;
  broker.dispatch(a.connection,{{"method","page.click"},{"params",params}},[&](Json value){result=std::move(value);});engine.wait_guard("remove-before-dispatch");
  auto next=params;next["operationId"]="remove-broker-queue";broker.dispatch(a.connection,{{"method","page.click"},{"params",next}},[&](Json value){queued=std::move(value);});
  auto removed=std::make_shared<std::promise<Json>>();auto final=removed->get_future();broker.remove_workspace(a.workspace,[removed](Json value){removed->set_value(std::move(value));});
  require(code(queued)=="SESSION_RETIRED" && queued["dispatchStatus"]=="not_dispatched","Removal cancels broker-queued mutations before engine entry");
  engine.dispatch_guard("remove-before-dispatch");require(code(result)=="DISPATCH_CANCELLED" && result["dispatchStatus"]=="not_dispatched","Removed workspace cannot pass a queued engine permit");
  engine.wait_removal();engine.complete_removal(a.workspace);require(await_result(final).value("ok",false),"Cancelled pre-dispatch reservation drains correctly");
  require(engine.command_count("page.click")==0,"No page mutation is injected after removal authorization");
}
void uncertain_outcomes(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine, directory); pair(broker, "uncertain", "Outcome client"); auto source = worker(broker, "uncertain", "source");
  for (const std::string error : {"OUTCOME_UNKNOWN", "input_uncertain", "input_interrupted", "stale_element"}) {
    const auto id = "outcome_" + error; auto params = action_params(broker, source, id); Json result;
    broker.dispatch("uncertain", {{"method", "page.click"}, {"params", params}}, [&](Json value) { result = std::move(value); });
    engine.wait_pending(1); engine.complete(id, failure(error, "Synthetic engine result"));
    auto operation = call(broker, "uncertain", "operations.get", {{"operationId", id}})["result"];
    require(operation["state"] == (error == "stale_element" ? "failed" : "outcome_unknown"), "Only explicitly uncertain dispatched errors map to outcome_unknown");
    require(code(result) == error && result["dispatchStatus"] == "dispatched", "Uncertain outcomes preserve the engine error and factual dispatch status");
  }
}
void version_two_upgrade(const std::filesystem::path& directory) {
  std::filesystem::create_directories(directory);
  const auto path=directory/"broker-state.json";
  const auto token=local_security::random_hex(32);
  const Json policy{{"interaction",true},{"savedAccounts",true},{"maxWorkers",2},{"automaticWorkspaces",false}};
  const Json access{{"interaction",false},{"savedAccounts",true},{"uploads",true}};
  const Json client{{"id","fixture"},{"tokenHash",local_security::sha256(token)},{"policy",policy}};
  const Json workspace{{"id","retained"},{"displayName","Saved workspace"},{"clients",Json::array({"fixture"})},
                       {"access",{{"fixture",access}}},{"agentsCanCloseTabs",false}};
  const Json grant{{"clientId","fixture"},{"workspaceId","retained"},{"accountId","synthetic"},{"origin","https://example.test"}};
  const Json operation{{"clientId","fixture"},{"operationId","in-flight"},{"state","pending_dispatch"},{"workspaceId","retained"}};
  const Json saved{{"version",2},{"clients",Json::array({client})},{"workspaces",Json::array({workspace})},
                   {"accountGrants",Json::array({grant})},{"operations",Json::array({operation})}};
  {std::ofstream file(path);file<<saved.dump();}
  for(int start=0;start<2;++start){
    FakeEngine engine;
    Broker broker(engine,directory);
    require(call(broker,"upgrade","hello",{{"clientId","fixture"},{"token",token}}).value("ok",false),"Version 2 pairing survives upgrade and restart");
    const auto rows=call(broker,"upgrade","workspaces.list")["result"]["workspaces"];
    require(rows.size()==1&&rows[0]["workspaceId"]=="retained"&&rows[0]["displayName"]=="Saved workspace"&&
            rows[0]["agentsCanCloseTabs"]==false,"Upgrade retains workspace identity and close policy");
    require(rows[0]["effectivePermissions"]==Capabilities{false,false,false,true}.json(),"Upgrade respects both levels of permissions");
    const auto state=broker.state();
    require(state["accountGrants"]==saved["accountGrants"]&&state["clients"][0]["policy"]["maxWorkers"]==2,"Exact account scope and worker limit survive");
    require(code(create_only(broker,"upgrade"))=="WORKSPACE_CREATION_DENIED","No implicit legacy creation grant");
    require(call(broker,"upgrade","operations.get",{{"operationId","in-flight"}})["result"]["state"]=="outcome_unknown"&&
            engine.call_count()==0,"Uncertain version 2 operation is never replayed");
    Json updated;
    std::ifstream(path)>>updated;
    require(updated["version"]==3&&!updated.contains("operations"),"Upgrade durably moves operations out of the grants file");
  }
}

void setup_and_journal(const std::filesystem::path& directory) {
  const auto path = directory / "broker-state.json";
  const auto database = directory / "broker-operations.sqlite3";
  std::filesystem::create_directories(directory);
  const std::string token(64,'a');
  Json saved{{"version",1},{"clients",Json::array({{{"id","fixture"},{"tokenHash",local_security::sha256(token)}}})},
             {"workspaces",Json::array()},{"operations",Json::array()}};
  for(size_t i=0;i<journal::capacity;++i) saved["operations"].push_back(
    {{"clientId","fixture"},{"operationId","legacy-"+std::to_string(i)},{"state",i==1?"pending_dispatch":"completed"},
     {"target","never-store-this-argument"}});
  {std::ofstream file(path);file<<saved.dump();}
  const Json creds{{"clientId","fixture"},{"token",token}};
  {
    FakeEngine engine; Broker broker(engine,directory);
    require(call(broker,"old","hello",creds).value("ok",false),"Legacy client can reconnect");
    require(call(broker,"old","operations.get",{{"operationId","legacy-1"}})["result"]["state"]=="outcome_unknown","Legacy pending remains uncertain");
    auto a=worker(broker,"old","Migrated worker");
    for(int i=0;i<22;++i){
      const auto id="fixture-quoted-\"-"+std::to_string(i);
      auto p=action_params(broker,a,id);
      p["text"]="never-store-this-argument";
      broker.dispatch("old",{{"method","page.click"},{"params",p}},[](Json){});
      engine.wait_pending(1);
      if(!i){
        Json state;std::ifstream(path)>>state;
        require(state["version"]==3&&!state.contains("operations"),"Migration switched grants after importing operations");
        journal::Store reader;reader.open(directory,false);
        const auto entries=reader.read(state["journalId"]);
        require(entries.size()==journal::capacity&&entries.front()["operationId"]=="legacy-1","Oldest terminal evicted first");
        require(entries.back()["operationId"]==id&&entries.back()["state"]=="pending_dispatch","Intent is durable before effect");
        require(entries.dump().find("never-store-this-argument")==std::string::npos,"Recovery allowlist discards arguments on migration and dispatch");
      }
      engine.complete(id,success({{"body","never-store-this-result"}}));
    }
    auto activity=broker.recent_activity();
    require(activity.size()==20&&activity[0]["sequence"]=="22"&&activity[0]["method"]=="page.click","Activity is bounded and newest first");
    require(activity.dump().find("never-store")==std::string::npos&&activity.dump().find("fixture-quoted")==std::string::npos,"Activity omits typed values, operation IDs and results");
    sqlite3* writer{};
    const auto filename=database.u8string();
    require(sqlite3_open_v2(reinterpret_cast<const char*>(filename.c_str()),&writer,SQLITE_OPEN_READWRITE,nullptr)==SQLITE_OK,"Open independent test writer");
    sqlite3_busy_timeout(writer,3000);
    require(sqlite3_exec(writer,"BEGIN IMMEDIATE",nullptr,nullptr,nullptr)==SQLITE_OK,"Hold SQLite write transaction");
    auto p=action_params(broker,a,"locked-journal");
    auto done=std::make_shared<std::promise<Json>>();auto future=done->get_future();
    broker.dispatch("old",{{"method","page.click"},{"params",p}},[done](Json r){done->set_value(std::move(r));});
    const auto result=await_result(future);
    sqlite3_exec(writer,"ROLLBACK",nullptr,nullptr,nullptr);sqlite3_close(writer);
    require(code(result)=="JOURNAL_UNAVAILABLE"&&result["dispatchStatus"]=="not_dispatched"&&!engine.pending_count(),"Failed commit cannot dispatch");
  }
  {
    FakeEngine engine;Broker broker(engine,directory);
    require(call(broker,"new","hello",creds).value("ok",false)&&broker.recent_activity().empty(),"Activity does not survive restart");
    require(call(broker,"new","operations.get",{{"operationId","fixture-quoted-\"-21"}})["result"]["state"]=="completed","Last completed action retained");
    require(engine.call_count()==0,"Migration and restart never replay input");
    for(bool interaction:{false,true}){
      const std::string connection=interaction?"typed":"reader",name="Xenon host "+connection;
      Json paired;
      broker.dispatch(connection,{{"method","pair.request"},{"params",{{"name",name}}}},[&](Json r){paired=std::move(r);});
      auto pending=broker.state()["pairings"];
      auto id=setup::pending_request(pending,name);
      require(!id.empty()&&broker.approve_setup(id,"somebody else",true).empty()&&paired.is_null(),"Wizard matches the displayed request only");
      const auto workspace=broker.approve_setup(id,name,interaction);
      require(!workspace.empty()&&paired.value("ok",false),"Explicit approval creates an isolated workspace");
      auto grants=call(broker,connection,"workspaces.list")["result"]["workspaces"];
      require(grants.size()==1&&grants[0]["workspaceId"]==workspace,"Wizard never shares an existing workspace");
      auto access=grants[0]["effectivePermissions"];
      require(access["interaction"]==interaction&&!access["uploads"].get<bool>()&&!access["downloads"].get<bool>()&&!access["savedAccounts"].get<bool>(),"Only selected interaction is granted");
      require(code(create_only(broker,connection))=="WORKSPACE_CREATION_DENIED","Automatic workspace creation stays disabled");
      Json opened;broker.open_human_tab(workspace,"about:blank",[&](Json r){opened=r;});
      auto reader=create_only(broker,connection,workspace);
      auto params=Json{{"workspaceId",workspace},{"agentSessionId",reader["result"]["agentSessionId"]},{"tabId",opened["result"]["tabId"]}};
      require(call(broker,connection,"page.observe",params).value("ok",false),"Guided task observes a human tab");
      params.erase("tabId");params["url"]="https://example.test/";
      require(call(broker,connection,"tabs.create",params).value("ok",false)==interaction,"Only interactive preset creates tabs");
    }
  }
  { Json state;std::ifstream(path)>>state;state["journalId"]="wrong-journal";std::ofstream(path)<<state; }
  bool refused=false;try{FakeEngine engine;Broker broker(engine,directory);}catch(const std::runtime_error&){refused=true;}
  require(refused,"Never silently recreate an unrelated recovery journal");
}
void persistence_and_deny(const std::filesystem::path& directory) {
  Json credentials;
  { FakeEngine engine; Broker broker(engine, directory); credentials = pair(broker, "first", "Persistent host"); auto session = worker(broker, "first", "persistent worker");
    auto parameters = action_params(broker, session, "durable-completed"); Json reply;
    broker.dispatch("first", {{"method", "page.click"}, {"params", parameters}}, [&](Json value) { reply = std::move(value); });
    engine.wait_pending(1); engine.complete("durable-completed"); require(reply.value("ok", false), "Completed fixture reports success");
    parameters = action_params(broker, session, "durable-unresolved");
    broker.dispatch("first", {{"method", "page.click"}, {"params", parameters}}, [](Json) {});
    engine.wait_pending(1);
    // Engine is intentionally destroyed without a result, modelling a process
    // ending after dispatch. Only metadata survives; there is never a replay.
  }
  { FakeEngine engine; Broker broker(engine, directory); require(call(broker, "next", "hello", credentials).value("ok", false), "Pairing survives browser restart");
    auto list = call(broker, "next", "workspaces.list"); require(!list["result"]["workspaces"].empty(), "Workspace grants survive restart");
    Json denied; broker.dispatch("denied", {{"method", "pair.request"}, {"params", {{"name", "Declined host"}}}}, [&](Json result) { denied = std::move(result); });
    broker.deny_pairing(broker.state()["pairings"][0]["requestId"]); require(code(denied) == "PAIRING_DENIED", "Native denial completes pending request");
    auto wrong = credentials; wrong["token"] = std::string(64, '0'); require(code(call(broker, "forged", "hello", wrong)) == "UNAUTHORIZED", "Wrong token cannot authenticate");
    auto completed = call(broker, "next", "operations.get", {{"operationId", "durable-completed"}});
    require(completed["result"]["state"] == "completed" && code(completed["result"]["response"]) == "RESULT_NOT_RETAINED", "Completed recovery keeps status without page content");
    auto unresolved = call(broker, "next", "operations.get", {{"operationId", "durable-unresolved"}});
    require(unresolved["result"]["state"] == "outcome_unknown" && code(unresolved["result"]["response"]) == "OUTCOME_UNKNOWN", "Unresolved recovery does not pretend an action was cancelled");
    require(engine.call_count() == 0, "Recovering operation metadata never replays browser actions");
    require(broker.revoke_client(credentials["clientId"]) == Broker::RevocationStatus::durable, "Native client revocation succeeds");
    require(code(call(broker, "next", "workspaces.list")) == "UNAUTHORIZED", "Revocation disconnects live principal");
  }
}
#ifdef _WIN32
void workspace_removal_persistence(const std::filesystem::path& directory) {
  Json principal;std::string workspace;
  {
    FakeEngine engine;Broker broker(engine,directory);principal=pair(broker,"persist-remove","Persistent owner");auto a=worker(broker,"persist-remove","Remove later");workspace=a.workspace;
    require(broker.grant_account(principal["clientId"],workspace,"account","https://example.test"),"Removal fixture has a saved account grant");
    const auto before=engine.call_count();Json rejected;
    {
      struct LockedState { HANDLE handle;~LockedState(){if(handle!=INVALID_HANDLE_VALUE)CloseHandle(handle);} } locked{
        CreateFileW((directory/"broker-state.json").c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr)};
      require(locked.handle!=INVALID_HANDLE_VALUE,"Recovery record is locked against replacement");
      broker.remove_workspace(workspace,[&](Json value){rejected=std::move(value);});
      require(code(rejected)=="PERSISTENCE_FAILED","Undurable deletion is refused");
      require(broker.removed_workspaces().empty() && !workspace_row(broker,workspace)["removing"].get<bool>(),"Failed marker save leaves live workspace intact");
      require(broker.state()["accountGrants"].size()==1 && worker_row(broker,a.session)["connected"].get<bool>(),"Failed marker save does not revoke credentials or retire workers");
      require(engine.call_count()==before && engine.removal_count()==0,"Failed marker save causes zero engine operations");
    }
    engine.event("human.input",{{"tabId",a.tab["tabId"]}});
    broker.remove_workspace(workspace,[&](Json value){rejected=std::move(value);});
    require(broker.removed_workspaces()==std::vector<std::string>{workspace},"Retry records durable deletion intent");
    // Exit while the human gesture still holds the barrier. Startup must
    // recover deletion without re-granting or recreating this workspace.
    broker.stop_all();require(code(rejected)=="REMOVAL_PENDING_RESTART","Interrupted removal reports saved cleanup for next start");
  }
  {
    FakeEngine engine;Broker broker(engine,directory);require(call(broker,"restart","hello",principal).value("ok",false),"Unrelated paired identity survives removal");
    require(broker.removed_workspaces()==std::vector<std::string>{workspace},"Deletion tombstone survives interrupted restart");
    require(broker.state()["workspaces"].empty() && broker.state()["accountGrants"].empty(),"Restart never recreates removed workspace grants");
    require(code(create_only(broker,"restart",workspace))=="WORKSPACE_DENIED" && !share_fixture(broker,workspace,principal["clientId"]),"Saved removed ID cannot be reopened or granted");
    require(engine.call_count()==0,"Loading a deletion marker does not recreate any browser state");
  }
}
void revocation_persistence_failure(const std::filesystem::path& directory) {
  Json principal;
  {
    FakeEngine engine; Broker broker(engine, directory);
    principal = pair(broker, "revocation", "Retryable revocation client");
    auto source = worker(broker, "revocation", "revocation worker");
    require(broker.grant_account(principal["clientId"], source.workspace, "allowed-account", "https://example.test"), "Revocation failure fixture has a credential grant");
    auto params = action_params(broker, source, "revoke-ui-queued");
    engine.delay_guard = true; Json scheduled, queued;
    broker.dispatch("revocation", {{"method", "page.click"}, {"params", params}}, [&](Json value) { scheduled = std::move(value); });
    engine.wait_guard("revoke-ui-queued");
    params["operationId"] = "revoke-broker-queued";
    broker.dispatch("revocation", {{"method", "page.click"}, {"params", params}}, [&](Json value) { queued = std::move(value); });
    {
      // Deny atomic replacement of the real saved file while leaving reads
      // possible. This exercises Windows persistence failure without a hook.
      struct LockedState {
        HANDLE handle;
        ~LockedState() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
      } locked{CreateFileW((directory / "broker-state.json").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
      require(locked.handle != INVALID_HANDLE_VALUE, "Saved grants can be locked against replacement");
      require(broker.revoke_client(principal["clientId"]) == Broker::RevocationStatus::pending, "Failed persistence must never report durable revocation");
      require(code(call(broker, "revocation", "workers.list")) == "UNAUTHORIZED", "Unsaved revocation immediately disconnects the principal");
      require(code(call(broker, "new-revocation-connection", "hello", principal)) == "UNAUTHORIZED", "Unsaved revocation denies fresh authentication in the running process");
      require(code(queued) == "CLIENT_DISCONNECTED" && queued["dispatchStatus"] == "not_dispatched", "Unsaved revocation still cancels broker-queued input");
      engine.dispatch_guard("revoke-ui-queued");
      require(code(scheduled) == "DISPATCH_CANCELLED" && scheduled["dispatchStatus"] == "not_dispatched", "Unsaved revocation denies queued engine dispatch");
      const auto state = broker.state();
      require(state["clients"].empty() && state["accountGrants"].empty(), "Failed save does not restore live client or credential grants");
      require(state["pendingRevocations"].size() == 1 && state["pendingRevocations"][0]["clientId"] == principal["clientId"], "Native state retains the unsaved revocation for retry");
      Json saved; std::ifstream(directory / "broker-state.json") >> saved;
      require(saved["clients"].size() == 1, "Regression genuinely leaves the former durable authorization intact");
      require(broker.revoke_client(principal["clientId"]) == Broker::RevocationStatus::pending, "Retry remains honestly pending while storage is unavailable");
    }
    require(broker.revoke_client(principal["clientId"]) == Broker::RevocationStatus::durable, "Retry durably saves denial after file replacement becomes available");
    require(broker.state()["pendingRevocations"].empty(), "Successful retry clears the pending native entry");
    require(broker.revoke_client(principal["clientId"]) == Broker::RevocationStatus::missing, "Already durably revoked principal is distinguished from an unsaved revocation");
  }
  {
    FakeEngine engine; Broker restarted(engine, directory);
    require(code(call(restarted, "after-retry", "hello", principal)) == "UNAUTHORIZED", "Successful revocation retry remains denied across broker restart");
    require(restarted.state()["accountGrants"].empty(), "Credential grants remain removed after revocation retry and restart");
  }
}
class PipeClient {
 public:
  explicit PipeClient(const std::wstring& name) {
    for (unsigned attempt = 0; attempt < 500; ++attempt) {
      pipe_ = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
      if (pipe_ != INVALID_HANDLE_VALUE) return;
      if (GetLastError() != ERROR_PIPE_BUSY && GetLastError() != ERROR_FILE_NOT_FOUND) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    throw std::runtime_error("Cannot connect pipe test client");
  }
  ~PipeClient() { if (pipe_ != INVALID_HANDLE_VALUE) { CancelIoEx(pipe_, nullptr); CloseHandle(pipe_); } }
  void send(const std::string& payload) {
    size_t offset{};
    while (offset < payload.size()) { DWORD count{}; require(io(true, const_cast<char*>(payload.data()) + offset, static_cast<DWORD>(payload.size() - offset), count) && count, "Pipe write must succeed"); offset += count; }
  }
  Json receive() {
    while (buffer_.find('\n') == std::string::npos) { char bytes[8192]; DWORD count{}; require(io(false, bytes, sizeof(bytes), count) && count, "Pipe response must arrive within timeout"); buffer_.append(bytes, count); }
    auto end = buffer_.find('\n'); auto line = buffer_.substr(0, end); buffer_.erase(0, end + 1); return Json::parse(line);
  }
  Json request(int id, const std::string& method, Json params = Json::object()) { send(Json{{"id", id}, {"method", method}, {"params", params}}.dump() + "\n"); return receive(); }
 private:
  HANDLE pipe_{INVALID_HANDLE_VALUE}; std::string buffer_;
  bool io(bool write, char* buffer, DWORD length, DWORD& count) {
    HANDLE signal = CreateEventW(nullptr, TRUE, FALSE, nullptr); OVERLAPPED overlap{}; overlap.hEvent = signal;
    bool success = (write ? WriteFile(pipe_, buffer, length, &count, &overlap) : ReadFile(pipe_, buffer, length, &count, &overlap)) != FALSE;
    if (!success && GetLastError() == ERROR_IO_PENDING) {
      if (WaitForSingleObject(signal, 5000) == WAIT_OBJECT_0) success = GetOverlappedResult(pipe_, &overlap, &count, FALSE) != FALSE;
      else { CancelIoEx(pipe_, &overlap); GetOverlappedResult(pipe_, &overlap, &count, TRUE); }
    }
    CloseHandle(signal); return success;
  }
};
void pipe_transport(const std::filesystem::path& directory) {
  FakeEngine engine; Broker broker(engine, directory);
  auto suffix = local_security::random_hex(8); auto name = L"xenon-test-" + std::wstring(suffix.begin(), suffix.end());
  PipeServer server(broker, name); server.start();
  require(server.listening(), "Started server reports an available listener");
  bool duplicate_rejected{};
  try { PipeServer duplicate(broker, name); duplicate.start(); } catch (const std::exception&) { duplicate_rejected = true; }
  require(duplicate_rejected, "Another server cannot silently bind the existing pipe name");
  PipeClient client(server.name());
  auto denied = client.request(1, "workers.list"); require(denied["id"] == 1 && code(denied) == "UNAUTHORIZED", "Pipe preserves correlation and requires authentication");
  client.send("{not-json}\n"); auto malformed = client.receive(); require(malformed["id"].is_null() && code(malformed) == "INVALID_REQUEST", "Malformed frames fail without disconnecting other clients");
  client.send(Json{{"id", 2}, {"method", "pair.request"}, {"params", {{"name", "Pipe test host"}}}}.dump() + "\n");
  for (unsigned i = 0; i < 500 && broker.state()["pairings"].empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  auto state = broker.state(); require(state["pairings"].size() == 1, "Pipe pairing is pending in native UI");
  require(broker.approve_pairing(state["pairings"][0]["requestId"]), "Native UI approves pipe client");
  auto paired = client.receive(); require(paired["id"] == 2 && paired.value("ok", false), "Pair response returns asynchronously with original request id");
  require(broker.configure_client(paired["result"]["clientId"],ClientPolicy::legacy(256)),"Pipe fixture enables automatic workspace creation natively");
  auto created = client.request(3, "workers.create", {{"name", "Pipe worker"}}); require(created.value("ok", false), "Authenticated pipe request reaches broker");
  PipeClient other(server.name());
  require(code(other.request(4, "workers.list")) == "UNAUTHORIZED", "Authentication does not leak between pipe instances");
  std::vector<std::unique_ptr<PipeClient>> busy;
  for (int i = 0; i < 30; ++i) { auto item = std::make_unique<PipeClient>(server.name()); require(code(item->request(10 + i, "workers.list")) == "UNAUTHORIZED", "Every full-capacity connection remains isolated"); busy.push_back(std::move(item)); }
  busy.pop_back();
  PipeClient after_capacity(server.name());
  require(code(after_capacity.request(50, "workers.list")) == "UNAUTHORIZED", "Listener recovers after the connection budget is exhausted and a slot is freed");
  busy.clear();
  // Clients that close before ConnectNamedPipe (ERROR_NO_DATA) or while it is
  // pending invalidate only that instance; the acceptor must keep listening.
  unsigned opened{};
  for (auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10); opened < 500 && std::chrono::steady_clock::now() < deadline;) {
    HANDLE raw = CreateFileW(server.name().c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (raw != INVALID_HANDLE_VALUE) { CloseHandle(raw); ++opened; }
  }
  require(opened == 500, "Listener keeps accepting while clients open and immediately close the pipe");
  PipeClient after_churn(server.name());
  require(code(after_churn.request(60, "workers.list")) == "UNAUTHORIZED", "Listener survives clients that abandon a pipe instance before it is accepted");
  require(server.listening(), "Abandoned instances do not report the listener unavailable");
  auto started = std::chrono::steady_clock::now(); server.stop();
  require(std::chrono::steady_clock::now() - started < std::chrono::seconds(3), "Server stops idle blocked reads without deadlocking");
  require(!server.listening(), "Stopped server reports no listener");
}
#endif
}
void developer_mode(const std::filesystem::path& directory) {
  FakeEngine engine;Broker broker(engine,directory);
  require(!broker.developer_trace().value("enabled",true),"Developer capture is off by default");
  broker.set_developer_mode(true);
  require(code(call(broker,"developer","workers.list"))=="UNAUTHORIZED","Developer mode preserves authorization");
  require(broker.developer_trace()["entries"][0]["status"]=="error","Denied commands show the actual reply");
  broker.clear_developer_trace();
  const auto credentials=pair(broker,"developer","Synthetic developer host");
  require(broker.developer_trace()["entries"][0]["status"]=="completed","Delayed native pairing approval completes the trace");
  require(call(broker,"developer","hello",credentials).value("ok",false),"Trace redaction does not modify real credentials");
  require(broker.developer_trace().dump().find(credentials["token"].get<std::string>())==std::string::npos,"Neither pairing responses nor hello requests retain pairing tokens");
  require(!broker.state().contains("developerTrace"),"Diagnostics stay out of broker state");
  broker.set_developer_mode(false);
  require(broker.developer_trace()["entries"].empty(),"Disabling erases captured traffic");
  require(call(broker,"developer","workers.list").value("ok",false),"Disabling diagnostics preserves the connection");
  require(broker.developer_trace()["entries"].empty(),"Disabled mode collects no new commands");
}
int main() {
  try {
    human_dialog_notices();
    attention_notices();
    const auto root = std::filesystem::absolute(std::filesystem::path("build") / "broker-test-data" / local_security::random_hex(8));
    developer_mode(root / "developer-mode");
    batch_operations(root / "batch-operations");
    scoped_diagnostics_and_inspection(root / "scope-inspection");
    batch_boundaries(root / "batch-boundaries");
    batch_recovery(root / "batch-recovery");
    worker_capacity_and_churn(root / "worker-churn");
    client_policy_boundaries(root / "client-policy");
    default_account_group(root / "default-account-group");
    legacy_policy_migration(root / "policy-migration");
    worker_retirement_boundaries(root / "worker-retirement");
    worker_late_callbacks(root / "worker-callbacks");
    security_and_handoff(root / "handoff");
    attention_requests(root / "attention");
    persistent_attention(root / "persistent-attention");
    agent_tab_close_setting(root / "agent-tab-close");
    concurrent_workers_and_disconnect(root / "concurrency");
    version_two_upgrade(root / "version-two-upgrade");
    setup_and_journal(root / "setup-journal");
    persistence_and_deny(root / "persistence");
    observation_races(root / "observation-races");
    revoked_metadata(root / "revoked-metadata");
    popup_group_and_dialog(root / "popup-group");
    queued_engine_guard(root / "engine-guard");
    human_activity_pause(root / "human-activity");
    continuation_engine_guard(root / "continuation-guard");
    human_workspace_persistence(root / "human-workspaces");
    workspace_removal_boundary(root / "workspace-remove-boundary");
    workspace_removal_pending_creates(root / "workspace-remove-creates");
    workspace_removal_reads_and_human_input(root / "workspace-remove-reads");
    workspace_removal_engine_queue(root / "workspace-remove-queue");
    workspace_tab_cleanup(root / "workspace-tab-cleanup");
    tab_workspace_move(root / "tab-workspace-move");
    uncertain_outcomes(root / "uncertain-outcomes");
#ifdef _WIN32
    workspace_removal_persistence(root / "workspace-remove-persistence");
    revocation_persistence_failure(root / "revocation-persistence-failure");
    pipe_transport(root / "pipe");
#endif
    // Only this run's generated fixture directory is removed.
    std::filesystem::remove_all(root);
    std::cout << "Broker tests passed: authorization, recovery journal, vault grants, 4x3 concurrency, handoff, deduplication, disconnect, protected observations, and Windows pipe transport\n";
    return 0;
  } catch (const std::exception& error) { std::cerr << "Broker test failure: " << error.what() << '\n'; return 1; }
}
