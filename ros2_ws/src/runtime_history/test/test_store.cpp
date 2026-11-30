#include "runtime_history/store.hpp"

#include <sqlite3.h>

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace
{

class TemporaryDatabase
{
public:
  TemporaryDatabase()
  : path_(std::filesystem::temp_directory_path() /
      ("runtime_history_" + std::to_string(counter_++) + ".sqlite3"))
  {
    std::filesystem::remove(path_);
  }

  ~TemporaryDatabase()
  {
    std::filesystem::remove(path_);
    std::filesystem::remove(path_.string() + "-wal");
    std::filesystem::remove(path_.string() + "-shm");
  }

  std::string path() const {return path_.string();}

private:
  static inline unsigned counter_{};
  std::filesystem::path path_;
};

runtime_history::TaskRecord record(
  std::string task_id = "task-1", std::uint64_t duration_ms = 25,
  std::uint8_t outcome = 0)
{
  return {
    std::move(task_id), "request-1", "single_task", "goal-1", "arm", 1, outcome, 302,
    duration_ms, "completed", 123456789};
}

std::string query_text(const std::string & path, const char * sql)
{
  sqlite3 * db{};
  if (sqlite3_open(path.c_str(), &db) != SQLITE_OK) {
    throw std::runtime_error("failed to open test database");
  }
  sqlite3_stmt * statement{};
  if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) != SQLITE_OK ||
    sqlite3_step(statement) != SQLITE_ROW)
  {
    sqlite3_finalize(statement);
    sqlite3_close(db);
    throw std::runtime_error("failed to query test database");
  }
  const auto * value = sqlite3_column_text(statement, 0);
  const std::string result = value == nullptr ? "" : reinterpret_cast<const char *>(value);
  sqlite3_finalize(statement);
  sqlite3_close(db);
  return result;
}

TEST(StoreTest, CreatesExactSchema)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());

  EXPECT_EQ(
    query_text(
      database.path(),
      "SELECT sql FROM sqlite_master WHERE type='table' AND name='task_runs'"),
    "CREATE TABLE task_runs ("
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
    "completed_at_ns INTEGER NOT NULL)"
  );
}

TEST(StoreTest, EnablesWalAndBusyTimeout)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());

  EXPECT_EQ(query_text(database.path(), "PRAGMA journal_mode"), "wal");

  sqlite3 * lock{};
  ASSERT_EQ(sqlite3_open(database.path().c_str(), &lock), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(lock, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr), SQLITE_OK);
  const auto started_at = std::chrono::steady_clock::now();
  EXPECT_FALSE(store.insert(record("locked")));
  const auto elapsed = std::chrono::steady_clock::now() - started_at;
  EXPECT_GE(elapsed, std::chrono::milliseconds(900));
  EXPECT_LT(elapsed, std::chrono::seconds(3));
  EXPECT_EQ(sqlite3_exec(lock, "ROLLBACK", nullptr, nullptr, nullptr), SQLITE_OK);
  sqlite3_close(lock);
}

TEST(StoreTest, CreatesTheStatisticsAndRetentionIndexes)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());

  EXPECT_EQ(
    query_text(
      database.path(),
      "SELECT group_concat(name, ',') FROM ("
      "SELECT name FROM sqlite_master WHERE type='index' AND name LIKE 'task_runs_%' "
      "OR name LIKE 'request_idempotency_%' ORDER BY name)"),
    "request_idempotency_updated_at_ns,task_runs_duration_ms,task_runs_outcome");
}

// A database written before the indexes existed must gain them on open without
// losing rows: the statistics query is what the change exists for.
TEST(StoreTest, AddsMissingIndexesToAnExistingDatabase)
{
  TemporaryDatabase database;
  {
    runtime_history::Store store(database.path());
    ASSERT_TRUE(store.insert(record("task-before")));
    const runtime_history::IdempotencyRecord claimed{
      "request-before", "fp-before", "COMPLETED", 0, 0, "done", 1000};
    ASSERT_TRUE(store.put_idempotency(claimed));
  }
  sqlite3 * older{};
  ASSERT_EQ(sqlite3_open(database.path().c_str(), &older), SQLITE_OK);
  ASSERT_EQ(
    sqlite3_exec(
      older, "DROP INDEX task_runs_duration_ms; DROP INDEX task_runs_outcome; "
      "DROP INDEX request_idempotency_updated_at_ns", nullptr, nullptr, nullptr),
    SQLITE_OK);
  sqlite3_close(older);

  runtime_history::Store store(database.path());
  const auto stats = store.stats();
  EXPECT_EQ(stats.sample_count, 1U);
  EXPECT_EQ(stats.p50_ms, 25U);
  EXPECT_EQ(store.get("task-before")->message, "completed");
  EXPECT_EQ(store.get_idempotency("request-before")->state, "COMPLETED");
  EXPECT_EQ(
    query_text(
      database.path(),
      "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name IN "
      "('task_runs_duration_ms','task_runs_outcome','request_idempotency_updated_at_ns')"),
    "3");
}

TEST(StoreTest, InsertsAndGetsEveryField)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  const runtime_history::TaskRecord expected{
    "task-7", "request-7", "ready_then_task", "goal-7", "welder", 3, 2, 65535, 9876,
    "operator's note", -42};

  ASSERT_TRUE(store.insert(expected));
  const auto actual = store.get(expected.task_id);

  ASSERT_TRUE(actual.has_value());
  EXPECT_EQ(actual->task_id, expected.task_id);
  EXPECT_EQ(actual->request_id, expected.request_id);
  EXPECT_EQ(actual->workflow_id, expected.workflow_id);
  EXPECT_EQ(actual->goal_id, expected.goal_id);
  EXPECT_EQ(actual->target_id, expected.target_id);
  EXPECT_EQ(actual->action_status, expected.action_status);
  EXPECT_EQ(actual->outcome, expected.outcome);
  EXPECT_EQ(actual->error_code, expected.error_code);
  EXPECT_EQ(actual->duration_ms, expected.duration_ms);
  EXPECT_EQ(actual->message, expected.message);
  EXPECT_EQ(actual->completed_at_ns, expected.completed_at_ns);
  EXPECT_FALSE(store.get("missing").has_value());
}

TEST(StoreTest, TreatsExactDuplicateAsSuccessfulNoOp)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  const auto expected = record();

  ASSERT_TRUE(store.insert(expected));
  EXPECT_TRUE(store.insert(expected));
  EXPECT_EQ(query_text(database.path(), "SELECT count(*) FROM task_runs"), "1");
}

TEST(StoreTest, RejectsConflictingDuplicateWithoutOverwrite)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  const auto expected = record();
  auto conflicting = expected;
  conflicting.message = "different";

  ASSERT_TRUE(store.insert(expected));
  EXPECT_FALSE(store.insert(conflicting));

  const auto actual = store.get(expected.task_id);
  ASSERT_TRUE(actual.has_value());
  EXPECT_EQ(actual->message, expected.message);
  EXPECT_EQ(query_text(database.path(), "SELECT count(*) FROM task_runs"), "1");
}

TEST(StoreTest, ReportsNoDataForEmptyTable)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());

  const auto stats = store.stats();

  EXPECT_FALSE(stats.has_data);
  EXPECT_EQ(stats.sample_count, 0U);
  EXPECT_EQ(stats.outcome_counts, (std::array<std::uint64_t, 4>{}));
}

TEST(StoreTest, ComputesNearestRankStatistics)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  const std::array<std::uint64_t, 5> durations{10, 20, 30, 40, 100};

  for (std::size_t i = 0; i < durations.size(); ++i) {
    ASSERT_TRUE(store.insert(record("task-" + std::to_string(i), durations[i], i % 4)));
  }

  const auto stats = store.stats();
  EXPECT_TRUE(stats.has_data);
  EXPECT_EQ(stats.sample_count, 5U);
  EXPECT_EQ(stats.outcome_counts, (std::array<std::uint64_t, 4>{2, 1, 1, 1}));
  // Durations 10 and 100 are the two successes (outcome 0); 20/30/40 are not.
  // The percentiles are per population now, so the mixed set no longer applies.
  EXPECT_EQ(stats.p50_ms, 10U);
  EXPECT_EQ(stats.p95_ms, 100U);
  EXPECT_EQ(stats.p99_ms, 100U);
  EXPECT_EQ(stats.max_ms, 100U);
  EXPECT_TRUE(stats.has_failure_data);
  EXPECT_EQ(stats.failure_count, 3U);
  EXPECT_EQ(stats.failure_p50_ms, 30U);
  EXPECT_EQ(stats.failure_max_ms, 40U);
}

TEST(StoreTest, SerializesConcurrentInsertsOnOneStore)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  constexpr std::size_t thread_count = 32;
  std::atomic<std::size_t> ready{};
  std::atomic<bool> start{};
  std::vector<int> results(thread_count);
  std::vector<std::thread> threads;

  for (std::size_t i = 0; i < thread_count; ++i) {
    threads.emplace_back([&, i]() {
        ++ready;
        while (!start.load()) {
          std::this_thread::yield();
        }
        results[i] = store.insert(record("concurrent-" + std::to_string(i), i));
    });
  }
  while (ready.load() != thread_count) {
    std::this_thread::yield();
  }
  start = true;
  for (auto & thread : threads) {
    thread.join();
  }

  EXPECT_EQ(results, std::vector<int>(thread_count, 1));
  EXPECT_EQ(store.stats().sample_count, thread_count);
}

TEST(StoreTest, ReaderAnswersTheSameStatisticsAsTheStore)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  const std::array<std::uint64_t, 5> durations{10, 20, 30, 40, 100};
  for (std::size_t i = 0; i < durations.size(); ++i) {
    ASSERT_TRUE(store.insert(record("task-" + std::to_string(i), durations[i], i % 4)));
  }

  runtime_history::Store::Reader reader(store.path());
  const auto from_store = store.stats();
  const auto from_reader = reader.stats();

  EXPECT_EQ(from_reader.has_data, from_store.has_data);
  EXPECT_EQ(from_reader.sample_count, from_store.sample_count);
  EXPECT_EQ(from_reader.outcome_counts, from_store.outcome_counts);
  EXPECT_EQ(from_reader.p50_ms, from_store.p50_ms);
  EXPECT_EQ(from_reader.p95_ms, from_store.p95_ms);
  EXPECT_EQ(from_reader.p99_ms, from_store.p99_ms);
  EXPECT_EQ(from_reader.max_ms, from_store.max_ms);
}

TEST(StoreTest, ReaderSeesRowsCommittedAfterItOpened)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  runtime_history::Store::Reader reader(store.path());
  EXPECT_FALSE(reader.stats().has_data);

  // WAL: the reader must observe a commit made by the writer's connection,
  // otherwise statistics would freeze at whatever the file held at open time.
  ASSERT_TRUE(store.insert(record("task-late", 7)));
  EXPECT_TRUE(reader.stats().has_data);
  EXPECT_EQ(reader.stats().sample_count, 1U);
}

TEST(StoreTest, ReaderReportsWhichTaskIdsAreRecorded)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  runtime_history::Store::Reader reader(store.path());
  EXPECT_FALSE(reader.has_task("task-1"));

  ASSERT_TRUE(store.insert(record("task-1", 5)));
  EXPECT_TRUE(reader.has_task("task-1"));
  EXPECT_FALSE(reader.has_task("task-2"));
  // A different task must not be reported as taken just because one row exists.
  ASSERT_TRUE(store.insert(record("task-2", 6)));
  EXPECT_TRUE(reader.has_task("task-2"));
}

TEST(StoreTest, ReaderRejectsAPathThatDoesNotExist)
{
  TemporaryDatabase database;
  // No CREATE: a typo must fail loudly instead of reporting an empty history.
  EXPECT_THROW(runtime_history::Store::Reader(database.path()), std::runtime_error);
  EXPECT_THROW(runtime_history::Store::Reader(":memory:"), std::runtime_error);
}

TEST(StoreTest, ThrowsWhenTaskRunsSchemaIsMissing)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  sqlite3 * db{};
  ASSERT_EQ(sqlite3_open(database.path().c_str(), &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "DROP TABLE task_runs", nullptr, nullptr, nullptr), SQLITE_OK);
  sqlite3_close(db);

  EXPECT_THROW(store.get("task-1"), std::runtime_error);
  EXPECT_THROW(store.stats(), std::runtime_error);
}

runtime_history::IdempotencyRecord idempotency(
  std::string request_id = "request-1", std::string fingerprint = "fp-1",
  std::string state = "COMPLETED", std::int64_t updated_at_ns = 1000)
{
  return {std::move(request_id), std::move(fingerprint), std::move(state), 0, 0, "done",
    updated_at_ns};
}

TEST(StoreTest, PersistsIdempotencyAcrossRestart)
{
  TemporaryDatabase database;
  {
    runtime_history::Store store(database.path());
    ASSERT_TRUE(store.put_idempotency(idempotency()));
  }

  // A new Store instance models a process restart on the same database file.
  runtime_history::Store reopened(database.path());
  const auto actual = reopened.get_idempotency("request-1");

  ASSERT_TRUE(actual.has_value());
  EXPECT_EQ(actual->fingerprint, "fp-1");
  EXPECT_EQ(actual->state, "COMPLETED");
  EXPECT_EQ(actual->message, "done");
  EXPECT_EQ(actual->updated_at_ns, 1000);
  EXPECT_FALSE(reopened.get_idempotency("missing").has_value());
}

TEST(StoreTest, UpdatesSameFingerprintAndRejectsChangedFingerprint)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  ASSERT_TRUE(store.put_idempotency(idempotency("request-1", "fp-1", "ADMITTED")));

  ASSERT_TRUE(store.put_idempotency(idempotency("request-1", "fp-1", "COMPLETED")));
  EXPECT_EQ(store.get_idempotency("request-1")->state, "COMPLETED");

  // The admitted identity is immutable: a changed payload cannot overwrite it,
  // and the call must say so instead of reporting an update that never applied.
  EXPECT_FALSE(store.put_idempotency(idempotency("request-1", "fp-2", "COMPLETED")));
  EXPECT_EQ(store.get_idempotency("request-1")->fingerprint, "fp-1");
  EXPECT_EQ(
    query_text(
      database.path(),
      "SELECT count(*) FROM request_idempotency WHERE request_id='request-1'"), "1");
}

TEST(StoreTest, PersistsCorrelationIdentityAcrossReopen)
{
  TemporaryDatabase database;
  {
    runtime_history::Store store(database.path());
    ASSERT_TRUE(store.insert(record("task-1")));
  }
  // A new Store models a process restart on the same file.
  runtime_history::Store reopened(database.path());
  const auto stored = reopened.get("task-1");
  ASSERT_TRUE(stored.has_value());
  EXPECT_EQ(stored->request_id, "request-1");
  EXPECT_EQ(stored->workflow_id, "single_task");
  EXPECT_EQ(stored->goal_id, "goal-1");
}

TEST(StoreTest, AddsIdentityColumnsToADatabaseCreatedWithoutThem)
{
  TemporaryDatabase database;
  {
    sqlite3 * db{};
    ASSERT_EQ(sqlite3_open(database.path().c_str(), &db), SQLITE_OK);
    ASSERT_EQ(
      sqlite3_exec(
        db,
        "CREATE TABLE task_runs (task_id TEXT PRIMARY KEY,target_id TEXT NOT NULL,"
        "action_status INTEGER NOT NULL,outcome INTEGER NOT NULL,error_code INTEGER NOT NULL,"
        "duration_ms INTEGER NOT NULL,message TEXT NOT NULL,completed_at_ns INTEGER NOT NULL)",
        nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(
      sqlite3_exec(
        db,
        "INSERT INTO task_runs VALUES ('legacy','arm',1,0,0,5,'old',1)",
        nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);
  }

  // Opening the old file must migrate it in place and keep the existing row.
  runtime_history::Store store(database.path());
  const auto legacy = store.get("legacy");
  ASSERT_TRUE(legacy.has_value());
  EXPECT_EQ(legacy->target_id, "arm");
  EXPECT_EQ(legacy->request_id, "");
  ASSERT_TRUE(store.insert(record("task-1")));
  EXPECT_EQ(store.get("task-1")->goal_id, "goal-1");
}

namespace
{

// Only finished outcomes may be reclaimed by age; this is the set the gateway
// passes in.
const std::vector<std::string> kTerminalStates{
  "COMPLETED", "CANCELED", "SAFE_STOP", "DEVICE_FAULT", "ABORTED", "REJECTED"};

}  // namespace

TEST(StoreTest, RejectsIdempotencyWithoutIdentity)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());

  EXPECT_FALSE(store.put_idempotency(idempotency("", "fp-1")));
  EXPECT_FALSE(store.put_idempotency(idempotency("request-1", "")));
}

TEST(StoreTest, PrunesExpiredIdempotencyButKeepsRecentEntries)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(store.put_idempotency(idempotency(
        "request-" + std::to_string(i), "fp", "COMPLETED", 100 * (i + 1))));
  }

  // Horizon 250 expires request-0 (100) and request-1 (200) only.
  EXPECT_EQ(store.prune_idempotency(250, 0, kTerminalStates), 2U);
  EXPECT_FALSE(store.get_idempotency("request-0").has_value());
  EXPECT_TRUE(store.get_idempotency("request-2").has_value());

  // The keep floor protects unexpired rows, not expired ones: a horizon above
  // every timestamp reclaims the rest even with a floor of two.
  EXPECT_EQ(store.prune_idempotency(10000, 2, kTerminalStates), 3U);
  EXPECT_FALSE(store.get_idempotency("request-4").has_value());

  // A fresh row inside the horizon survives any prune.
  ASSERT_TRUE(store.put_idempotency(idempotency("fresh", "fp", "COMPLETED", 20000)));
  EXPECT_EQ(store.prune_idempotency(10000, 0, kTerminalStates), 0U);
  EXPECT_TRUE(store.get_idempotency("fresh").has_value());
}

TEST(StoreTest, PruneKeepsRowsWhoseStateIsNotReclaimable)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  ASSERT_TRUE(store.put_idempotency(idempotency("pending", "fp", "ADMITTED", 100)));
  ASSERT_TRUE(store.put_idempotency(idempotency("done", "fp", "COMPLETED", 100)));

  // Both rows are past the horizon; only the finished one may be reclaimed.
  EXPECT_EQ(store.prune_idempotency(10000, 0, kTerminalStates), 1U);
  ASSERT_TRUE(store.get_idempotency("pending").has_value());
  EXPECT_EQ(store.get_idempotency("pending")->state, "ADMITTED");
  EXPECT_FALSE(store.get_idempotency("done").has_value());
}

TEST(StoreTest, ThrowsWhenIdempotencySchemaIsMissing)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  sqlite3 * db{};
  ASSERT_EQ(sqlite3_open(database.path().c_str(), &db), SQLITE_OK);
  ASSERT_EQ(
    sqlite3_exec(db, "DROP TABLE request_idempotency", nullptr, nullptr, nullptr), SQLITE_OK);
  sqlite3_close(db);

  EXPECT_THROW(store.get_idempotency("request-1"), std::runtime_error);
  // Storage failure is reported, not silently treated as "never seen".
  EXPECT_FALSE(store.put_idempotency(idempotency()));
  EXPECT_EQ(store.prune_idempotency(10000, 0, kTerminalStates), 0U);
}

TEST(StoreTest, RejectsDatabaseThatCannotUseWal)
{
  EXPECT_THROW(runtime_history::Store(":memory:"), std::runtime_error);
}

}  // namespace

// Percentiles used to be computed over the whole table with success and failure
// mixed, so a SAFE_STOP that spent 30 s timing out moved p99 more than a fast
// completion did. The two populations are now reported separately.
TEST(StoreTest, PercentilesArePerOutcomeNotMixed)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  // Ten fast successes and two slow failures: mixing them would put both
  // percentiles in the thousands.
  for (int index = 0; index < 10; ++index) {
    ASSERT_TRUE(store.insert(record("ok-" + std::to_string(index), 10U + index, 0)));
  }
  ASSERT_TRUE(store.insert(record("stop-1", 30000, 2)));
  ASSERT_TRUE(store.insert(record("stop-2", 31000, 2)));

  const auto stats = store.stats();
  EXPECT_EQ(stats.sample_count, 12U);
  EXPECT_TRUE(stats.has_data);
  // Success population only.
  EXPECT_EQ(stats.p50_ms, 14U);
  EXPECT_LT(stats.p99_ms, 100U);
  EXPECT_LT(stats.max_ms, 100U);
  // Failure population only, reported beside it.
  EXPECT_TRUE(stats.has_failure_data);
  EXPECT_EQ(stats.failure_count, 2U);
  EXPECT_EQ(stats.failure_p50_ms, 30000U);
  EXPECT_EQ(stats.failure_max_ms, 31000U);
}

TEST(StoreTest, NoFailuresMeansNoFailurePercentiles)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  ASSERT_TRUE(store.insert(record("ok", 5, 0)));

  const auto stats = store.stats();
  EXPECT_TRUE(stats.has_data);
  EXPECT_FALSE(stats.has_failure_data);
  EXPECT_EQ(stats.failure_count, 0U);
  EXPECT_EQ(stats.failure_p50_ms, 0U);
}

// task_runs had no retention at all, so the table and the sorted percentile scan
// grew without bound.
TEST(StoreTest, PrunesTaskRunsButNeverBelowTheKeepFloor)
{
  TemporaryDatabase database;
  runtime_history::Store store(database.path());
  for (int index = 0; index < 10; ++index) {
    auto row = record("task-" + std::to_string(index), 10, 0);
    row.completed_at_ns = 1000 + index;
    ASSERT_TRUE(store.insert(row));
  }

  // Everything is older than the horizon, but the floor protects the newest 4.
  EXPECT_EQ(store.prune_task_runs(1000000, 4), 6U);
  EXPECT_EQ(query_text(database.path(), "SELECT count(*) FROM task_runs"), "4");
  EXPECT_TRUE(store.get("task-9").has_value());
  EXPECT_TRUE(store.get("task-6").has_value());
  EXPECT_FALSE(store.get("task-0").has_value());

  // A second run with nothing old enough deletes nothing.
  EXPECT_EQ(store.prune_task_runs(0, 4), 0U);
}
