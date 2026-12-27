#include "runtime_history/stage_event_log.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace
{

std::string read_file(const std::string & path)
{
  std::ifstream input(path);
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

runtime_history::StageEvent sample_event()
{
  runtime_history::StageEvent event;
  event.trace_id = "trace-1";
  event.source_node = "task_executor";
  event.stage = "action_execute_start";
  event.event_name = "action_execute_start";
  event.event_type = "action";
  event.extra_json = R"({"task_id":"task-1","command_id":7})";
  return event;
}

// The offline diagnoser parses each line as one JSON object and requires these
// keys to be present with these types; a regression here silently drops
// evidence instead of failing loudly.
TEST(StageEventLog, WritesParserReadyRuntimeEventLine)
{
  const std::string path = "/tmp/stage_event_log_test_" +
    std::to_string(::getpid()) + ".jsonl";
  std::remove(path.c_str());
  {
    runtime_history::StageEventLog log(path);
    ASSERT_TRUE(log.enabled());
    log.emit(sample_event());
    log.flush();
  }

  const std::string content = read_file(path);
  std::remove(path.c_str());
  ASSERT_FALSE(content.empty());
  EXPECT_EQ(content.back(), '\n');
  for (const char * key : {
      "\"trace_id\":\"trace-1\"", "\"sequence_id\":", "\"source_node\":\"task_executor\"",
      "\"stage\":\"action_execute_start\"", "\"timestamp_ns\":", "\"event_name\":",
      "\"event_type\":\"action\"", "\"pid\":", "\"tid\":", "\"host_id\":\"",
      "\"clock_id\":\"monotonic\"", "\"duration_ns\":0", "\"status\":\"observed\"",
      "\"reason_code\":\"\"", "\"extra_json\":\"{\\\"task_id\\\"",
    })
  {
    EXPECT_NE(content.find(key), std::string::npos) << "missing " << key;
  }
  // host_id must be resolved, never the placeholder the adapter rejects.
  EXPECT_EQ(content.find("\"host_id\":\"unknown\""), std::string::npos);
  EXPECT_EQ(content.find("\"host_id\":\"\""), std::string::npos);
}

TEST(StageEventLog, DisabledLogWritesNothing)
{
  const std::string path = "/tmp/stage_event_log_disabled_" +
    std::to_string(::getpid()) + ".jsonl";
  std::remove(path.c_str());
  runtime_history::StageEventLog log("");
  EXPECT_FALSE(log.enabled());
  runtime_history::StageEvent event;
  event.trace_id = "trace-1";
  log.emit(event);
  EXPECT_TRUE(read_file(path).empty());
}

// Both processes must agree on sequence_id for one trace, otherwise the
// diagnoser rejects the trace as inconsistent identity.
TEST(StageEventLog, SequenceIdIsStableAndIndependentOfProducer)
{
  const auto first = runtime_history::stage_sequence_id("workflow-42");
  EXPECT_EQ(first, runtime_history::stage_sequence_id("workflow-42"));
  EXPECT_GE(first, 1ULL);
  EXPECT_NE(first, runtime_history::stage_sequence_id("workflow-43"));
}

// Identifiers come from the network. A quote in one must not be able to break
// the surrounding record, or the offline adapter rejects the whole capture.
TEST(StageEventLog, EscapesHostileIdentifiersIntoOneValidLine)
{
  const std::string path = "/tmp/stage_event_log_escape_" +
    std::to_string(::getpid()) + ".jsonl";
  std::remove(path.c_str());
  {
    runtime_history::StageEventLog log(path);
    runtime_history::StageEvent event;
    event.trace_id = "trace-1";
    event.source_node = "task_executor";
    event.stage = "action_receive";
    event.event_name = "action_command_received";
    event.event_type = "action";
    event.extra_json = "{\"task_id\":" +
      runtime_history::json_quote("bad\"id\n{") + "}";
    log.emit(event);
    log.flush();
  }

  const std::string content = read_file(path);
  std::remove(path.c_str());
  // Exactly one line, so the embedded quote did not start a second record.
  EXPECT_EQ(std::count(content.begin(), content.end(), '\n'), 1);
  EXPECT_NE(content.find("\\\"id"), std::string::npos);
  EXPECT_EQ(content.find("bad\"id"), std::string::npos);
}

// Writes happen on the writer thread and preserve enqueue order. If emit ever
// starts writing on the calling thread again, this still passes only until the
// hook is made to block; the drop/no-block test below pins that property.
TEST(StageEventLog, WritesHappenOnAWorkerThreadInOrder)
{
  const std::string path = "/tmp/stage_event_log_order_" +
    std::to_string(::getpid()) + ".jsonl";
  std::remove(path.c_str());
  runtime_history::StageEventLog log(path);
  ASSERT_TRUE(log.enabled());
  for (int index = 0; index < 50; ++index) {
    runtime_history::StageEvent event = sample_event();
    event.stage = "stage_" + std::to_string(index);
    log.emit(event);
  }
  log.flush();
  const auto stats = log.stats();
  EXPECT_EQ(stats.enqueued, 50U);
  EXPECT_EQ(stats.written, 50U);
  EXPECT_EQ(stats.dropped, 0U);
  EXPECT_EQ(stats.write_errors, 0U);

  std::ifstream input(path);
  std::vector<std::string> stages;
  for (std::string line; std::getline(input, line); ) {
    const auto key = std::string("\"stage\":\"");
    const auto begin = line.find(key);
    if (begin == std::string::npos) {
      continue;
    }
    const auto value_begin = begin + key.size();
    stages.push_back(line.substr(value_begin, line.find('"', value_begin) - value_begin));
  }
  std::remove(path.c_str());
  ASSERT_EQ(stages.size(), 50U);
  for (int index = 0; index < 50; ++index) {
    EXPECT_EQ(stages[static_cast<std::size_t>(index)], "stage_" + std::to_string(index));
  }
}

// A blocked filesystem must not stall the caller: emit() returns while the
// writer is still stuck, and a bounded queue drops and counts excess events.
TEST(StageEventLog, EmitDoesNotBlockAndBoundedQueueCountsDrops)
{
  std::mutex gate_mutex;
  std::condition_variable gate;
  bool writer_entered = false;
  bool release_writer = false;
  std::mutex state_mutex;
  int written = 0;

  runtime_history::StageEventLog::WriteHook slow =
    [&](const std::string &, std::string &) {
      std::unique_lock<std::mutex> lock(gate_mutex);
      writer_entered = true;
      gate.notify_all();
      gate.wait(lock, [&]() {return release_writer;});
      const std::lock_guard<std::mutex> count_lock(state_mutex);
      ++written;
      return true;
    };
  // Capacity 2 plus the one line the writer has already dequeued.
  runtime_history::StageEventLog log("", 2, slow);
  ASSERT_TRUE(log.enabled());

  log.emit(sample_event());
  {
    std::unique_lock<std::mutex> lock(gate_mutex);
    ASSERT_TRUE(gate.wait_for(lock, std::chrono::seconds(2), [&]() {return writer_entered;}));
  }

  // The writer is blocked inside write; these emits must still return promptly
  // and only the two queue slots may be accepted (plus the one the writer
  // already dequeued).
  for (int index = 0; index < 5; ++index) {
    log.emit(sample_event());
  }
  const auto while_blocked = log.stats();
  EXPECT_EQ(while_blocked.enqueued, 3U);
  EXPECT_EQ(while_blocked.dropped, 3U);
  EXPECT_EQ(while_blocked.written, 0U);

  {
    const std::lock_guard<std::mutex> lock(gate_mutex);
    release_writer = true;
  }
  gate.notify_all();
  log.flush();
  const auto stats = log.stats();
  EXPECT_EQ(stats.enqueued, 3U);
  EXPECT_EQ(stats.written, 3U);
  EXPECT_EQ(stats.dropped, 3U);
  EXPECT_EQ(stats.write_errors, 0U);
}

// A failed write increments write_errors and keeps the reason, instead of
// discarding the record silently as the old short-write path did.
TEST(StageEventLog, WriteFailureIsCountedWithLastError)
{
  runtime_history::StageEventLog::WriteHook failing =
    [](const std::string &, std::string & error) {
      error = "disk full";
      return false;
    };
  runtime_history::StageEventLog log("", 8, failing);
  log.emit(sample_event());
  log.emit(sample_event());
  log.flush();
  const auto stats = log.stats();
  EXPECT_EQ(stats.enqueued, 2U);
  EXPECT_EQ(stats.written, 0U);
  EXPECT_EQ(stats.write_errors, 2U);
  EXPECT_EQ(stats.last_error, "disk full");
}

// An unopenable path used to make enabled() false and every emit a silent
// no-op. It stays enabled and reports the error so /diagnostics can show it.
TEST(StageEventLog, OpenFailureIsReportedNotSilentlyDisabled)
{
  const std::string path = "/tmp/stage_event_log_missing_dir_" +
    std::to_string(::getpid()) + "/events.jsonl";
  runtime_history::StageEventLog log(path);
  EXPECT_TRUE(log.enabled());
  const auto opened = log.stats();
  EXPECT_EQ(opened.write_errors, 1U);
  EXPECT_FALSE(opened.last_error.empty());
  log.emit(sample_event());
  log.flush();
  const auto stats = log.stats();
  EXPECT_EQ(stats.dropped, 1U);
  EXPECT_EQ(stats.written, 0U);
}

}  // namespace
