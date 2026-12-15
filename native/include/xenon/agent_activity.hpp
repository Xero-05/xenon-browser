#pragma once
#include "xenon/attention_queue.hpp"
#include "xenon/ui_language.hpp"

namespace xenon {

// A native-only snapshot. Keep the tab ID for navigation even if another
// request arrives or a tab disappears while the menu is open.
enum class AgentActivity { held, help, review, paused, transferring, unavailable, working, idle };
inline const wchar_t* activity_label(AgentActivity status){
  switch(status){
    case AgentActivity::held:return ui::tr(L"On hold");
    case AgentActivity::help:return ui::tr(L"Needs help");
    case AgentActivity::review:return ui::tr(L"Ready for review");
    case AgentActivity::paused:return ui::tr(L"Paused");
    case AgentActivity::transferring:return ui::tr(L"Changing owner");
    case AgentActivity::unavailable:return ui::tr(L"Agent unavailable");
    case AgentActivity::working:return ui::tr(L"Sending input");
    case AgentActivity::idle:return ui::tr(L"Idle");
  }
  return ui::tr(L"Agent unavailable");
}

struct AgentActivityRow {
  std::string tab_id, workspace_id;
  AgentActivity status;
};

inline std::vector<AgentActivityRow> agent_activity_rows(const std::map<std::string, Json>& tabs) {
  std::vector<AgentActivityRow> rows;
  for (const auto& [id, state] : tabs) {
    const auto owner = detail::attention_json_string(state, "ownerSessionId");
    const auto banner = tab_banner_mode(state);
    if (banner == BannerMode::none && (owner.empty() || owner == "human")) continue;
    AgentActivity status;
    if (banner == BannerMode::help_hold) status = AgentActivity::held;
    else if (banner == BannerMode::help_waiting) status = AgentActivity::help;
    else if (banner == BannerMode::review_ready) status = AgentActivity::review;
    else if (detail::attention_json_bool(state, "humanPaused")) status = AgentActivity::paused;
    else if (detail::attention_json_bool(state, "handoffPending")) status = AgentActivity::transferring;
    else if (!detail::attention_json_bool(state, "agentAvailable")) status = AgentActivity::unavailable;
    else if (detail::attention_json_bool(state, "inputBusy")) status = AgentActivity::working;
    else status = AgentActivity::idle;
    rows.push_back({id, detail::attention_json_string(state, "workspaceId"), status});
  }
  std::stable_sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
    if (a.status != b.status) return a.status < b.status;
    return a.workspace_id < b.workspace_id;
  });
  return rows;
}

}  // namespace xenon
