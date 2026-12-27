#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

namespace runtime_history
{

// One semantic execution stage, written as a RuntimeEvent v2 JSONL line so an
// offline diagnoser can rebuild the timeline without linking this runtime.
// Callers set identity and meaning; pid/tid/host/clock/timestamp are filled in
// here so every producer agrees on them.
struct StageEvent
{
  std::string trace_id;
  std::string source_node;
  std::string stage;
  std::string event_name;
  std::string event_type;
  std::uint64_t duration_ns{0};
  std::string status{"observed"};
  std::string reason_code;
  std::string extra_json{"{}"};
};

// Stage windows are grouped by (trace_id, sequence_id), so every stage of one
// trace must carry the same sequence_id even across processes. A hash of the
// trace identity gives that with no shared allocator or interface field.
inline std::uint64_t stage_sequence_id(const std::string & trace_id)
{
  std::uint64_t hash = 14695981039346656037ULL;
  for (const char character : trace_id) {
    hash = (hash ^ static_cast<unsigned char>(character)) * 1099511628211ULL;
  }
  // Keep the value a positive JSON integer for the Python consumer.
  return hash >> 1;
}

// The offline adapter rejects a record whose extra_json is not a JSON object
// string, so quotes and backslashes must not survive raw.
inline std::string json_escape(const std::string & value)
{
  static const char * kHexDigits = "0123456789abcdef";
  std::string result;
  result.reserve(value.size());
  for (const char character : value) {
    switch (character) {
      case '"': result += "\\\""; break;
      case '\\': result += "\\\\"; break;
      case '\n': result += "\\n"; break;
      case '\r': result += "\\r"; break;
      case '\t': result += "\\t"; break;
      default:
        if (static_cast<unsigned char>(character) < 0x20U) {
          result += "\\u00";
          result += kHexDigits[(character >> 4) & 0x0F];
          result += kHexDigits[character & 0x0F];
        } else {
          result += character;
        }
    }
  }
  return result;
}

// Quote a value for embedding inside extra_json. Task and request identifiers
// arrive from the network, so an unescaped quote there would leave the offline
// parser with invalid JSON and reject the whole capture.
inline std::string json_quote(const std::string & value)
{
  return "\"" + json_escape(value) + "\"";
}

// Non-blocking event sink.
//
// The caller formats the line (so pid/tid describe the emitting thread) and
// enqueues it; a writer thread owns the descriptor. Previously emit() called
// write() on the calling thread, and the bridge calls it from its command path,
// so a slow filesystem, a full disk or an NFS mount stalled the path that has
// to keep the CAN transaction moving. The queue is bounded; a full queue drops
// and counts the drop instead of blocking the caller. Write failures increment
// write_errors() and keep the last error text, so a node can surface them in
// /diagnostics rather than lose the evidence silently.
class StageEventLog
{
public:
  // Receives one complete JSONL line. A hook replaces the file sink; tests use
  // it to stall or fail writes deterministically without depending on timing.
  using WriteHook = std::function<bool(const std::string & line, std::string & error)>;

  static constexpr std::size_t kDefaultCapacity = 1024;

  struct Stats
  {
    std::uint64_t enqueued{0};
    std::uint64_t written{0};
    std::uint64_t dropped{0};
    std::uint64_t write_errors{0};
    std::string last_error;
  };

  // An empty path (and no hook) disables the log: callers pay only one branch.
  // A non-empty path that cannot be opened stays enabled so the failure is
  // reported through stats() instead of looking like a disabled feature.
  explicit StageEventLog(
    const std::string & path, const std::size_t capacity = kDefaultCapacity)
  : StageEventLog(path, capacity, WriteHook{})
  {}

  StageEventLog(
    const std::string & path, const std::size_t capacity, WriteHook hook)
  : path_(path), capacity_(capacity == 0 ? 1 : capacity), hook_(std::move(hook))
  {
    configured_ = !path_.empty() || static_cast<bool>(hook_);
    if (!configured_) {
      return;
    }
    if (!hook_ && !path_.empty()) {
      fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
      if (fd_ < 0) {
        open_failed_ = true;
        ++write_errors_;
        last_error_ = "cannot open " + path_ + ": " + std::strerror(errno);
        return;
      }
    }
    has_worker_ = true;
    worker_ = std::thread([this]() {run();});
  }

  ~StageEventLog()
  {
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
    }
    condition_.notify_all();
    if (worker_.joinable()) {
      worker_.join();
    }
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  StageEventLog(const StageEventLog &) = delete;
  StageEventLog & operator=(const StageEventLog &) = delete;

  bool enabled() const {return configured_;}

  // Never blocks and never performs file I/O: format, enqueue, return. A full
  // queue is counted as a drop.
  void emit(const StageEvent & event)
  {
    if (!configured_) {
      return;
    }
    std::string line = format_line(event);
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_ || !has_worker_) {
        ++dropped_;
        return;
      }
      if (queue_.size() >= capacity_) {
        ++dropped_;
        return;
      }
      queue_.push_back(std::move(line));
      ++enqueued_;
    }
    condition_.notify_one();
  }

  // Waits until every event enqueued before this call has been written or
  // failed. Shutdown drains automatically; this is for a caller (or a test)
  // that needs the file complete while the process is still alive.
  void flush()
  {
    std::unique_lock<std::mutex> lock(mutex_);
    drained_.wait(lock, [this]() {return !has_worker_ || (queue_.empty() && !writing_);});
  }

  Stats stats() const
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    return Stats{enqueued_, written_, dropped_, write_errors_, last_error_};
  }

private:
  static std::string format_line(const StageEvent & event)
  {
    const auto timestamp_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
    std::string line;
    line.reserve(512);
    line += "{\"trace_id\":\"";
    line += json_escape(event.trace_id);
    line += "\",\"sequence_id\":";
    line += std::to_string(stage_sequence_id(event.trace_id));
    line += ",\"source_node\":\"";
    line += json_escape(event.source_node);
    line += "\",\"stage\":\"";
    line += json_escape(event.stage);
    line += "\",\"timestamp_ns\":";
    line += std::to_string(timestamp_ns);
    line += ",\"event_name\":\"";
    line += json_escape(event.event_name);
    line += "\",\"event_type\":\"";
    line += json_escape(event.event_type);
    line += "\",\"pid\":";
    line += std::to_string(static_cast<long long>(::getpid()));
    line += ",\"tid\":";
    line += std::to_string(static_cast<long long>(::gettid()));
    line += ",\"host_id\":\"";
    line += json_escape(host_id());
    line += "\",\"clock_id\":\"monotonic\",\"duration_ns\":";
    line += std::to_string(event.duration_ns);
    line += ",\"status\":\"";
    line += json_escape(event.status);
    line += "\",\"reason_code\":\"";
    line += json_escape(event.reason_code);
    line += "\",\"extra_json\":\"";
    line += json_escape(event.extra_json);
    line += "\"}\n";
    return line;
  }

  bool write_line(const std::string & line, std::string & error)
  {
    if (hook_) {
      return hook_(line, error);
    }
    if (fd_ < 0) {
      error = "stage event log is not open";
      return false;
    }
    // One write per line: several runtime processes append to the same file and
    // O_APPEND keeps each line intact without cross-process locking. A short or
    // failed write is a real error; it is counted, not discarded.
    const char * data = line.data();
    std::size_t remaining = line.size();
    while (remaining > 0) {
      const auto written = ::write(fd_, data, remaining);
      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        error = "write failed: " + std::string(std::strerror(errno));
        return false;
      }
      if (written == 0) {
        error = "write returned zero bytes";
        return false;
      }
      data += written;
      remaining -= static_cast<std::size_t>(written);
    }
    return true;
  }

  void run()
  {
    while (true) {
      std::string line;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [this]() {return stopping_ || !queue_.empty();});
        if (queue_.empty()) {
          if (stopping_) {
            return;
          }
          continue;
        }
        line = std::move(queue_.front());
        queue_.pop_front();
        writing_ = true;
      }
      std::string error;
      bool ok = false;
      try {
        ok = write_line(line, error);
      } catch (...) {
        ok = false;
        error = "stage event write threw";
      }
      if (!ok && error.empty()) {
        error = "stage event write failed";
      }
      {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (ok) {
          ++written_;
        } else {
          ++write_errors_;
          last_error_ = error;
        }
        writing_ = false;
      }
      drained_.notify_all();
    }
  }

  static const std::string & host_id()
  {
    static const std::string value = []() {
        char buffer[256] = {};
        if (::gethostname(buffer, sizeof(buffer) - 1) != 0) {
          return std::string("unknown");
        }
        return std::string(buffer);
      }();
    return value;
  }

  std::string path_;
  std::size_t capacity_{kDefaultCapacity};
  WriteHook hook_;
  int fd_{-1};
  bool configured_{false};
  bool open_failed_{false};
  bool has_worker_{false};
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  std::condition_variable drained_;
  std::deque<std::string> queue_;
  bool stopping_{false};
  bool writing_{false};
  std::uint64_t enqueued_{0};
  std::uint64_t written_{0};
  std::uint64_t dropped_{0};
  std::uint64_t write_errors_{0};
  std::string last_error_;
  std::thread worker_;
};

}
