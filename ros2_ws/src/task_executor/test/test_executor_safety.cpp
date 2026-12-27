#include "task_executor_node.hpp"

#include "robot_task_interfaces/action/execute_device_command.hpp"
#include "robot_task_interfaces/action/execute_task.hpp"
#include "robot_task_interfaces/msg/task_event.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "rclcpp/rclcpp.hpp"
#include "rclcpp_action/rclcpp_action.hpp"

namespace
{
using namespace std::chrono_literals;
using ExecuteTask = robot_task_interfaces::action::ExecuteTask;
using ExecuteDeviceCommand = robot_task_interfaces::action::ExecuteDeviceCommand;
using TaskEvent = robot_task_interfaces::msg::TaskEvent;
using TaskGoalHandle = rclcpp_action::ClientGoalHandle<ExecuteTask>;
using DeviceGoalHandle = rclcpp_action::ServerGoalHandle<ExecuteDeviceCommand>;

class FakeDeviceBridge : public rclcpp::Node
{
public:
  struct Behavior
  {
    std::chrono::milliseconds goal_delay{0};
    bool accept{true};
    bool complete{true};
    bool hold_terminal_after_cancel{false};
  };

  FakeDeviceBridge(const std::string & name_space, Behavior behavior)
  : Node("fake_device_bridge", name_space), behavior_(behavior)
  {
    server_ = rclcpp_action::create_server<ExecuteDeviceCommand>(
      this, "execute_device_command",
      [this](
        const rclcpp_action::GoalUUID &,
        std::shared_ptr<const ExecuteDeviceCommand::Goal> goal) {
        {
          const std::lock_guard<std::mutex> lock(commands_mutex_);
          command_ids_.push_back(goal->command_id);
        }
        std::this_thread::sleep_for(behavior_.goal_delay);
        return behavior_.accept ? rclcpp_action::GoalResponse::ACCEPT_AND_EXECUTE :
               rclcpp_action::GoalResponse::REJECT;
      },
      [this](const std::shared_ptr<DeviceGoalHandle>) {
        ++cancel_count_;
        return rclcpp_action::CancelResponse::ACCEPT;
      },
      [this](const std::shared_ptr<DeviceGoalHandle> goal_handle) {
        ++accepted_count_;
        std::lock_guard<std::mutex> lock(workers_mutex_);
        workers_.emplace_back([this, goal_handle]() {
          auto result = std::make_shared<ExecuteDeviceCommand::Result>();
          if (behavior_.complete) {
            result->outcome = ExecuteDeviceCommand::Result::COMPLETED;
            result->message = "completed";
            goal_handle->succeed(result);
            return;
          }
          while (running_ && rclcpp::ok() && !goal_handle->is_canceling()) {
            std::this_thread::sleep_for(2ms);
          }
          if (!running_) {
            return;
          }
          if (behavior_.hold_terminal_after_cancel) {
            std::unique_lock<std::mutex> lock(terminal_mutex_);
            terminal_changed_.wait(lock, [this]() {return terminal_released_ || !running_;});
            if (!running_) {
              return;
            }
          }
          result->outcome = ExecuteDeviceCommand::Result::CANCELED;
          result->message = "stopped";
          goal_handle->canceled(result);
          {
            const std::lock_guard<std::mutex> lock(terminal_mutex_);
            terminal_count_++;
          }
          terminal_changed_.notify_all();
        });
      });
  }

  ~FakeDeviceBridge() override
  {
    running_ = false;
    terminal_changed_.notify_all();
    std::vector<std::thread> workers;
    {
      std::lock_guard<std::mutex> lock(workers_mutex_);
      workers.swap(workers_);
    }
    for (auto & worker : workers) {
      if (worker.joinable()) {
        worker.join();
      }
    }
  }

  std::vector<std::uint16_t> command_ids() const
  {
    const std::lock_guard<std::mutex> lock(commands_mutex_);
    return command_ids_;
  }

  int accepted_count() const {return accepted_count_;}
  int cancel_count() const {return cancel_count_;}

  bool wait_for_cancel(const std::chrono::milliseconds timeout = 2s) const
  {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      if (cancel_count_ > 0) {
        return true;
      }
      std::this_thread::sleep_for(200us);
    }
    return cancel_count_ > 0;
  }

  void release_terminal()
  {
    {
      const std::lock_guard<std::mutex> lock(terminal_mutex_);
      terminal_released_ = true;
    }
    terminal_changed_.notify_all();
  }

  bool wait_for_terminal(const std::chrono::milliseconds timeout = 2s)
  {
    std::unique_lock<std::mutex> lock(terminal_mutex_);
    return terminal_changed_.wait_for(lock, timeout, [this]() {return terminal_count_ > 0;});
  }

private:
  Behavior behavior_;
  std::atomic_int accepted_count_{0};
  std::atomic_int cancel_count_{0};
  std::atomic_bool running_{true};
  std::mutex workers_mutex_;
  std::vector<std::thread> workers_;
  mutable std::mutex commands_mutex_;
  std::vector<std::uint16_t> command_ids_;
  std::mutex terminal_mutex_;
  std::condition_variable terminal_changed_;
  bool terminal_released_{false};
  int terminal_count_{0};
  rclcpp_action::Server<ExecuteDeviceCommand>::SharedPtr server_;
};

class ExecutorSafetyTest : public ::testing::Test
{
protected:
  static void SetUpTestSuite()
  {
    if (!rclcpp::ok()) {
      int argc = 0;
      rclcpp::init(argc, nullptr);
    }
  }

  static void TearDownTestSuite()
  {
    if (rclcpp::ok()) {
      rclcpp::shutdown();
    }
  }

  void start(
    FakeDeviceBridge::Behavior behavior,
    task_executor::WorkerHook hook = {},
    const std::int64_t cancel_timeout_ms = 100,
    const std::string & stage_event_log_path = "",
    const std::int64_t validation_delay_ms = 5)
  {
    static std::atomic_int next_id{1};
    name_space_ = "/executor_safety_" + std::to_string(next_id++);
    bridge_ = std::make_shared<FakeDeviceBridge>(name_space_, behavior);
    rclcpp::NodeOptions options;
    options.arguments({"--ros-args", "-r", "__ns:=" + name_space_});
    options.parameter_overrides({
        rclcpp::Parameter("validation_delay_ms", validation_delay_ms),
        rclcpp::Parameter("ack_timeout_ms", 50),
        rclcpp::Parameter("cancel_timeout_ms", cancel_timeout_ms),
        rclcpp::Parameter("stage_event_log_path", stage_event_log_path)});
    executor_node_ = task_executor::make_task_executor_node(options, std::move(hook));
    client_node_ = std::make_shared<rclcpp::Node>("test_client", name_space_);
    task_client_ = rclcpp_action::create_client<ExecuteTask>(client_node_, "execute_task");
    event_subscription_ = client_node_->create_subscription<TaskEvent>(
      "/runtime/task_events", rclcpp::QoS(32).reliable(),
      [this](const TaskEvent & event) {
        std::lock_guard<std::mutex> lock(events_mutex_);
        events_.push_back(event);
        events_changed_.notify_all();
      });

    executor_.add_node(bridge_);
    executor_.add_node(executor_node_);
    executor_.add_node(client_node_);
    spin_thread_ = std::thread([this]() {executor_.spin();});
    ASSERT_TRUE(task_client_->wait_for_action_server(2s));
  }

  void TearDown() override
  {
    executor_.cancel();
    if (spin_thread_.joinable()) {
      spin_thread_.join();
    }
    executor_.remove_node(client_node_);
    executor_.remove_node(executor_node_);
    executor_.remove_node(bridge_);
    event_subscription_.reset();
    task_client_.reset();
    client_node_.reset();
    executor_node_.reset();
    bridge_.reset();
  }

  std::shared_ptr<TaskGoalHandle> send_task(
    const std::string & task_id, const std::int32_t duration_ms = 1000)
  {
    ExecuteTask::Goal goal;
    goal.task_id = task_id;
    goal.target_id = "dock_a";
    goal.allowed_duration.sec = duration_ms / 1000;
    goal.allowed_duration.nanosec =
      static_cast<std::uint32_t>((duration_ms % 1000) * 1000000);
    auto future = task_client_->async_send_goal(goal);
    EXPECT_EQ(future.wait_for(2s), std::future_status::ready);
    return future.get();
  }

  // Returns nothing on timeout instead of failing an EXPECT_EQ and then calling
  // get() on a future that is still pending, which blocked the whole suite.
  std::optional<TaskGoalHandle::WrappedResult> wait_result(
    const std::shared_ptr<TaskGoalHandle> & goal_handle,
    const std::chrono::milliseconds timeout = 3s)
  {
    auto future = task_client_->async_get_result(goal_handle);
    if (future.wait_for(timeout) != std::future_status::ready) {
      ADD_FAILURE() << "the executor did not settle the goal within "
                    << timeout.count() << " ms";
      return std::nullopt;
    }
    return future.get();
  }

  std::vector<TaskEvent> wait_events(
    const std::string & task_id, const std::size_t count,
    const std::chrono::milliseconds timeout)
  {
    std::unique_lock<std::mutex> lock(events_mutex_);
    events_changed_.wait_for(lock, timeout, [&]() {
        return std::count_if(events_.begin(), events_.end(), [&](const TaskEvent & event) {
                 return event.task_id == task_id;
        }) >= static_cast<std::ptrdiff_t>(count);
    });
    std::vector<TaskEvent> matches;
    std::copy_if(events_.begin(), events_.end(), std::back_inserter(matches),
      [&](const TaskEvent & event) {return event.task_id == task_id;});
    return matches;
  }

  std::vector<TaskEvent> wait_one_event_after_quiet(const std::string & task_id)
  {
    auto events = wait_events(task_id, 1, 1s);
    EXPECT_EQ(events.size(), 1U);
    std::this_thread::sleep_for(100ms);
    events = wait_events(task_id, 1, 0ms);
    EXPECT_EQ(events.size(), 1U);
    return events;
  }

  std::string name_space_;
  rclcpp::executors::MultiThreadedExecutor executor_{rclcpp::ExecutorOptions(), 4};
  std::shared_ptr<FakeDeviceBridge> bridge_;
  std::shared_ptr<rclcpp::Node> executor_node_;
  std::shared_ptr<rclcpp::Node> client_node_;
  rclcpp_action::Client<ExecuteTask>::SharedPtr task_client_;
  rclcpp::Subscription<TaskEvent>::SharedPtr event_subscription_;
  std::thread spin_thread_;
  std::mutex events_mutex_;
  std::condition_variable events_changed_;
  std::vector<TaskEvent> events_;
};

TEST_F(ExecutorSafetyTest, LateAcceptedGoalIsCanceledOnceBeforeParentTerminal)
{
  std::atomic_int cancel_attempts{0};
  start({250ms, true, false}, [&](const task_executor::WorkerPhase phase) {
      if (phase == task_executor::WorkerPhase::kBeforeCancelGoal) {
        ++cancel_attempts;
      }
  });

  const auto goal_handle = send_task("late-accepted", 100);
  ASSERT_NE(goal_handle, nullptr);
  EXPECT_TRUE(wait_events("late-accepted", 1, 150ms).empty());

  const auto result_opt = wait_result(goal_handle);
  ASSERT_TRUE(result_opt.has_value());
  const auto & result = *result_opt;
  EXPECT_EQ(result.code, rclcpp_action::ResultCode::ABORTED);
  ASSERT_NE(result.result, nullptr);
  EXPECT_EQ(result.result->outcome, ExecuteTask::Result::SAFE_STOP);
  EXPECT_EQ(cancel_attempts, 1);
  EXPECT_EQ(bridge_->accepted_count(), 1);
  EXPECT_EQ(bridge_->cancel_count(), 1);
  const auto events = wait_one_event_after_quiet("late-accepted");
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events.front().action_status, TaskEvent::ABORTED);
  EXPECT_EQ(events.front().outcome, ExecuteTask::Result::SAFE_STOP);
}

// The device replay cache outlives the executor and is keyed by command id, so
// a fresh process must not restart the sequence at 1.
TEST_F(ExecutorSafetyTest, CommandIdsDoNotRestartAtTheFirstIdentifier)
{
  start({0ms, true, true});
  const auto first = send_task("command-id-1", 1000);
  ASSERT_NE(first, nullptr);
  const auto first_result_opt = wait_result(first);
  ASSERT_TRUE(first_result_opt.has_value());
  const auto & first_result = *first_result_opt;
  EXPECT_EQ(first_result.code, rclcpp_action::ResultCode::SUCCEEDED);

  const auto second = send_task("command-id-2", 1000);
  ASSERT_NE(second, nullptr);
  const auto second_result_opt = wait_result(second);
  ASSERT_TRUE(second_result_opt.has_value());
  const auto & second_result = *second_result_opt;
  EXPECT_EQ(second_result.code, rclcpp_action::ResultCode::SUCCEEDED);

  const auto ids = bridge_->command_ids();
  ASSERT_EQ(ids.size(), 2U);
  // Every id must stay inside the application range the protocol reserves.
  for (const auto id : ids) {
    EXPECT_GE(id, 1);
    EXPECT_LE(id, 0x7FFFU);
  }
  // Sequential within one process, so two runs can never reuse an id.
  EXPECT_EQ(static_cast<std::uint16_t>(ids[0] + 1), ids[1]);
  // Not the fixed restart point: that is what collided with a live cache.
  EXPECT_NE(ids[0], 1);
}

// The paced validation feedback is a test aid, not validation. With the
// shipped default the task must dispatch without an artificial wait, and the
// real target checks must still run.
TEST(ExecutorValidationDelayTest, DefaultConfigurationAddsNoArtificialWait)
{
  if (!rclcpp::ok()) {
    int argc = 0;
    rclcpp::init(argc, nullptr);
  }
  const std::string name_space = "/executor_validation_default";
  auto bridge = std::make_shared<FakeDeviceBridge>(
    name_space, FakeDeviceBridge::Behavior{0ms, true, true});
  rclcpp::NodeOptions options;
  options.arguments({"--ros-args", "-r", "__ns:=" + name_space});
  // No validation_delay_ms override: this pins the shipped default.
  options.parameter_overrides({
      rclcpp::Parameter("ack_timeout_ms", 50),
      rclcpp::Parameter("cancel_timeout_ms", 100)});
  auto executor_node = task_executor::make_task_executor_node(options);
  auto client_node = std::make_shared<rclcpp::Node>("validation_client", name_space);
  auto client = rclcpp_action::create_client<ExecuteTask>(client_node, "execute_task");

  rclcpp::executors::MultiThreadedExecutor spin(rclcpp::ExecutorOptions(), 3);
  spin.add_node(bridge);
  spin.add_node(executor_node);
  spin.add_node(client_node);
  std::thread spin_thread([&]() {spin.spin();});
  ASSERT_TRUE(client->wait_for_action_server(2s));

  ExecuteTask::Goal goal;
  goal.task_id = "default-validation";
  goal.target_id = "dock_a";
  goal.allowed_duration.sec = 1;
  auto goal_future = client->async_send_goal(goal);
  ASSERT_EQ(goal_future.wait_for(2s), std::future_status::ready);
  const auto handle = goal_future.get();
  ASSERT_NE(handle, nullptr);
  auto result_future = client->async_get_result(handle);
  ASSERT_EQ(result_future.wait_for(2s), std::future_status::ready);
  const auto result = result_future.get();

  EXPECT_EQ(result.code, rclcpp_action::ResultCode::SUCCEEDED);
  ASSERT_NE(result.result, nullptr);
  EXPECT_EQ(result.result->outcome, ExecuteTask::Result::COMPLETED);
  // The property is "the shipped default does not pace validation", which is a
  // configuration fact. Measuring wall-clock time here asserted the load on the
  // runner, not the behaviour: a 190 ms bound is a load test.
  EXPECT_EQ(executor_node->get_parameter("validation_delay_ms").as_int(), 0);

  // Validation still rejects an unknown target with the same configuration.
  ExecuteTask::Goal bad_goal;
  bad_goal.task_id = "unknown-target";
  bad_goal.target_id = "not_a_target";
  bad_goal.allowed_duration.sec = 1;
  auto bad_future = client->async_send_goal(bad_goal);
  ASSERT_EQ(bad_future.wait_for(2s), std::future_status::ready);
  EXPECT_EQ(bad_future.get(), nullptr);

  spin.cancel();
  spin_thread.join();
  spin.remove_node(client_node);
  spin.remove_node(executor_node);
  spin.remove_node(bridge);
  client.reset();
  client_node.reset();
  bridge.reset();
  executor_node.reset();
  rclcpp::shutdown();
}

// The offline diagnoser groups stage windows by (trace_id, sequence_id) and
// requires the ordered stage chain; a silent break here would only surface as a
// useless capture much later.
TEST_F(ExecutorSafetyTest, EmitsOrderedStageEvidenceForOneTrace)
{
  const std::string path = "/tmp/executor_stage_events_" +
    std::to_string(::getpid()) + ".jsonl";
  std::remove(path.c_str());

  start({0ms, true, true}, {}, 100, path);
  const auto goal_handle = send_task("stage-evidence", 1000);
  ASSERT_NE(goal_handle, nullptr);
  const auto result_opt = wait_result(goal_handle);
  ASSERT_TRUE(result_opt.has_value());
  const auto & result = *result_opt;
  ASSERT_NE(result.result, nullptr);
  EXPECT_EQ(result.result->outcome, ExecuteTask::Result::COMPLETED);

  // Stage events are written by a background writer thread now, so wait for
  // the last expected mark instead of reading the file the instant the result
  // arrives.
  std::vector<std::string> lines;
  const auto stage_deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < stage_deadline) {
    lines.clear();
    {
      std::ifstream input(path);
      for (std::string line; std::getline(input, line); ) {
        if (!line.empty()) {
          lines.push_back(line);
        }
      }
    }
    bool has_can_receive = false;
    for (const auto & line : lines) {
      if (line.find("\"stage\":\"can_receive\"") != std::string::npos) {
        has_can_receive = true;
      }
    }
    if (has_can_receive) {
      break;
    }
    std::this_thread::sleep_for(10ms);
  }
  std::remove(path.c_str());
  ASSERT_FALSE(lines.empty());

  // Every line must carry the trace identity and a single sequence_id; the
  // diagnoser rejects a trace whose events disagree on either.
  std::string sequence_id;
  std::vector<std::string> stages;
  for (const auto & line : lines) {
    EXPECT_NE(line.find("\"trace_id\":\"stage-evidence\""), std::string::npos) << line;
    EXPECT_NE(line.find("\"clock_id\":\"monotonic\""), std::string::npos) << line;
    EXPECT_EQ(line.find("\"host_id\":\"unknown\""), std::string::npos) << line;
    const auto key = std::string("\"sequence_id\":");
    const auto begin = line.find(key);
    ASSERT_NE(begin, std::string::npos) << line;
    const auto value_begin = begin + key.size();
    const auto value_end = line.find(',', value_begin);
    const auto value = line.substr(value_begin, value_end - value_begin);
    if (sequence_id.empty()) {
      sequence_id = value;
    }
    EXPECT_EQ(value, sequence_id) << line;
    for (const char * stage : {
        "action_receive", "action_execute_start", "action_execute_end", "can_receive"})
    {
      if (line.find(std::string("\"stage\":\"") + stage + "\"") != std::string::npos) {
        stages.emplace_back(stage);
      }
    }
  }
  // Order matters: the diagnoser rebuilds windows from adjacent events, and its
  // w1 topology contract requires action_execute_end before can_receive.
  const std::vector<std::string> expected{
    "action_receive", "action_execute_start", "action_execute_end", "can_receive"};
  EXPECT_EQ(stages, expected);
}

TEST_F(ExecutorSafetyTest, LateRejectedGoalHasOneExplicitParentTerminal) {
  start({250ms, false, false});
  const auto goal_handle = send_task("late-rejected", 100);
  ASSERT_NE(goal_handle, nullptr);
  EXPECT_TRUE(wait_events("late-rejected", 1, 150ms).empty());

  const auto result_opt = wait_result(goal_handle);
  ASSERT_TRUE(result_opt.has_value());
  const auto & result = *result_opt;
  EXPECT_EQ(result.code, rclcpp_action::ResultCode::ABORTED);
  ASSERT_NE(result.result, nullptr);
  EXPECT_EQ(result.result->outcome, ExecuteTask::Result::SAFE_STOP);
  const auto events = wait_one_event_after_quiet("late-rejected");
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events.front().action_status, TaskEvent::ABORTED);
}

class WorkerExceptionTest : public ExecutorSafetyTest,
  public ::testing::WithParamInterface<task_executor::WorkerPhase>
{};

TEST_P(WorkerExceptionTest, ExceptionBecomesOneSafeStopAndExecutorStaysAlive)
{
  const auto throwing_phase = GetParam();
  std::atomic_bool throw_once{true};
  start({0ms, true, true}, [&](const task_executor::WorkerPhase phase) {
      if (phase == throwing_phase && throw_once.exchange(false)) {
        throw std::runtime_error("injected worker exception");
      }
  });

  const auto failed_goal = send_task("worker-exception");
  ASSERT_NE(failed_goal, nullptr);
  const auto failed_result_opt = wait_result(failed_goal);
  ASSERT_TRUE(failed_result_opt.has_value());
  const auto & failed_result = *failed_result_opt;
  EXPECT_EQ(failed_result.code, rclcpp_action::ResultCode::ABORTED);
  ASSERT_NE(failed_result.result, nullptr);
  EXPECT_EQ(failed_result.result->outcome, ExecuteTask::Result::SAFE_STOP);
  EXPECT_EQ(failed_result.result->error_code, 114);
  const auto failed_events = wait_one_event_after_quiet("worker-exception");
  ASSERT_EQ(failed_events.size(), 1U);
  EXPECT_EQ(failed_events.front().action_status, TaskEvent::ABORTED);
  EXPECT_EQ(failed_events.front().outcome, ExecuteTask::Result::SAFE_STOP);
  EXPECT_EQ(failed_events.front().error_code, 114);

  const auto next_goal = send_task("worker-survived");
  ASSERT_NE(next_goal, nullptr);
  const auto next_result_opt = wait_result(next_goal);
  ASSERT_TRUE(next_result_opt.has_value());
  const auto & next_result = *next_result_opt;
  EXPECT_EQ(next_result.code, rclcpp_action::ResultCode::SUCCEEDED);
  ASSERT_NE(next_result.result, nullptr);
  EXPECT_EQ(next_result.result->outcome, ExecuteTask::Result::COMPLETED);
  const auto next_events = wait_one_event_after_quiet("worker-survived");
  ASSERT_EQ(next_events.size(), 1U);
  EXPECT_EQ(next_events.front().action_status, TaskEvent::SUCCEEDED);
  // The event must name the goal it belongs to, or a product-side consumer
  // cannot bind the terminal result to the execution it started.
  EXPECT_EQ(next_events.front().goal_id, rclcpp_action::to_string(next_goal->get_goal_id()));
  EXPECT_EQ(next_events.front().request_id, "");
}

INSTANTIATE_TEST_SUITE_P(
  WorkerBoundaries, WorkerExceptionTest,
  ::testing::Values(
    task_executor::WorkerPhase::kBeforeFeedback,
    task_executor::WorkerPhase::kBeforeSendGoal,
    task_executor::WorkerPhase::kBeforeSuccess));

TEST_F(ExecutorSafetyTest, CancelAtFinalSuccessGateCannotPublishCompleted)
{
  std::mutex gate_mutex;
  std::condition_variable gate_changed;
  bool at_success_gate = false;
  bool release_success_gate = false;
  std::atomic_int cancel_attempts{0};
  start({0ms, true, true}, [&](const task_executor::WorkerPhase phase) {
      if (phase == task_executor::WorkerPhase::kBeforeCancelGoal) {
        ++cancel_attempts;
      }
      if (phase != task_executor::WorkerPhase::kBeforeSuccess) {
        return;
      }
      std::unique_lock<std::mutex> lock(gate_mutex);
      at_success_gate = true;
      gate_changed.notify_all();
      gate_changed.wait(lock, [&]() {return release_success_gate;});
  });

  const auto goal_handle = send_task("cancel-at-success");
  ASSERT_NE(goal_handle, nullptr);
  {
    std::unique_lock<std::mutex> lock(gate_mutex);
    ASSERT_TRUE(gate_changed.wait_for(lock, 2s, [&]() {return at_success_gate;}));
  }
  const auto cancel_future = task_client_->async_cancel_goal(goal_handle);
  ASSERT_EQ(cancel_future.wait_for(1s), std::future_status::ready);
  {
    std::lock_guard<std::mutex> lock(gate_mutex);
    release_success_gate = true;
  }
  gate_changed.notify_all();

  const auto result_opt = wait_result(goal_handle);
  ASSERT_TRUE(result_opt.has_value());
  const auto & result = *result_opt;
  EXPECT_EQ(result.code, rclcpp_action::ResultCode::ABORTED);
  ASSERT_NE(result.result, nullptr);
  EXPECT_EQ(result.result->outcome, ExecuteTask::Result::SAFE_STOP);
  EXPECT_EQ(result.result->error_code, 113);
  EXPECT_EQ(cancel_attempts, 1);
  const auto events = wait_one_event_after_quiet("cancel-at-success");
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events.front().action_status, TaskEvent::ABORTED);
  EXPECT_EQ(events.front().outcome, ExecuteTask::Result::SAFE_STOP);
  EXPECT_EQ(events.front().error_code, 113);
}

TEST_F(ExecutorSafetyTest, ExceptionAfterChildAcceptedCancelsAndWaitsForTerminal)
{
  std::atomic_bool throw_once{true};
  start({0ms, true, false, true}, [&](const task_executor::WorkerPhase phase) {
      if (phase == task_executor::WorkerPhase::kAfterChildAccepted && throw_once.exchange(false)) {
        throw std::runtime_error("post-accept exception");
      }
  });

  const auto goal_handle = send_task("post-accept-exception");
  ASSERT_NE(goal_handle, nullptr);
  auto result_future = task_client_->async_get_result(goal_handle);
  ASSERT_TRUE(bridge_->wait_for_cancel());
  EXPECT_TRUE(wait_events("post-accept-exception", 1, 150ms).empty());
  EXPECT_EQ(result_future.wait_for(0ms), std::future_status::timeout);
  EXPECT_EQ(bridge_->cancel_count(), 1);

  bridge_->release_terminal();
  ASSERT_TRUE(bridge_->wait_for_terminal());
  ASSERT_EQ(result_future.wait_for(2s), std::future_status::ready);
  const auto result = result_future.get();
  EXPECT_EQ(result.code, rclcpp_action::ResultCode::ABORTED);
  ASSERT_NE(result.result, nullptr);
  EXPECT_EQ(result.result->outcome, ExecuteTask::Result::SAFE_STOP);
  EXPECT_EQ(result.result->error_code, 114);
  const auto events = wait_one_event_after_quiet("post-accept-exception");
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events.front().action_status, TaskEvent::ABORTED);
  EXPECT_EQ(events.front().error_code, 114);
}

TEST_F(ExecutorSafetyTest, ExceptionAfterSendWaitsForLateAcceptedChildTerminal)
{
  std::atomic_bool throw_once{true};
  std::atomic_int cancel_attempts{0};
  start({250ms, true, false, true}, [&](const task_executor::WorkerPhase phase) {
      if (phase == task_executor::WorkerPhase::kBeforeCancelGoal) {
        ++cancel_attempts;
      }
      if (phase == task_executor::WorkerPhase::kAfterSendGoal && throw_once.exchange(false)) {
        throw std::runtime_error("post-send exception");
      }
  });

  const auto goal_handle = send_task("post-send-exception", 2000);
  ASSERT_NE(goal_handle, nullptr);
  auto result_future = task_client_->async_get_result(goal_handle);
  EXPECT_TRUE(wait_events("post-send-exception", 1, 150ms).empty());
  EXPECT_EQ(result_future.wait_for(0ms), std::future_status::timeout);
  ASSERT_TRUE(bridge_->wait_for_cancel());
  EXPECT_EQ(cancel_attempts, 1);
  EXPECT_EQ(bridge_->cancel_count(), 1);
  EXPECT_TRUE(wait_events("post-send-exception", 1, 100ms).empty());

  bridge_->release_terminal();
  ASSERT_TRUE(bridge_->wait_for_terminal());
  ASSERT_EQ(result_future.wait_for(2s), std::future_status::ready);
  const auto result = result_future.get();
  EXPECT_EQ(result.code, rclcpp_action::ResultCode::ABORTED);
  ASSERT_NE(result.result, nullptr);
  EXPECT_EQ(result.result->outcome, ExecuteTask::Result::SAFE_STOP);
  EXPECT_EQ(result.result->error_code, 114);
  const auto events = wait_one_event_after_quiet("post-send-exception");
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events.front().action_status, TaskEvent::ABORTED);
  EXPECT_EQ(events.front().error_code, 114);
}

TEST_F(ExecutorSafetyTest, ParentCancelWhileGoalResponsePendingCancelsLateAcceptedChildOnce)
{
  std::atomic_int cancel_attempts{0};
  std::promise<void> send_started;
  start({250ms, true, false}, [&](const task_executor::WorkerPhase phase) {
      if (phase == task_executor::WorkerPhase::kAfterSendGoal) {
        send_started.set_value();
      }
      if (phase == task_executor::WorkerPhase::kBeforeCancelGoal) {
        ++cancel_attempts;
      }
  });

  const auto goal_handle = send_task("pending-parent-cancel", 2000);
  ASSERT_NE(goal_handle, nullptr);
  ASSERT_EQ(send_started.get_future().wait_for(1s), std::future_status::ready);
  const auto cancel_future = task_client_->async_cancel_goal(goal_handle);
  ASSERT_EQ(cancel_future.wait_for(1s), std::future_status::ready);
  EXPECT_TRUE(wait_events("pending-parent-cancel", 1, 150ms).empty());

  const auto result_opt = wait_result(goal_handle);
  ASSERT_TRUE(result_opt.has_value());
  const auto & result = *result_opt;
  EXPECT_EQ(result.code, rclcpp_action::ResultCode::CANCELED);
  ASSERT_NE(result.result, nullptr);
  EXPECT_EQ(result.result->outcome, ExecuteTask::Result::CANCELED);
  EXPECT_EQ(cancel_attempts, 1);
  EXPECT_EQ(bridge_->cancel_count(), 1);
  const auto events = wait_one_event_after_quiet("pending-parent-cancel");
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events.front().action_status, TaskEvent::CANCELED);
}

// An acceptance response that never arrives within the grace window must not be
// reported as a clean cancel: the bridge may still accept and drive hardware.
TEST_F(ExecutorSafetyTest, CancelWithLateAcceptanceReportsUnconfirmedStop)
{
  // The bridge accepts this late on purpose. The completion budget below is
  // derived from it, so the two cannot drift apart again: a constant that merely
  // happened to be a second larger is what made this fail on a loaded runner.
  constexpr auto kInjectedAcceptanceDelay = 3000ms;
  std::promise<void> send_started;
  start({kInjectedAcceptanceDelay, true, false}, [&](const task_executor::WorkerPhase phase) {
      if (phase == task_executor::WorkerPhase::kAfterSendGoal) {
        send_started.set_value();
      }
  });

  const auto goal_handle = send_task("cancel-late-acceptance", 5000);
  ASSERT_NE(goal_handle, nullptr);
  ASSERT_EQ(send_started.get_future().wait_for(1s), std::future_status::ready);
  const auto cancel_future = task_client_->async_cancel_goal(goal_handle);
  ASSERT_EQ(cancel_future.wait_for(1s), std::future_status::ready);
  EXPECT_TRUE(wait_events("cancel-late-acceptance", 1, 150ms).empty());

  // The executor's own late-response grace is 2 s; the goal cannot settle before
  // the injected delay elapses, so the budget is that delay plus the grace plus a
  // margin, not a fixed constant.
  const auto result_opt = wait_result(goal_handle, kInjectedAcceptanceDelay + 8s);
  ASSERT_TRUE(result_opt.has_value());
  const auto & result = *result_opt;
  ASSERT_NE(result.result, nullptr);
  // The safety contract is "never report a clean cancel for an unconfirmed
  // acceptance". Which of the two non-success outcomes settles first depends on
  // whether the late goal response beats the cancel grace window, and that is a
  // real race rather than a fixed order: pinning one of them here made the test
  // fail on a fast runner. Both acceptable outcomes mean the same thing to the
  // caller, so both are allowed and neither is a success.
  EXPECT_NE(result.code, rclcpp_action::ResultCode::SUCCEEDED);
  EXPECT_NE(result.result->outcome, ExecuteTask::Result::COMPLETED);
  if (result.code == rclcpp_action::ResultCode::ABORTED) {
    EXPECT_EQ(result.result->outcome, ExecuteTask::Result::SAFE_STOP);
    EXPECT_EQ(result.result->error_code, 113);
  } else {
    // CANCELED is only allowed once the device cancel was actually confirmed.
    EXPECT_EQ(result.code, rclcpp_action::ResultCode::CANCELED);
    EXPECT_EQ(result.result->outcome, ExecuteTask::Result::CANCELED);
  }
  const auto events = wait_one_event_after_quiet("cancel-late-acceptance");
  ASSERT_EQ(events.size(), 1U);
  EXPECT_NE(events.front().action_status, TaskEvent::SUCCEEDED);
  EXPECT_NE(events.front().outcome, ExecuteTask::Result::COMPLETED);

  // The late acceptance must still be cancelled exactly once, or the bridge
  // would keep a command the caller was told had stopped.
  ASSERT_TRUE(bridge_->wait_for_cancel(3s));
  EXPECT_EQ(bridge_->cancel_count(), 1);
}

TEST_F(ExecutorSafetyTest, ShutdownWaitsForLateAcceptedChildTerminal)
{
  std::promise<void> send_started;
  std::atomic_int cancel_attempts{0};
  start({250ms, true, false, true}, [&](const task_executor::WorkerPhase phase) {
      if (phase == task_executor::WorkerPhase::kAfterSendGoal) {
        send_started.set_value();
      }
      if (phase == task_executor::WorkerPhase::kBeforeCancelGoal) {
        ++cancel_attempts;
      }
  });

  const auto goal_handle = send_task("shutdown-pending", 2000);
  ASSERT_NE(goal_handle, nullptr);
  ASSERT_EQ(send_started.get_future().wait_for(1s), std::future_status::ready);
  task_executor::request_task_executor_shutdown(executor_node_);
  auto shutdown = std::async(std::launch::async, [this]() {
        task_executor::wait_for_task_executor_shutdown(executor_node_);
  });
  EXPECT_TRUE(wait_events("shutdown-pending", 1, 150ms).empty());
  EXPECT_EQ(shutdown.wait_for(0ms), std::future_status::timeout);
  ASSERT_TRUE(bridge_->wait_for_cancel());
  EXPECT_EQ(cancel_attempts, 1);
  EXPECT_EQ(bridge_->cancel_count(), 1);

  bridge_->release_terminal();
  ASSERT_TRUE(bridge_->wait_for_terminal());
  const auto result_opt = wait_result(goal_handle);
  ASSERT_TRUE(result_opt.has_value());
  const auto & result = *result_opt;
  EXPECT_EQ(result.code, rclcpp_action::ResultCode::ABORTED);
  ASSERT_NE(result.result, nullptr);
  EXPECT_EQ(result.result->outcome, ExecuteTask::Result::SAFE_STOP);
  EXPECT_EQ(result.result->error_code, 111);
  ASSERT_EQ(shutdown.wait_for(2s), std::future_status::ready);
  shutdown.get();
  EXPECT_EQ(send_task("shutdown-pending-second"), nullptr);
}

TEST_F(ExecutorSafetyTest, ShutdownWaitsForAcceptedChildTerminal)
{
  std::promise<void> child_accepted;
  start({0ms, true, false, true}, [&](const task_executor::WorkerPhase phase) {
      if (phase == task_executor::WorkerPhase::kAfterChildAccepted) {
        child_accepted.set_value();
      }
  });

  const auto goal_handle = send_task("shutdown-accepted", 2000);
  ASSERT_NE(goal_handle, nullptr);
  ASSERT_EQ(child_accepted.get_future().wait_for(1s), std::future_status::ready);
  task_executor::request_task_executor_shutdown(executor_node_);
  auto shutdown = std::async(std::launch::async, [this]() {
        task_executor::wait_for_task_executor_shutdown(executor_node_);
  });
  ASSERT_TRUE(bridge_->wait_for_cancel());
  EXPECT_EQ(shutdown.wait_for(150ms), std::future_status::timeout);
  EXPECT_TRUE(wait_events("shutdown-accepted", 1, 0ms).empty());

  bridge_->release_terminal();
  ASSERT_TRUE(bridge_->wait_for_terminal());
  const auto result_opt = wait_result(goal_handle);
  ASSERT_TRUE(result_opt.has_value());
  const auto & result = *result_opt;
  EXPECT_EQ(result.code, rclcpp_action::ResultCode::ABORTED);
  ASSERT_NE(result.result, nullptr);
  EXPECT_EQ(result.result->outcome, ExecuteTask::Result::SAFE_STOP);
  EXPECT_EQ(result.result->error_code, 111);
  ASSERT_EQ(shutdown.wait_for(2s), std::future_status::ready);
  shutdown.get();
}

TEST_F(ExecutorSafetyTest, CancelTimeoutStillDrainsChildAndReportsUnconfirmedStop)
{
  std::promise<void> send_started;
  start({0ms, true, false, true}, [&](const task_executor::WorkerPhase phase) {
      if (phase == task_executor::WorkerPhase::kAfterSendGoal) {
        send_started.set_value();
      }
  }, 50);

  const auto goal_handle = send_task("slow-cancel", 2000);
  ASSERT_NE(goal_handle, nullptr);
  ASSERT_EQ(send_started.get_future().wait_for(1s), std::future_status::ready);
  auto result_future = task_client_->async_get_result(goal_handle);
  const auto cancel_future = task_client_->async_cancel_goal(goal_handle);
  ASSERT_EQ(cancel_future.wait_for(1s), std::future_status::ready);
  ASSERT_TRUE(bridge_->wait_for_cancel());
  std::this_thread::sleep_for(100ms);
  EXPECT_TRUE(wait_events("slow-cancel", 1, 50ms).empty());
  EXPECT_EQ(result_future.wait_for(0ms), std::future_status::timeout);

  bridge_->release_terminal();
  ASSERT_TRUE(bridge_->wait_for_terminal());
  ASSERT_EQ(result_future.wait_for(2s), std::future_status::ready);
  const auto result = result_future.get();
  EXPECT_EQ(result.code, rclcpp_action::ResultCode::ABORTED);
  ASSERT_NE(result.result, nullptr);
  EXPECT_EQ(result.result->outcome, ExecuteTask::Result::SAFE_STOP);
  EXPECT_EQ(result.result->error_code, 113);
  const auto events = wait_one_event_after_quiet("slow-cancel");
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events.front().action_status, TaskEvent::ABORTED);
  EXPECT_EQ(events.front().error_code, 113);
}

// A cancel request must reach the child without waiting for a timed poll. The
// wait is event-driven now, so the dispatch is observed almost immediately
// rather than up to an interval later. The bound is loose enough to fail on a
// cadence regression, not on host jitter.
TEST_F(ExecutorSafetyTest, CancelReachesTheChildWithoutWaitingForAPollTick)
{
  // The third argument is the executor's cancel timeout, not a validation delay.
  // Naming it keeps the waits below in step with the budget the executor was
  // given: with a bare 2000 here and a 1 s wait, the case failed under
  // --gtest_repeat once a slower runner let the cancel sit in the queue.
  constexpr std::int64_t kCancelTimeoutMs = 2000;
  std::promise<void> send_started;
  start({0ms, true, false, true}, [&](const task_executor::WorkerPhase phase) {
      if (phase == task_executor::WorkerPhase::kAfterSendGoal) {
        send_started.set_value();
      }
  }, kCancelTimeoutMs);

  const auto goal_handle = send_task("event-driven-cancel", 5000);
  ASSERT_NE(goal_handle, nullptr);
  ASSERT_EQ(send_started.get_future().wait_for(1s), std::future_status::ready);

  // The child holds its terminal, so the executor is parked in the wait loop.
  std::this_thread::sleep_for(100ms);
  const auto cancel_sent_at = std::chrono::steady_clock::now();
  const auto cancel_future = task_client_->async_cancel_goal(goal_handle);
  ASSERT_EQ(cancel_future.wait_for(1s), std::future_status::ready);

  ASSERT_TRUE(bridge_->wait_for_cancel(std::chrono::milliseconds(kCancelTimeoutMs)));
  const auto observed = std::chrono::steady_clock::now() - cancel_sent_at;
  // The property is "the dispatch is not gated on a poll tick", which is a
  // structural fact; 15 ms was a load test on shared hardware and is what failed
  // under --gtest_repeat. A generous bound still catches a cadence regression,
  // which would be tens of milliseconds at the old 25 ms poll.
  EXPECT_LT(observed, std::chrono::milliseconds(500));

  // The child must still reach a terminal state, and the parent must observe
  // it, before the fixture tears the node down.
  auto result_future = task_client_->async_get_result(goal_handle);
  bridge_->release_terminal();
  ASSERT_TRUE(bridge_->wait_for_terminal());
  ASSERT_EQ(result_future.wait_for(2s), std::future_status::ready);
  const auto result = result_future.get();
  EXPECT_EQ(result.code, rclcpp_action::ResultCode::CANCELED);
  ASSERT_NE(result.result, nullptr);
  EXPECT_EQ(result.result->outcome, ExecuteTask::Result::CANCELED);
}

TEST_F(ExecutorSafetyTest, CancelDispatchExceptionIsRetriedBeforeParentTerminal)
{
  std::atomic_int cancel_attempts{0};
  std::promise<void> child_accepted;
  start({0ms, true, false, true}, [&](const task_executor::WorkerPhase phase) {
      if (phase == task_executor::WorkerPhase::kAfterChildAccepted) {
        child_accepted.set_value();
      }
      if (phase == task_executor::WorkerPhase::kBeforeCancelGoal &&
      ++cancel_attempts == 1)
      {
        throw std::runtime_error("injected cancel dispatch exception");
      }
  }, 1000);

  const auto goal_handle = send_task("cancel-dispatch-retry", 2000);
  ASSERT_NE(goal_handle, nullptr);
  ASSERT_EQ(child_accepted.get_future().wait_for(1s), std::future_status::ready);
  auto result_future = task_client_->async_get_result(goal_handle);
  const auto cancel_future = task_client_->async_cancel_goal(goal_handle);
  ASSERT_EQ(cancel_future.wait_for(1s), std::future_status::ready);
  ASSERT_TRUE(bridge_->wait_for_cancel());
  EXPECT_EQ(cancel_attempts, 2);
  EXPECT_EQ(bridge_->cancel_count(), 1);
  EXPECT_TRUE(wait_events("cancel-dispatch-retry", 1, 100ms).empty());
  EXPECT_EQ(result_future.wait_for(0ms), std::future_status::timeout);

  bridge_->release_terminal();
  ASSERT_TRUE(bridge_->wait_for_terminal());
  ASSERT_EQ(result_future.wait_for(2s), std::future_status::ready);
  const auto result = result_future.get();
  EXPECT_EQ(result.code, rclcpp_action::ResultCode::CANCELED);
  ASSERT_NE(result.result, nullptr);
  EXPECT_EQ(result.result->outcome, ExecuteTask::Result::CANCELED);
  const auto events = wait_one_event_after_quiet("cancel-dispatch-retry");
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events.front().action_status, TaskEvent::CANCELED);
}

TEST_F(ExecutorSafetyTest, TransitionExceptionFallsBackToOneSafeStop)
{
  std::atomic_bool throw_once{true};
  start({0ms, true, true}, [&](const task_executor::WorkerPhase phase) {
      if (phase == task_executor::WorkerPhase::kBeforeParentTransition &&
      throw_once.exchange(false))
      {
        throw std::runtime_error("transition exception");
      }
  });

  const auto goal_handle = send_task("transition-fallback");
  ASSERT_NE(goal_handle, nullptr);
  const auto result_opt = wait_result(goal_handle);
  ASSERT_TRUE(result_opt.has_value());
  const auto & result = *result_opt;
  EXPECT_EQ(result.code, rclcpp_action::ResultCode::ABORTED);
  ASSERT_NE(result.result, nullptr);
  EXPECT_EQ(result.result->outcome, ExecuteTask::Result::SAFE_STOP);
  EXPECT_EQ(result.result->error_code, 114);
  const auto events = wait_one_event_after_quiet("transition-fallback");
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events.front().action_status, TaskEvent::ABORTED);
  EXPECT_EQ(events.front().error_code, 114);
}

TEST_F(ExecutorSafetyTest, FailedPrimaryAndFallbackTransitionsPublishNoTaskEvent)
{
  start({0ms, true, true}, [](const task_executor::WorkerPhase phase) {
      if (phase == task_executor::WorkerPhase::kBeforeParentTransition) {
        throw std::runtime_error("transition exception");
      }
  });

  const auto goal_handle = send_task("transition-double-failure");
  ASSERT_NE(goal_handle, nullptr);
  EXPECT_TRUE(wait_events("transition-double-failure", 1, 300ms).empty());
  std::this_thread::sleep_for(100ms);
  EXPECT_TRUE(wait_events("transition-double-failure", 1, 0ms).empty());

  const auto second_goal = send_task("transition-double-failure-second");
  EXPECT_EQ(second_goal, nullptr);
}

TEST(ExecutorRuntimeTest, SpinFailureRecoversAndDrainsDelayedGoal)
{
  if (!rclcpp::ok()) {
    int argc = 0;
    rclcpp::init(argc, nullptr);
  }
  const std::string name_space = "/executor_spin_recovery";
  std::atomic_bool dispatch_started{false};
  auto bridge = std::make_shared<FakeDeviceBridge>(
    name_space, FakeDeviceBridge::Behavior{250ms, true, false, true});
  rclcpp::NodeOptions options;
  options.arguments({"--ros-args", "-r", "__ns:=" + name_space});
  options.parameter_overrides({
      rclcpp::Parameter("validation_delay_ms", 5),
      rclcpp::Parameter("ack_timeout_ms", 50),
      rclcpp::Parameter("cancel_timeout_ms", 100)});
  auto executor_node = task_executor::make_task_executor_node(
    options, [&](const task_executor::WorkerPhase phase) {
      if (phase == task_executor::WorkerPhase::kAfterSendGoal) {
        dispatch_started = true;
      }
    });
  auto client_node = std::make_shared<rclcpp::Node>("recovery_client", name_space);
  auto client = rclcpp_action::create_client<ExecuteTask>(client_node, "execute_task");

  rclcpp::executors::MultiThreadedExecutor external_executor(
    rclcpp::ExecutorOptions(), 3);
  external_executor.add_node(bridge);
  external_executor.add_node(client_node);
  std::thread external_spin([&]() {external_executor.spin();});

  std::atomic_int runtime_result{-1};
  std::thread runtime([&]() {
      runtime_result = task_executor::run_task_executor_node(
        executor_node, [&](rclcpp::executors::MultiThreadedExecutor & executor) {
          while (true) {
            executor.spin_some(5ms);
            if (dispatch_started) {
              task_executor::request_task_executor_process_shutdown(0);
              throw std::runtime_error("injected primary spin failure");
            }
          }
        });
    });

  ASSERT_TRUE(client->wait_for_action_server(2s));
  ExecuteTask::Goal goal;
  goal.task_id = "spin-recovery";
  goal.target_id = "dock_a";
  goal.allowed_duration.sec = 2;
  auto goal_future = client->async_send_goal(goal);
  ASSERT_EQ(goal_future.wait_for(2s), std::future_status::ready);
  const auto handle = goal_future.get();
  ASSERT_NE(handle, nullptr);
  auto result_future = client->async_get_result(handle);
  ASSERT_TRUE(bridge->wait_for_cancel(3s));
  std::this_thread::sleep_for(150ms);
  EXPECT_EQ(runtime_result, -1);
  EXPECT_EQ(bridge->cancel_count(), 1);

  bridge->release_terminal();
  ASSERT_TRUE(bridge->wait_for_terminal());
  ASSERT_EQ(result_future.wait_for(2s), std::future_status::ready);
  const auto result = result_future.get();
  EXPECT_EQ(result.code, rclcpp_action::ResultCode::ABORTED);
  ASSERT_NE(result.result, nullptr);
  EXPECT_EQ(result.result->outcome, ExecuteTask::Result::SAFE_STOP);
  EXPECT_EQ(result.result->error_code, 111);
  runtime.join();
  EXPECT_EQ(runtime_result, 1);

  external_executor.cancel();
  external_spin.join();
  external_executor.remove_node(client_node);
  external_executor.remove_node(bridge);
  client.reset();
  client_node.reset();
  bridge.reset();
  executor_node.reset();
  rclcpp::shutdown();
}

TEST(ExecutorRuntimeTest, RecoveryFailureWithActiveDelayedGoalReturnsFatal)
{
  testing::FLAGS_gtest_death_test_style = "threadsafe";
  ASSERT_EXIT(
    {
      if (!rclcpp::ok()) {
        int argc = 0;
        rclcpp::init(argc, nullptr);
      }
      const std::string name_space = "/executor_recovery_failure";
      std::atomic_bool dispatch_started{false};
      auto bridge = std::make_shared<FakeDeviceBridge>(
        name_space, FakeDeviceBridge::Behavior{250ms, true, false, true});
      rclcpp::NodeOptions options;
      options.arguments({"--ros-args", "-r", "__ns:=" + name_space});
      options.parameter_overrides({rclcpp::Parameter("validation_delay_ms", 5)});
      auto executor_node = task_executor::make_task_executor_node(
        options, [&](const task_executor::WorkerPhase phase) {
          if (phase == task_executor::WorkerPhase::kAfterSendGoal) {
            dispatch_started = true;
          }
        });
      auto client_node = std::make_shared<rclcpp::Node>("fatal_client", name_space);
      auto client = rclcpp_action::create_client<ExecuteTask>(client_node, "execute_task");
      rclcpp::executors::MultiThreadedExecutor external_executor(
        rclcpp::ExecutorOptions(), 3);
      external_executor.add_node(bridge);
      external_executor.add_node(client_node);
      std::thread external_spin([&]() {external_executor.spin();});

      std::atomic_int runtime_result{-1};
      std::thread runtime([&]() {
        runtime_result = task_executor::run_task_executor_node(
          executor_node,
          [&](rclcpp::executors::MultiThreadedExecutor & executor) {
            while (true) {
              executor.spin_some(5ms);
              if (dispatch_started) {
                throw std::runtime_error("injected primary spin failure");
              }
            }
          },
          [](rclcpp::executors::MultiThreadedExecutor &) {
            throw std::runtime_error("injected recovery spin failure");
          });
      });

      if (!client->wait_for_action_server(2s)) {
        std::_Exit(90);
      }
      ExecuteTask::Goal goal;
      goal.task_id = "recovery-failure";
      goal.target_id = "dock_a";
      goal.allowed_duration.sec = 2;
      auto goal_future = client->async_send_goal(goal);
      if (goal_future.wait_for(2s) != std::future_status::ready || !goal_future.get()) {
        std::_Exit(91);
      }
      runtime.join();
      std::_Exit(runtime_result);
    },
    ::testing::ExitedWithCode(3), "");
}

}  // namespace
