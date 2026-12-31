#include "holonightd/EventStore.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <sqlite3.h>
#include <sstream>
#include <stdexcept>

namespace holonightd {

namespace {
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

class Transaction {
 public:
  explicit Transaction(sqlite3* database) : db_{database} {}
  Transaction(const Transaction&) = delete;
  Transaction& operator=(const Transaction&) = delete;
  Transaction(Transaction&&) = delete;
  Transaction& operator=(Transaction&&) = delete;
  ~Transaction() {
    if (active_) {
      sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    }
  }

  std::expected<void, std::string> begin() {
    if (sqlite3_exec(db_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK) {
      return std::unexpected(sqlite3_errmsg(db_));
    }
    active_ = true;
    return {};
  }

  std::expected<void, std::string> commit() {
    if (sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) {
      return std::unexpected(std::string("Failed to commit transaction: ") + sqlite3_errmsg(db_));
    }
    active_ = false;
    return {};
  }

 private:
  sqlite3* db_;
  bool active_{false};
};
}  // namespace

struct EventStore::Impl {
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection{nullptr, sqlite3_close};
  sqlite3* db{nullptr};
  mutable std::mutex db_mutex;

  explicit Impl(const std::filesystem::path& db_path) {
    if (db_path.has_parent_path()) {
      std::filesystem::create_directories(db_path.parent_path());
    }

    const int open_result = sqlite3_open(db_path.c_str(), &db);
    connection.reset(db);
    if (open_result != SQLITE_OK) {
      std::string err_msg = (db != nullptr) ? sqlite3_errmsg(db) : "Unknown SQLite error";
      throw std::runtime_error("Failed to open SQLite database at " + db_path.string() + ": " + err_msg);
    }

    execPragmasAndSchema();
  }

  ~Impl() = default;
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) noexcept = delete;
  Impl& operator=(Impl&&) noexcept = delete;

  void execPragmasAndSchema() const {
    char* err_msg = nullptr;
    const char* sql = R"(
            PRAGMA journal_mode=WAL;
            PRAGMA busy_timeout=5000;
            CREATE TABLE IF NOT EXISTS observation_events (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                timestamp_us INTEGER NOT NULL,
                source TEXT NOT NULL,
                category TEXT NOT NULL,
                subject TEXT NOT NULL,
                signal TEXT NOT NULL,
                value_type TEXT NOT NULL,
                value_text TEXT,
                severity TEXT NOT NULL,
                attributes_json TEXT NOT NULL
            );
            CREATE INDEX IF NOT EXISTS idx_events_timestamp ON observation_events(timestamp_us);
            CREATE INDEX IF NOT EXISTS idx_events_source_cat ON observation_events(source, category);
            CREATE INDEX IF NOT EXISTS idx_events_severity ON observation_events(severity);
            CREATE INDEX IF NOT EXISTS idx_severity_timestamp ON observation_events(severity, timestamp_us);
        )";

    if (sqlite3_exec(db, sql, nullptr, nullptr, &err_msg) != SQLITE_OK) {
      std::string err = (err_msg != nullptr) ? err_msg : "Schema error";
      sqlite3_free(err_msg);
      throw std::runtime_error("Failed to initialize database schema: " + err);
    }
  }

  [[nodiscard]] std::expected<size_t, std::string> measure(const char* sql) const {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
      return std::unexpected(sqlite3_errmsg(db));
    }
    const Statement statement{stmt, sqlite3_finalize};
    if (sqlite3_step(stmt) != SQLITE_ROW) {
      return std::unexpected(sqlite3_errmsg(db));
    }
    const auto value = sqlite3_column_int64(stmt, 0);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
      return std::unexpected(sqlite3_errmsg(db));
    }
    if (value < 0) {
      return std::unexpected("Negative SQLite capacity measurement");
    }
    return static_cast<size_t>(value);
  }

  [[nodiscard]] std::expected<size_t, std::string> usedBytes() const {
    return measure(
        "SELECT (page_count - freelist_count) * page_size "
        "FROM pragma_page_count, pragma_freelist_count, pragma_page_size");
  }

  [[nodiscard]] std::expected<size_t, std::string> evict(size_t count, size_t bytes, size_t target_count,
                                                         size_t target_bytes) const {
    if (count == target_count && bytes == target_bytes) {
      return 0;
    }
    const char* delete_sql = R"(
    DELETE FROM observation_events WHERE id IN (
      SELECT id FROM observation_events
      ORDER BY CASE severity
        WHEN 'debug' THEN 0
        WHEN 'info' THEN 1
        WHEN 'warning' THEN 2
        WHEN 'error' THEN 3
        WHEN 'critical' THEN 4
        ELSE 1 END ASC, timestamp_us ASC, id ASC
      LIMIT ?
    );
  )";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, delete_sql, -1, &stmt, nullptr) != SQLITE_OK) {
      return std::unexpected(std::string("Failed to prepare capacity prune statement: ") + sqlite3_errmsg(db));
    }
    const Statement statement{stmt, sqlite3_finalize};

    size_t current_count = count;
    while (current_count > target_count || bytes > target_bytes) {
      if (current_count == 0) {
        return std::unexpected("Cannot meet byte target with an empty event store");
      }
      const size_t to_delete = current_count > target_count ? current_count - target_count : 1;
      sqlite3_reset(stmt);
      if (sqlite3_bind_int64(stmt, 1, static_cast<int64_t>(to_delete)) != SQLITE_OK ||
          sqlite3_step(stmt) != SQLITE_DONE) {
        return std::unexpected(std::string("Failed to execute capacity prune deletion: ") + sqlite3_errmsg(db));
      }
      const auto changes = static_cast<size_t>(sqlite3_changes(db));
      if (changes == 0 || changes > current_count) {
        return std::unexpected("Capacity pruning made no progress");
      }
      current_count -= changes;
      if (bytes > target_bytes) {
        const auto measured = usedBytes();
        if (!measured) {
          return std::unexpected(measured.error());
        }
        bytes = *measured;
      }
    }
    return count - current_count;
  }
};

EventStore::EventStore(const std::filesystem::path& db_path) : pimpl_(std::make_unique<Impl>(db_path)) {}

EventStore::~EventStore() = default;
EventStore::EventStore(EventStore&&) noexcept = default;
EventStore& EventStore::operator=(EventStore&&) noexcept = default;

static std::string readColumnString(sqlite3_stmt* stmt, int col) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto* ptr = reinterpret_cast<const char*>(sqlite3_column_text(stmt, col));
  return (ptr != nullptr) ? std::string(ptr) : std::string();
}

static EventValue parseValuePayload(const std::string& val_type, const std::string& val_text) {
  if (val_type == "bool") {
    return (val_text == "1" || val_text == "true");
  }
  if (val_type == "int") {
    try {
      return std::stoll(val_text);
    } catch (...) {
      return int64_t{0};
    }
  }
  if (val_type == "double") {
    try {
      return std::stod(val_text);
    } catch (...) {
      return 0.0;
    }
  }
  if (val_type == "string") {
    return val_text;
  }
  return std::monostate{};
}

static ObservationEvent parseRow(sqlite3_stmt* stmt) {
  ObservationEvent event;
  event.id = sqlite3_column_int64(stmt, 0);

  const auto timestamp_us = sqlite3_column_int64(stmt, 1);
  event.timestamp = std::chrono::system_clock::time_point(std::chrono::microseconds(timestamp_us));

  event.source = readColumnString(stmt, 2);
  event.category = readColumnString(stmt, 3);
  event.subject = readColumnString(stmt, 4);
  event.signal = readColumnString(stmt, 5);

  const std::string val_type = readColumnString(stmt, 6);
  const std::string val_text = readColumnString(stmt, 7);
  event.value = parseValuePayload(val_type, val_text);

  const std::string sev_str = readColumnString(stmt, 8);
  const auto sev_res = severityFromString(sev_str);
  event.severity = sev_res.value_or(Severity::Info);

  event.attributes_json = readColumnString(stmt, 9);
  if (event.attributes_json.empty()) {
    event.attributes_json = "{}";
  }

  return event;
}

std::expected<int64_t, std::string> EventStore::insert(const ObservationEvent& event) {
  const std::scoped_lock lock(pimpl_->db_mutex);

  const char* sql = R"(
        INSERT INTO observation_events 
        (timestamp_us, source, category, subject, signal, value_type, value_text, severity, attributes_json)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);
    )";

  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(pimpl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
    return std::unexpected(std::string("Failed to prepare INSERT statement: ") + sqlite3_errmsg(pimpl_->db));
  }
  const Statement statement{stmt, sqlite3_finalize};

  const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(event.timestamp.time_since_epoch()).count();

  std::string val_type = "none";
  std::string val_text;

  std::visit(
      [&val_type, &val_text](const auto& arg) {
        using T = std::decay_t<decltype(arg)>;
        if constexpr (std::is_same_v<T, bool>) {
          val_type = "bool";
          val_text = arg ? "1" : "0";
        } else if constexpr (std::is_same_v<T, int64_t>) {
          val_type = "int";
          val_text = std::to_string(arg);
        } else if constexpr (std::is_same_v<T, double>) {
          val_type = "double";
          val_text = std::to_string(arg);
        } else if constexpr (std::is_same_v<T, std::string>) {
          val_type = "string";
          val_text = arg;
        }
      },
      event.value);

  const std::string sev_str = severityToString(event.severity);

  sqlite3_bind_int64(stmt, 1, micros);
  sqlite3_bind_text(stmt, 2, event.source.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 3, event.category.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 4, event.subject.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 5, event.signal.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 6, val_type.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 7, val_text.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 8, sev_str.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 9, event.attributes_json.c_str(), -1, SQLITE_TRANSIENT);

  if (sqlite3_step(stmt) != SQLITE_DONE) {
    std::string err = sqlite3_errmsg(pimpl_->db);

    return std::unexpected("Failed to execute INSERT: " + err);
  }

  return sqlite3_last_insert_rowid(pimpl_->db);
}

std::expected<size_t, std::string> EventStore::insertBatch(const std::vector<ObservationEvent>& events) {
  const std::scoped_lock lock(pimpl_->db_mutex);

  Transaction transaction{pimpl_->db};
  if (auto result = transaction.begin(); !result) {
    return std::unexpected(result.error());
  }

  const char* sql = R"(
        INSERT INTO observation_events 
        (timestamp_us, source, category, subject, signal, value_type, value_text, severity, attributes_json)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);
    )";

  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(pimpl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
    return std::unexpected(std::string("Failed to prepare INSERT statement: ") + sqlite3_errmsg(pimpl_->db));
  }
  const Statement statement{stmt, sqlite3_finalize};

  size_t inserted_count = 0;
  for (const auto& event : events) {
    const auto micros =
        std::chrono::duration_cast<std::chrono::microseconds>(event.timestamp.time_since_epoch()).count();

    std::string val_type = "none";
    std::string val_text;

    std::visit(
        [&val_type, &val_text](const auto& arg) {
          using T = std::decay_t<decltype(arg)>;
          if constexpr (std::is_same_v<T, bool>) {
            val_type = "bool";
            val_text = arg ? "1" : "0";
          } else if constexpr (std::is_same_v<T, int64_t>) {
            val_type = "int";
            val_text = std::to_string(arg);
          } else if constexpr (std::is_same_v<T, double>) {
            val_type = "double";
            val_text = std::to_string(arg);
          } else if constexpr (std::is_same_v<T, std::string>) {
            val_type = "string";
            val_text = arg;
          }
        },
        event.value);

    const std::string sev_str = severityToString(event.severity);

    sqlite3_reset(stmt);
    sqlite3_bind_int64(stmt, 1, micros);
    sqlite3_bind_text(stmt, 2, event.source.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, event.category.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, event.subject.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, event.signal.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, val_type.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 7, val_text.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 8, sev_str.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 9, event.attributes_json.c_str(), -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) != SQLITE_DONE) {
      return std::unexpected(std::string("Failed batch insert step: ") + sqlite3_errmsg(pimpl_->db));
    }
    ++inserted_count;
  }

  if (auto result = transaction.commit(); !result) {
    return std::unexpected(result.error());
  }
  return inserted_count;
}

std::expected<std::vector<ObservationEvent>, std::string> EventStore::query(const EventQuery& filter) const {
  const std::scoped_lock lock(pimpl_->db_mutex);

  std::string sql = R"(
        SELECT id, timestamp_us, source, category, subject, signal, value_type, value_text, severity, attributes_json
        FROM observation_events WHERE 1=1
    )";

  if (filter.start_time.has_value()) {
    sql += " AND timestamp_us >= ?";
  }
  if (filter.end_time.has_value()) {
    sql += " AND timestamp_us <= ?";
  }
  if (filter.source.has_value()) {
    sql += " AND source = ?";
  }
  if (filter.category.has_value()) {
    sql += " AND category = ?";
  }
  if (filter.subject.has_value()) {
    sql += " AND subject = ?";
  }
  if (filter.min_severity.has_value()) {
    sql += R"( AND CASE severity
      WHEN 'debug' THEN 0
      WHEN 'info' THEN 1
      WHEN 'warning' THEN 2
      WHEN 'error' THEN 3
      WHEN 'critical' THEN 4
      ELSE 1 END >= ?)";
  }

  sql += " ORDER BY timestamp_us DESC";

  if (filter.limit.has_value()) {
    sql += " LIMIT ?";
  }

  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(pimpl_->db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
    return std::unexpected(std::string("Failed to prepare query statement: ") + sqlite3_errmsg(pimpl_->db));
  }
  const Statement statement{stmt, sqlite3_finalize};

  int bind_idx = 1;
  if (filter.start_time.has_value()) {
    const auto micros =
        std::chrono::duration_cast<std::chrono::microseconds>(filter.start_time->time_since_epoch()).count();
    sqlite3_bind_int64(stmt, bind_idx++, micros);
  }
  if (filter.end_time.has_value()) {
    const auto micros =
        std::chrono::duration_cast<std::chrono::microseconds>(filter.end_time->time_since_epoch()).count();
    sqlite3_bind_int64(stmt, bind_idx++, micros);
  }
  if (filter.source.has_value()) {
    sqlite3_bind_text(stmt, bind_idx++, filter.source->c_str(), -1, SQLITE_TRANSIENT);
  }
  if (filter.category.has_value()) {
    sqlite3_bind_text(stmt, bind_idx++, filter.category->c_str(), -1, SQLITE_TRANSIENT);
  }
  if (filter.subject.has_value()) {
    sqlite3_bind_text(stmt, bind_idx++, filter.subject->c_str(), -1, SQLITE_TRANSIENT);
  }
  if (filter.min_severity.has_value()) {
    sqlite3_bind_int(stmt, bind_idx++, static_cast<int>(*filter.min_severity));
  }
  if (filter.limit.has_value()) {
    sqlite3_bind_int64(stmt, bind_idx++, static_cast<int64_t>(*filter.limit));
  }

  std::vector<ObservationEvent> results;
  int status = sqlite3_step(stmt);
  while (status == SQLITE_ROW) {
    auto event = parseRow(stmt);
    results.push_back(std::move(event));
    status = sqlite3_step(stmt);
  }
  if (status != SQLITE_DONE) {
    return std::unexpected(std::string("Failed to query events: ") + sqlite3_errmsg(pimpl_->db));
  }

  return results;
}

std::expected<size_t, std::string> EventStore::pruneEvents(std::chrono::system_clock::time_point older_than) {
  const std::scoped_lock lock(pimpl_->db_mutex);

  const char* sql = "DELETE FROM observation_events WHERE timestamp_us < ?;";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(pimpl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
    return std::unexpected(std::string("Failed to prepare DELETE statement: ") + sqlite3_errmsg(pimpl_->db));
  }
  const Statement statement{stmt, sqlite3_finalize};

  const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(older_than.time_since_epoch()).count();
  sqlite3_bind_int64(stmt, 1, micros);

  if (sqlite3_step(stmt) != SQLITE_DONE) {
    std::string err = sqlite3_errmsg(pimpl_->db);

    return std::unexpected("Failed to prune events: " + err);
  }

  return static_cast<size_t>(sqlite3_changes(pimpl_->db));
}

std::expected<size_t, std::string> EventStore::pruneEventsByAge(std::chrono::system_clock::time_point older_than) {
  return pruneEvents(older_than);
}

std::expected<size_t, std::string> EventStore::pruneEventsByCapacity(size_t max_bytes, size_t max_events) {
  const std::scoped_lock lock(pimpl_->db_mutex);

  Transaction transaction{pimpl_->db};
  if (auto result = transaction.begin(); !result) {
    return std::unexpected(result.error());
  }
  const auto count = pimpl_->measure("SELECT count(*) FROM observation_events");
  if (!count) {
    return std::unexpected(count.error());
  }
  const auto bytes = pimpl_->usedBytes();
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  const auto target = [](size_t limit) {
    constexpr size_t kDenominator = 10;
    return limit - (limit / kDenominator) - (limit % kDenominator != 0 ? 1 : 0);
  };
  const auto target_count = max_events != 0 && *count > max_events ? target(max_events) : *count;
  const auto target_bytes = max_bytes != 0 && *bytes > max_bytes ? target(max_bytes) : *bytes;
  if (*bytes > target_bytes) {
    // Page one holds the schema. Each table and index retains its root even when empty.
    const auto minimum = pimpl_->measure(
        "SELECT (1 + count(*)) * page_size FROM sqlite_schema, "
        "pragma_page_size WHERE rootpage > 0");
    if (!minimum) {
      return std::unexpected(minimum.error());
    }
    if (target_bytes < *minimum) {
      return std::unexpected("Byte target below minimum database footprint");
    }
  }

  const auto deleted = pimpl_->evict(*count, *bytes, target_count, target_bytes);
  if (!deleted) {
    return std::unexpected(deleted.error());
  }
  if (auto result = transaction.commit(); !result) {
    return std::unexpected(result.error());
  }
  return *deleted;
}

std::expected<void, std::string> EventStore::checkpointWal() {
  const std::scoped_lock lock(pimpl_->db_mutex);

  char* err_msg = nullptr;
  if (sqlite3_exec(pimpl_->db, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, &err_msg) != SQLITE_OK) {
    std::string err = (err_msg != nullptr) ? err_msg : "WAL checkpoint error";
    sqlite3_free(err_msg);
    return std::unexpected("Failed WAL checkpoint: " + err);
  }

  return {};
}

std::expected<size_t, std::string> EventStore::exportToJsonl(const std::filesystem::path& dest_path,
                                                             const EventQuery& filter) const {
  auto events_res = query(filter);
  if (!events_res.has_value()) {
    return std::unexpected(events_res.error());
  }

  if (dest_path.has_parent_path()) {
    std::filesystem::create_directories(dest_path.parent_path());
  }

  const std::filesystem::path tmp_path = dest_path.string() + ".tmp";
  std::ofstream out{tmp_path, std::ios::out | std::ios::trunc};
  if (!out) {
    return std::unexpected("Failed to open temporary file for export: " + tmp_path.string());
  }

  size_t exported_count = 0;
  for (const auto& event : *events_res) {
    out << event.toJson() << "\n";
    if (!out) {
      out.close();
      std::filesystem::remove(tmp_path);
      return std::unexpected("Failed writing event JSON to " + tmp_path.string());
    }
    ++exported_count;
  }

  out.flush();
  out.close();
  if (!out) {
    std::filesystem::remove(tmp_path);
    return std::unexpected("Failed closing temporary export file " + tmp_path.string());
  }

  std::error_code rename_ec;
  std::filesystem::rename(tmp_path, dest_path, rename_ec);
  if (rename_ec) {
    std::filesystem::remove(tmp_path);
    return std::unexpected("Failed atomic rename to destination file " + dest_path.string() + ": " +
                           rename_ec.message());
  }

  return exported_count;
}

}  // namespace holonightd
