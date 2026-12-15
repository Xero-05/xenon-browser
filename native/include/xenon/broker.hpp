#pragma once

#include "xenon/contracts.hpp"
#include "xenon/permissions.hpp"
#include <filesystem>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace xenon {
// All authorization and control state is outside BrowserEngine. One broker is
// shared by all pipe connections; handles are names, not authentication tokens.
class Broker {
 public:
  enum class RevocationStatus { missing, pending, durable };
  struct Limits { size_t max_connected_workers{16}; };
  Broker(BrowserEngine& engine, std::filesystem::path data_root);
  Broker(BrowserEngine& engine, std::filesystem::path data_root, Limits limits);
  ~Broker();
  Broker(const Broker&) = delete;
  Broker& operator=(const Broker&) = delete;

  void dispatch(const std::string& connection_id, const Json& request, Reply reply);
  void disconnect(const std::string& connection_id);
  Json state() const;
  void set_developer_mode(bool enabled);
  bool developer_mode_enabled() const;
  void clear_developer_trace();
  Json developer_trace() const;
  bool approve_pairing(const std::string& request_id);
  // Native wizard only. Returns the ID of the new isolated workspace on success.
  std::string approve_setup(const std::string& request_id, const std::string& expected_name, bool interaction);
  Json recent_activity() const;
  bool deny_pairing(const std::string& request_id);
  bool share_workspace(const std::string& workspace_id, const std::string& client_id);
  bool configure_client(const std::string& client_id, const ClientPolicy& policy);
  bool configure_workspace_client(const std::string& workspace_id, const std::string& client_id,
                                  std::optional<WorkspaceAccess> access);
  bool rename_workspace(const std::string& workspace_id, const std::string& display_name);
  // Native human setting only. When off, the broker refuses agent tab closes
  // in this workspace; the person's own closes are unaffected.
  bool set_agents_close_tabs(const std::string& workspace_id, bool allowed);
  bool grant_client_account(const std::string& client_id, const std::string& account_id, const std::string& origin);
  bool revoke_account(const std::string& client_id, const std::string& workspace_id, const std::string& account_id);
  void resource_changed(const std::string& client_id);
  bool allow_download(const std::string& tab_id) const;
  // The human owns the tab and no handoff away from the human is pending.
  bool human_controls(const std::string& tab_id) const;
  // True when the exact owner session/generation currently owns the tab, is
  // connected, unfrozen, unpaused, and authorized in its workspace; sets
  // uploads_allowed from the live effective client/workspace capabilities.
  bool chooser_owner_status(const std::string& tab_id, const std::string& session_id,
                            uint64_t generation, bool& uploads_allowed) const;
  void set_ui_state_callback(std::function<void()> callback);
  bool grant_account(const std::string& client_id, const std::string& workspace_id,
                     const std::string& account_id, const std::string& origin);
  // Native vault metadata lookup used for Default-group grants. It is read on
  // every check, so reclassifying, removing or locking takes effect at once;
  // without it, or when it returns nothing, only individual grants apply. The
  // lookup must not call back into the broker.
  using AccountDirectory = std::function<std::optional<AccountMetadata>(const std::string& account_id)>;
  void set_account_directory(AccountDirectory directory);
  // Native UI only: paired clients that may currently use this account in the
  // workspace, through an individual or Default-group grant.
  std::vector<std::string> account_clients(const std::string& workspace_id, const std::string& account_id) const;
  RevocationStatus revoke_client(const std::string& client_id);
  // Native human action only. Saves a permanent tombstone before revoking
  // access, then closes the workspace after accepted finite input drains.
  void remove_workspace(const std::string& workspace_id, Reply reply);
  std::vector<std::string> removed_workspaces() const;
  void human_acquire(const std::string& tab_id);
  void human_release(const std::string& tab_id, const std::string& to_session);
  // Native human chrome only; never MCP methods. The person was present with
  // a tab whose agent asked for help in front of them, so it stops flashing;
  // or the person dismissed that request. Ownership and the page are untouched.
  void attention_seen(const std::string& tab_id);
  void dismiss_attention(const std::string& tab_id);
  // Native human handback controls: hold keeps the tab paused across the 2s
  // idle timer while the person works on a help request (e.g. OTP/CAPTCHA);
  // complete_human_help clears the help request and hold so the agent can
  // observe fresh evidence and resume without racing the cooldown.
  void set_human_help_hold(const std::string& tab_id, bool hold);
  void complete_human_help(const std::string& tab_id);
  // Transport-level push sink for authenticated connection-scoped control
  // activity updates. Always invoked outside the broker mutex.
  using ConnectionEventSink = std::function<void(const std::string& connection_id, Json event)>;
  void set_connection_event_sink(ConnectionEventSink sink);
  // Native human actions only; never MCP methods. Closing cancels each tab's
  // queued agent mutations and refuses new ones. A control group closed in
  // full is first claimed for the human. The engine closes only after
  // accepted finite input drains. Workspaces, profiles and grants remain.
  void close_tabs(const std::vector<std::string>& tab_ids, Reply reply);
  void close_workspace_tabs(const std::string& workspace_id, Reply reply);
  // Empty when a native human may move this tab to another workspace: no
  // agent owner, pending handoff or accepted input in its control group, not
  // protected, and both workspaces persistent and available. Otherwise a code.
  std::string tab_move_blocker(const std::string& tab_id, const std::string& workspace_id) const;
  // Profiles cannot share a live page: this opens url as a human tab in the
  // target workspace, then closes the original only if it is still movable.
  void move_tab_to_workspace(const std::string& tab_id, const std::string& workspace_id,
                             const std::string& url, Reply reply);
  void open_human_workspace(const std::string& url, Reply reply, bool private_mode = false, const std::string& name = {});
  void open_initial_human_workspace(const std::string& url, Reply reply);
  void open_human_tab(const std::string& workspace_id, const std::string& url, Reply reply);
  void stop_all();

 private:
  bool approve_impl(const std::string& request_id, const std::string& expected_name, bool interaction, std::string& workspace);
  void open_human_workspace_impl(const std::string& url, Reply reply, bool private_mode, bool initial, const std::string& name = {});
  struct Impl;
  std::shared_ptr<Impl> impl_;
};
}
