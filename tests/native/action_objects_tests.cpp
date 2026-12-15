#include "xenon/action_objects.hpp"
#include <cassert>
#include <memory>
#include <stdexcept>
#include <vector>

int main() {
  using namespace xenon;
  using Entry = std::pair<std::string, std::string>;
  std::vector<Entry> released;
  auto record = [&](const std::string& session, const std::string& group) {
    released.emplace_back(session, group);
    if (session.empty()) throw std::runtime_error("Root session detached");
  };
  auto click = std::make_shared<ActionObjects>(record);
  const auto group = click->group("");
  assert(click->group("") == group);
  assert(click->group("child") == group);
  auto pending = click;
  click.reset();
  assert(released.empty());
  auto next = std::make_unique<ActionObjects>(record);
  const auto other = next->group("child");
  assert(other != group);
  pending.reset();
  assert((released == std::vector<Entry>{{"", group}, {"child", group}}));
  next.reset();
  assert((released.back() == Entry{"child", other}));
  { ActionObjects no_nodes(record); }
  assert(released.size() == 3);
}
