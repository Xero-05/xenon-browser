#pragma once
#include "xenon/contracts.hpp"
#include <cstdint>
#include <filesystem>
#include <map>

struct sqlite3;

namespace xenon::journal {
constexpr size_t capacity = 4096;

// Explicit allowlist. Neither the request nor the response is part of a record.
struct Record {
  std::string public_id, client, session, tab, workspace, state{"queued"};
  bool dispatched{};
  int64_t sequence{};
  Json metadata() const;
};
using Changes = std::map<int64_t, Record>;

// Opened before broker startup, then used only by its serial I/O worker.
class Store {
 public:
  Store() = default;
  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;
  ~Store();
  void open(const std::filesystem::path& root, bool create);
  Json read(const std::string& expected_id);
  void commit(const Changes& changes, int64_t oldest, const std::string& migration_id = {});
 private:
  sqlite3* db_{};
};
}  // namespace xenon::journal
