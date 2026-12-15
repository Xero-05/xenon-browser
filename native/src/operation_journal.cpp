#include "xenon/operation_journal.hpp"
#include "xenon/local_security.hpp"
#include <sqlite3.h>
#include <limits>
#include <stdexcept>

namespace xenon::journal {
namespace {
void check(int code) {
  if (code != SQLITE_OK) throw std::runtime_error("Recovery journal unavailable");
}
void exec(sqlite3* db, const char* sql) {
  check(sqlite3_exec(db, sql, nullptr, nullptr, nullptr));
}
struct Statement {
  sqlite3_stmt* stmt{};
  Statement(sqlite3* db, const char* sql) { check(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr)); }
  Statement(const Statement&) = delete;
  ~Statement() { sqlite3_finalize(stmt); }
  void text(int n, const std::string& s) {
    check(sqlite3_bind_text64(stmt, n, s.data(), s.size(), SQLITE_TRANSIENT, SQLITE_UTF8));
  }
  bool next() {
    const int code = sqlite3_step(stmt);
    if (code == SQLITE_ROW) return true;
    if (code != SQLITE_DONE) throw std::runtime_error("Recovery transaction failed");
    return false;
  }
  void run() {
    if (next()) throw std::runtime_error("Unexpected recovery result");
    check(sqlite3_reset(stmt));
  }
  std::string value(int n) const {
    const auto* p = sqlite3_column_text(stmt, n);
    if (!p) throw std::runtime_error("Invalid recovery row");
    return {reinterpret_cast<const char*>(p), static_cast<size_t>(sqlite3_column_bytes(stmt, n))};
  }
};
}
Json Record::metadata() const {
  Json row{{"operationId",public_id},{"clientId",client},{"tabId",tab},{"workspaceId",workspace},
           {"state",state},{"dispatched",dispatched}};
  if (!session.empty()) row["agentSessionId"] = session;
  return row;
}
Store::~Store() { if (db_) sqlite3_close_v2(db_); }
void Store::open(const std::filesystem::path& root, bool create) {
  const auto file = root / "broker-operations.sqlite3";
  const auto path = file.u8string();
  const int mode = SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW |
                   (create ? SQLITE_OPEN_CREATE : 0);
  check(sqlite3_open_v2(reinterpret_cast<const char*>(path.c_str()), &db_, mode, nullptr));
  local_security::restrict_path(file);
  check(sqlite3_busy_timeout(db_, 1500));
  exec(db_, "PRAGMA trusted_schema=OFF; PRAGMA temp_store=MEMORY; PRAGMA journal_mode=WAL;"
            "PRAGMA synchronous=FULL; PRAGMA secure_delete=ON; PRAGMA wal_autocheckpoint=256;");
}
Json Store::read(const std::string& expected_id) {
  Statement identity(db_, "SELECT id FROM identity");
  if (expected_id.empty() || !identity.next() || identity.value(0) != expected_id || identity.next())
    throw std::runtime_error("Recovery journal does not match this profile");
  Json rows = Json::array();
  Statement entries(db_, "SELECT seq, metadata FROM entries ORDER BY seq");
  while (entries.next()) {
    const auto seq = sqlite3_column_int64(entries.stmt, 0);
    if (seq <= 0 || seq == std::numeric_limits<int64_t>::max() || rows.size() >= capacity)
      throw std::runtime_error("Invalid recovery sequence");
    auto row = Json::parse(entries.value(1));
    row["sequence"] = seq;
    rows.push_back(std::move(row));
  }
  return rows;
}
void Store::commit(const Changes& changes, int64_t oldest, const std::string& migration_id) {
  exec(db_, "BEGIN IMMEDIATE");
  try {
    if (!migration_id.empty()) {
      // Until the JSON switch is durable, the old file remains authoritative.
      // An interrupted migration can always be repeated from that file.
      exec(db_, "CREATE TABLE IF NOT EXISTS identity(id TEXT NOT NULL);"
                "CREATE TABLE IF NOT EXISTS entries(seq INTEGER PRIMARY KEY, metadata TEXT NOT NULL);"
                "DELETE FROM identity; DELETE FROM entries;");
      Statement identity(db_, "INSERT INTO identity VALUES(?)");
      identity.text(1, migration_id);
      identity.run();
    }
    Statement prune(db_, "DELETE FROM entries WHERE seq < ?");
    check(sqlite3_bind_int64(prune.stmt, 1, oldest));
    prune.run();
    Statement replace(db_, "INSERT OR REPLACE INTO entries(seq,metadata) VALUES(?,?)");
    for (const auto& [seq, row] : changes) {
      check(sqlite3_bind_int64(replace.stmt, 1, seq));
      replace.text(2, row.metadata().dump());
      replace.run();
    }
    exec(db_, "COMMIT");
  } catch (...) {
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    throw;
  }
}
}  // namespace xenon::journal
