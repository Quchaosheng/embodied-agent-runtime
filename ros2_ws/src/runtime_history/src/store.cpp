#include "runtime_history/store.hpp"

#include <sqlite3.h>

#include <limits>
#include <stdexcept>

namespace runtime_history
{
namespace
{

constexpr char kSchema[] =
  "CREATE TABLE IF NOT EXISTS task_runs ("
  "task_id TEXT PRIMARY KEY,"
  "request_id TEXT NOT NULL DEFAULT '',"
  "workflow_id TEXT NOT NULL DEFAULT '',"
  "goal_id TEXT NOT NULL DEFAULT '',"
  "target_id TEXT NOT NULL,"
  "action_status INTEGER NOT NULL,"
  "outcome INTEGER NOT NULL,"
  "error_code INTEGER NOT NULL,"
  "duration_ms INTEGER NOT NULL,"
  "message TEXT NOT NULL,"
  "completed_at_ns INTEGER NOT NULL)";

// Durable idempotency ledger. state is one of ADMITTED, DISPATCHING, COMPLETED,
// CANCELED, SAFE_STOP, DEVICE_FAULT, ABORTED, REJECTED, CANCEL_FAILED,
// TIMED_OUT or UNCERTAIN. updated_at_ns drives bounded retention.
constexpr char kIdempotencySchema[] =
  "CREATE TABLE IF NOT EXISTS request_idempotency ("
  "request_id TEXT PRIMARY KEY,"
  "fingerprint TEXT NOT NULL,"
  "state TEXT NOT NULL,"
  "outcome INTEGER NOT NULL,"
  "error_code INTEGER NOT NULL,"
  "message TEXT NOT NULL,"
  "updated_at_ns INTEGER NOT NULL)";

// Indexes for the queries `stats()` and retention already run: the percentile
// probes walk duration_ms in order, the outcome grouping reads outcome, and the
// retention delete and keep-floor order by updated_at_ns. CREATE IF NOT EXISTS
// also upgrades a database written before they existed; the measured cost is in
// scripts/benchmark_stats_indexes.py.
constexpr char kIndexes[] =
  "CREATE INDEX IF NOT EXISTS task_runs_duration_ms ON task_runs(duration_ms);"
  "CREATE INDEX IF NOT EXISTS task_runs_outcome ON task_runs(outcome);"
  "CREATE INDEX IF NOT EXISTS request_idempotency_updated_at_ns "
  "ON request_idempotency(updated_at_ns)";

class Statement
{
public:
  Statement(sqlite3 * db, const char * sql)
  {
    if (sqlite3_prepare_v2(db, sql, -1, &value_, nullptr) != SQLITE_OK) {
      throw std::runtime_error(sqlite3_errmsg(db));
    }
  }

  ~Statement() {sqlite3_finalize(value_);}
  sqlite3_stmt * get() const {return value_;}

private:
  sqlite3_stmt * value_{};
};

void check(sqlite3 * db, int result)
{
  if (result != SQLITE_OK) {
    throw std::runtime_error(sqlite3_errmsg(db));
  }
}

void execute(sqlite3 * db, const char * sql)
{
  char * error{};
  if (sqlite3_exec(db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
    const std::string message = error == nullptr ? sqlite3_errmsg(db) : error;
    sqlite3_free(error);
    throw std::runtime_error(message);
  }
}

void bind_text(sqlite3 * db, sqlite3_stmt * statement, int index, const std::string & value)
{
  check(
    db, sqlite3_bind_text(
      statement, index, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT));
}

std::string enable_wal(sqlite3 * db)
{
  Statement statement(db, "PRAGMA journal_mode=WAL");
  if (sqlite3_step(statement.get()) != SQLITE_ROW) {
    throw std::runtime_error(sqlite3_errmsg(db));
  }
  const auto * value = sqlite3_column_text(statement.get(), 0);
  return value == nullptr ? std::string{} :
         std::string(reinterpret_cast<const char *>(value));
}

bool same(const TaskRecord & left, const TaskRecord & right)
{
  return left.task_id == right.task_id && left.target_id == right.target_id &&
         left.action_status == right.action_status && left.outcome == right.outcome &&
         left.error_code == right.error_code && left.duration_ms == right.duration_ms &&
         left.message == right.message && left.completed_at_ns == right.completed_at_ns;
}

// The gateway's own "never dispatched" outcome. See gateway_service.cpp.
constexpr int kRejectedOutcome = 4;

std::uint64_t nearest_rank_offset(const std::uint64_t count, const std::uint64_t percent)
{
  return (percent * count + 99) / 100 - 1;
}

// `succeeded_only` selects one population: true for completed runs, false for the
// rest. A single mixed scan let a slow SAFE_STOP dominate a fast success.
std::uint64_t duration_at_offset(
  sqlite3 * db, const std::uint64_t offset, const bool succeeded_only)
{
  const char * sql = succeeded_only ?
    "SELECT duration_ms FROM task_runs WHERE outcome = 0 "
    "ORDER BY duration_ms LIMIT 1 OFFSET ?" :
    "SELECT duration_ms FROM task_runs WHERE outcome != 0 "
    "ORDER BY duration_ms LIMIT 1 OFFSET ?";
  Statement statement(db, sql);
  check(db, sqlite3_bind_int64(
      statement.get(), 1, static_cast<sqlite3_int64>(offset)));
  if (sqlite3_step(statement.get()) != SQLITE_ROW) {
    throw std::runtime_error(sqlite3_errmsg(db));
  }
  return static_cast<std::uint64_t>(sqlite3_column_int64(statement.get(), 0));
}

std::uint64_t count_where(sqlite3 * db, const bool succeeded_only)
{
  Statement statement(
    db, succeeded_only ? "SELECT COUNT(*) FROM task_runs WHERE outcome = 0" :
    "SELECT COUNT(*) FROM task_runs WHERE outcome != 0");
  if (sqlite3_step(statement.get()) != SQLITE_ROW) {
    throw std::runtime_error(sqlite3_errmsg(db));
  }
  return static_cast<std::uint64_t>(sqlite3_column_int64(statement.get(), 0));
}

std::uint64_t max_where(sqlite3 * db, const bool succeeded_only)
{
  Statement statement(
    db, succeeded_only ? "SELECT MAX(duration_ms) FROM task_runs WHERE outcome = 0" :
    "SELECT MAX(duration_ms) FROM task_runs WHERE outcome != 0");
  if (sqlite3_step(statement.get()) != SQLITE_ROW) {
    throw std::runtime_error(sqlite3_errmsg(db));
  }
  return sqlite3_column_type(statement.get(), 0) == SQLITE_NULL ? 0U :
         static_cast<std::uint64_t>(sqlite3_column_int64(statement.get(), 0));
}

// Shared by both connections: the statistics are a property of the file, so the
// writer and the read-only reader must not answer it differently. Successful and
// failed runs are separate populations: a slow SAFE_STOP must not move the
// percentiles that describe completions.
RuntimeStats stats_on(sqlite3 * db)
{
  RuntimeStats result{};
  Statement summary(db, "SELECT COUNT(*) FROM task_runs");
  if (sqlite3_step(summary.get()) != SQLITE_ROW) {
    throw std::runtime_error(sqlite3_errmsg(db));
  }
  const auto count = static_cast<std::uint64_t>(sqlite3_column_int64(summary.get(), 0));
  if (count == 0) {
    return result;
  }

  result.has_data = true;
  result.sample_count = count;
  Statement outcomes(db, "SELECT outcome,COUNT(*) FROM task_runs GROUP BY outcome");
  while (true) {
    const auto step = sqlite3_step(outcomes.get());
    if (step == SQLITE_DONE) {
      break;
    }
    if (step != SQLITE_ROW) {
      throw std::runtime_error(sqlite3_errmsg(db));
    }
    const auto outcome = sqlite3_column_int(outcomes.get(), 0);
    const auto tally = static_cast<std::uint64_t>(sqlite3_column_int64(outcomes.get(), 1));
    if (outcome >= 0 && outcome < static_cast<int>(result.outcome_counts.size())) {
      result.outcome_counts[static_cast<std::size_t>(outcome)] += tally;
    } else if (outcome == kRejectedOutcome) {
      result.rejected_count += tally;
    }
  }

  const auto succeeded = count_where(db, true);
  if (succeeded > 0) {
    result.p50_ms = duration_at_offset(db, nearest_rank_offset(succeeded, 50), true);
    result.p95_ms = duration_at_offset(db, nearest_rank_offset(succeeded, 95), true);
    result.p99_ms = duration_at_offset(db, nearest_rank_offset(succeeded, 99), true);
    result.max_ms = max_where(db, true);
  }

  const auto failed = count_where(db, false);
  result.failure_count = failed;
  if (failed > 0) {
    result.has_failure_data = true;
    result.failure_p50_ms = duration_at_offset(db, nearest_rank_offset(failed, 50), false);
    result.failure_p95_ms = duration_at_offset(db, nearest_rank_offset(failed, 95), false);
    result.failure_p99_ms = duration_at_offset(db, nearest_rank_offset(failed, 99), false);
    result.failure_max_ms = max_where(db, false);
  }
  return result;
}
}

}  // namespace

Store::Store(const std::string & path)
: path_(path)
{
  const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
  if (sqlite3_open_v2(path.c_str(), &db_, flags, nullptr) != SQLITE_OK) {
    const std::string message = db_ ==
      nullptr ? "failed to open SQLite database" : sqlite3_errmsg(db_);
    sqlite3_close(db_);
    db_ = nullptr;
    throw std::runtime_error(message);
  }

  try {
    execute(db_, "PRAGMA busy_timeout=1000");
    if (enable_wal(db_) != "wal") {
      throw std::runtime_error("SQLite database does not support WAL mode");
    }
    execute(db_, kSchema);
    // Databases created before correlation identity existed keep their rows:
    // add the columns in place rather than rewriting history. A fresh database
    // already has them, and SQLite reports that as a duplicate-column error.
    for (const auto * column : {"request_id", "workflow_id", "goal_id"}) {
      char * error{};
      const std::string sql =
        std::string("ALTER TABLE task_runs ADD COLUMN ") + column + " TEXT NOT NULL DEFAULT ''";
      if (sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
        const std::string message = error == nullptr ? "" : error;
        sqlite3_free(error);
        if (message.find("duplicate column name") == std::string::npos) {
          throw std::runtime_error(message.empty() ? sqlite3_errmsg(db_) : message);
        }
      }
    }
    execute(db_, kIdempotencySchema);
    // Runs on every open, so a database written before the indexes existed gains
    // them here instead of on a separate migration step.
    execute(db_, kIndexes);
  } catch (...) {
    sqlite3_close(db_);
    db_ = nullptr;
    throw;
  }
}

Store::~Store()
{
  sqlite3_close(db_);
}

bool Store::insert(const TaskRecord & record)
{
  const std::lock_guard<std::mutex> lock(mutex_);
  if (record.duration_ms > static_cast<std::uint64_t>(std::numeric_limits<sqlite3_int64>::max())) {
    return false;
  }

  try {
    execute(db_, "BEGIN IMMEDIATE");
    // Idempotence is part of the history contract: repeated terminal events
    // must not create a second row for the same task completion.
    Statement statement(
      db_,
      "INSERT OR IGNORE INTO task_runs ("
      "task_id,request_id,workflow_id,goal_id,target_id,action_status,outcome,error_code,"
      "duration_ms,message,completed_at_ns) "
      "VALUES (?,?,?,?,?,?,?,?,?,?,?)");
    auto * value = statement.get();
    bind_text(db_, value, 1, record.task_id);
    bind_text(db_, value, 2, record.request_id);
    bind_text(db_, value, 3, record.workflow_id);
    bind_text(db_, value, 4, record.goal_id);
    bind_text(db_, value, 5, record.target_id);
    check(db_, sqlite3_bind_int(value, 6, record.action_status));
    check(db_, sqlite3_bind_int(value, 7, record.outcome));
    check(db_, sqlite3_bind_int(value, 8, record.error_code));
    check(db_, sqlite3_bind_int64(value, 9, static_cast<sqlite3_int64>(record.duration_ms)));
    bind_text(db_, value, 10, record.message);
    check(db_, sqlite3_bind_int64(value, 11, record.completed_at_ns));
    if (sqlite3_step(value) != SQLITE_DONE) {
      execute(db_, "ROLLBACK");
      return false;
    }

    const bool inserted = sqlite3_changes(db_) == 1;
    const auto existing = inserted ? std::optional<TaskRecord>{} : get_unlocked(record.task_id);
    const bool accepted = inserted || (existing.has_value() && same(*existing, record));
    execute(db_, "COMMIT");
    return accepted;
  } catch (...) {
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    return false;
  }
}

std::optional<TaskRecord> Store::get(const std::string & task_id) const
{
  const std::lock_guard<std::mutex> lock(mutex_);
  return get_unlocked(task_id);
}

std::optional<TaskRecord> Store::get_unlocked(const std::string & task_id) const
{
  Statement statement(
    db_,
    "SELECT task_id,request_id,workflow_id,goal_id,target_id,action_status,outcome,"
    "error_code,duration_ms,message,completed_at_ns FROM task_runs WHERE task_id=?");
  auto * value = statement.get();
  bind_text(db_, value, 1, task_id);
  const int result = sqlite3_step(value);
  if (result == SQLITE_DONE) {
    return std::nullopt;
  }
  if (result != SQLITE_ROW) {
    throw std::runtime_error(sqlite3_errmsg(db_));
  }

  const auto text = [value](int column) {
      const auto * result = sqlite3_column_text(value, column);
      return result == nullptr ? std::string{} :
             std::string(reinterpret_cast<const char *>(result));
    };
  return TaskRecord{
    text(0), text(1), text(2), text(3), text(4),
    static_cast<std::uint8_t>(sqlite3_column_int(value, 5)),
    static_cast<std::uint8_t>(sqlite3_column_int(value, 6)),
    static_cast<std::uint16_t>(sqlite3_column_int(value, 7)),
    static_cast<std::uint64_t>(sqlite3_column_int64(value, 8)), text(9),
    sqlite3_column_int64(value, 10)};
}

bool Store::put_idempotency(const IdempotencyRecord & record)
{
  const std::lock_guard<std::mutex> lock(mutex_);
  if (record.request_id.empty() || record.fingerprint.empty()) {
    return false;
  }
  try {
    Statement statement(
      db_,
      "INSERT INTO request_idempotency ("
      "request_id,fingerprint,state,outcome,error_code,message,updated_at_ns) "
      "VALUES (?,?,?,?,?,?,?) "
      "ON CONFLICT(request_id) DO UPDATE SET "
      "fingerprint=excluded.fingerprint,state=excluded.state,outcome=excluded.outcome,"
      "error_code=excluded.error_code,message=excluded.message,"
      "updated_at_ns=excluded.updated_at_ns "
      // A stored fingerprint is immutable: a changed payload must conflict
      // forever, not silently overwrite the admitted identity.
      "WHERE request_idempotency.fingerprint=excluded.fingerprint");
    auto * value = statement.get();
    bind_text(db_, value, 1, record.request_id);
    bind_text(db_, value, 2, record.fingerprint);
    bind_text(db_, value, 3, record.state);
    check(db_, sqlite3_bind_int(value, 4, record.outcome));
    check(db_, sqlite3_bind_int(value, 5, record.error_code));
    bind_text(db_, value, 6, record.message);
    check(db_, sqlite3_bind_int64(value, 7, record.updated_at_ns));
    if (sqlite3_step(value) != SQLITE_DONE) {
      return false;
    }
    // The upsert carries a fingerprint guard, so a changed payload updates no
    // row at all. Reporting success there would tell a caller an uncertain
    // request was resolved while the stored row is untouched.
    return sqlite3_changes(db_) > 0;
  } catch (...) {
    return false;
  }
}

std::optional<IdempotencyRecord> Store::get_idempotency(const std::string & request_id) const
{
  const std::lock_guard<std::mutex> lock(mutex_);
  Statement statement(
    db_,
    "SELECT request_id,fingerprint,state,outcome,error_code,message,updated_at_ns "
    "FROM request_idempotency WHERE request_id=?");
  auto * value = statement.get();
  bind_text(db_, value, 1, request_id);
  const int result = sqlite3_step(value);
  if (result == SQLITE_DONE) {
    return std::nullopt;
  }
  if (result != SQLITE_ROW) {
    throw std::runtime_error(sqlite3_errmsg(db_));
  }
  const auto text = [value](int column) {
      const auto * field = sqlite3_column_text(value, column);
      return field == nullptr ? std::string{} :
             std::string(reinterpret_cast<const char *>(field));
    };
  return IdempotencyRecord{
    text(0), text(1), text(2), static_cast<std::uint8_t>(sqlite3_column_int(value, 3)),
    static_cast<std::uint16_t>(sqlite3_column_int(value, 4)), text(5),
    sqlite3_column_int64(value, 6)};
}

std::size_t Store::prune_idempotency(
  const std::int64_t older_than_ns, const std::size_t keep_at_least,
  const std::vector<std::string> & reclaimable_states)
{
  const std::lock_guard<std::mutex> lock(mutex_);
  try {
    execute(db_, "BEGIN IMMEDIATE");
    // Only unexpired rows are protected by the keep floor; expired rows must
    // stay reclaimable or a bounded ledger could never shrink. Unresolved
    // states are excluded from the delete set entirely.
    std::string placeholders;
    for (std::size_t index = 0; index < reclaimable_states.size(); ++index) {
      placeholders += index == 0 ? "?" : ",?";
    }
    const std::string sql =
      "DELETE FROM request_idempotency WHERE updated_at_ns < ? AND state IN (" +
      placeholders + ") AND request_id NOT IN ("
      "SELECT request_id FROM request_idempotency WHERE updated_at_ns >= ? "
      "ORDER BY updated_at_ns DESC LIMIT ?)";
    Statement statement(db_, sql.c_str());
    check(db_, sqlite3_bind_int64(statement.get(), 1, older_than_ns));
    int parameter = 2;
    for (const auto & state : reclaimable_states) {
      bind_text(db_, statement.get(), parameter++, state);
    }
    check(db_, sqlite3_bind_int64(statement.get(), parameter++, older_than_ns));
    check(db_, sqlite3_bind_int64(
        statement.get(), parameter, static_cast<sqlite3_int64>(keep_at_least)));
    if (sqlite3_step(statement.get()) != SQLITE_DONE) {
      execute(db_, "ROLLBACK");
      return 0;
    }
    const auto removed = static_cast<std::size_t>(sqlite3_changes(db_));
    execute(db_, "COMMIT");
    return removed;
  } catch (...) {
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    return 0;
  }
}

std::size_t Store::count_idempotency(const std::int64_t not_older_than_ns) const
{
  const std::lock_guard<std::mutex> lock(mutex_);
  Statement statement(
    db_, "SELECT COUNT(*) FROM request_idempotency WHERE updated_at_ns >= ?");
  check(db_, sqlite3_bind_int64(statement.get(), 1, not_older_than_ns));
  if (sqlite3_step(statement.get()) != SQLITE_ROW) {
    throw std::runtime_error(sqlite3_errmsg(db_));
  }
  return static_cast<std::size_t>(sqlite3_column_int64(statement.get(), 0));
}

RuntimeStats Store::stats() const
{
  const std::lock_guard<std::mutex> lock(mutex_);
  return stats_on(db_);
}

Store::Reader::Reader(const std::string & path)
{
  // Read-only, and no CREATE: a mistyped path must fail rather than leave an
  // empty database that answers every query with "no data".
  const int flags = SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX;
  if (sqlite3_open_v2(path.c_str(), &db_, flags, nullptr) != SQLITE_OK) {
    const std::string message = db_ ==
      nullptr ? "failed to open SQLite database read-only" : sqlite3_errmsg(db_);
    sqlite3_close(db_);
    db_ = nullptr;
    throw std::runtime_error(message);
  }
  try {
    execute(db_, "PRAGMA busy_timeout=1000");
    // Not a durability change: the writer already set WAL, and WAL is a
    // persistent property of the file. Re-reading it here only confirms the
    // reader can see the file it was pointed at.
    if (enable_wal(db_) != "wal") {
      throw std::runtime_error("SQLite database does not support WAL mode");
    }
  } catch (...) {
    sqlite3_close(db_);
    db_ = nullptr;
    throw;
  }
}

Store::Reader::~Reader()
{
  sqlite3_close(db_);
}

RuntimeStats Store::Reader::stats() const
{
  const std::lock_guard<std::mutex> lock(mutex_);
  return stats_on(db_);
}

bool Store::Reader::has_task(const std::string & task_id) const
{
  const std::lock_guard<std::mutex> lock(mutex_);
  Statement statement(db_, "SELECT 1 FROM task_runs WHERE task_id=?");
  bind_text(db_, statement.get(), 1, task_id);
  const int result = sqlite3_step(statement.get());
  if (result == SQLITE_ROW) {
    return true;
  }
  if (result != SQLITE_DONE) {
    throw std::runtime_error(sqlite3_errmsg(db_));
  }
  return false;
}

std::size_t Store::prune_task_runs(
  const std::int64_t older_than_ns, const std::size_t keep_at_least)
{
  const std::lock_guard<std::mutex> lock(mutex_);
  try {
    execute(db_, "BEGIN IMMEDIATE");
    // The keep floor is by completed_at_ns, newest first, so the most recent
    // history is never deleted to satisfy the age rule.
    Statement statement(
      db_,
      "DELETE FROM task_runs WHERE completed_at_ns < ? AND task_id NOT IN ("
      "SELECT task_id FROM task_runs ORDER BY completed_at_ns DESC LIMIT ?)");
    check(db_, sqlite3_bind_int64(statement.get(), 1, older_than_ns));
    check(db_, sqlite3_bind_int64(
        statement.get(), 2, static_cast<sqlite3_int64>(keep_at_least)));
    if (sqlite3_step(statement.get()) != SQLITE_DONE) {
      throw std::runtime_error(sqlite3_errmsg(db_));
    }
    const auto removed = static_cast<std::size_t>(sqlite3_changes(db_));
    execute(db_, "COMMIT");
    return removed;
  } catch (...) {
    try {
      execute(db_, "ROLLBACK");
    } catch (...) {
    }
    throw;
  }
}

}  // namespace runtime_history
