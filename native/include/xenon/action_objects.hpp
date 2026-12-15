#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <utility>

namespace xenon {
// DevTools object handles are scoped to a target session. An action can resolve
// multiple nodes in one session and revalidate them in later callbacks.
class ActionObjects {
 public:
  using Release = std::function<void(const std::string&, const std::string&)>;
  explicit ActionObjects(Release release) : release_(std::move(release)) {}
  ActionObjects(const ActionObjects&) = delete;
  ActionObjects& operator=(const ActionObjects&) = delete;

  const std::string& group(const std::string& session) {
    sessions_.insert(session);
    return group_;
  }
  ~ActionObjects() {
    for (const auto& session : sessions_) {
      try { release_(session, group_); } catch (...) { /* Best effort during shutdown. */ }
    }
  }

 private:
  inline static std::atomic<uint64_t> next_{0};
  const std::string group_ = "xenon-action-" + std::to_string(++next_);
  Release release_;
  std::set<std::string> sessions_;
};
}  // namespace xenon
