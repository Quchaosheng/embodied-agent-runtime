#include "device_bridge/command_policy.hpp"
#include "device_bridge/diagnostic_state.hpp"
#include "runtime_history/can_stage_names.hpp"
#include "runtime_history/stage_event_log.hpp"

#include "diagnostic_msgs/msg/diagnostic_array.hpp"
#include "robot_task_interfaces/action/execute_device_command.hpp"
#include "robot_task_interfaces/msg/device_state.hpp"
#include "robot_task_interfaces/srv/reset_fault.hpp"
#include "runtime_capabilities/manifest.hpp"
#include "runtime_can/protocol.hpp"
#include "runtime_can/socket_can.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "rclcpp/rclcpp.hpp"
#include "rclcpp_action/rclcpp_action.hpp"

class DeviceBridgeNode : public rclcpp::Node
{
public:
  using ExecuteDeviceCommand = robot_task_interfaces::action::ExecuteDeviceCommand;
  using GoalHandle = rclcpp_action::ServerGoalHandle<ExecuteDeviceCommand>;

  DeviceBridgeNode()
  : Node("device_bridge")
  {
    interface_name_ = declare_parameter<std::string>("interface_name", "vcan0");
    // The bridge is the only participant that names the device on this bus, so
    // a reset request can be checked against it instead of applied blindly.
    device_id_ = declare_parameter<std::string>("device_id", "virtual_ecu_1");
    const auto capabilities_path = declare_parameter<std::string>("capabilities_file", "");
    if (!capabilities_path.empty()) {
      capabilities_ = runtime_capabilities::Manifest::load(capabilities_path);
    }
    const auto configured_max_timeout = declare_parameter<std::int64_t>(
      "max_ack_timeout_ms", 5000);
    // Cancel is only noticed at the top of a receive slice, so this is the
    // bound on cancel-to-STOP latency for a bridge that is merely waiting for
    // an ACK. A frame arrival still wakes the wait immediately; the slice only
    // matters when nothing arrives. 1 ms measured p50 0.89 ms against 13.1 ms
    // at 25 ms, at the cost of one extra wakeup per millisecond while waiting.
    const auto configured_poll = declare_parameter<std::int64_t>("receive_poll_ms", 1);
    const auto configured_stop_timeout = declare_parameter<std::int64_t>(
      "stop_timeout_ms", 500);
    diagnostic_period_ms_ = declare_parameter<std::int64_t>("diagnostic_period_ms", 1000);
    // A device that reports execution separately is opted into explicitly: a
    // protocol that only ACKs would otherwise be waited on forever.
    completion_states_enabled_ = declare_parameter<bool>("completion_states_enabled", false);
    const auto configured_completion_timeout = declare_parameter<std::int64_t>(
      "completion_timeout_ms", 30000);
    stage_log_ = std::make_unique<runtime_history::StageEventLog>(
      declare_parameter<std::string>("stage_event_log_path", ""));
    if (configured_max_timeout <= 0 || configured_stop_timeout <= 0 ||
      configured_stop_timeout > 60000)
    {
      throw std::invalid_argument("max_ack_timeout_ms must be positive");
    }
    if (configured_completion_timeout <= 0 || configured_completion_timeout > 600000) {
      throw std::invalid_argument("completion_timeout_ms must be in [1, 600000]");
    }
    completion_timeout_ = std::chrono::milliseconds(configured_completion_timeout);
    if (diagnostic_period_ms_ <= 0 || diagnostic_period_ms_ > 60000) {
      throw std::invalid_argument("diagnostic_period_ms must be in [1, 60000]");
    }
    max_ack_timeout_ms_ = configured_max_timeout;
    receive_poll_ms_ = std::chrono::milliseconds(std::clamp<std::int64_t>(
        configured_poll, 1, 1000));
    stop_timeout_ms_ = std::chrono::milliseconds(configured_stop_timeout);

    std::string error;
    if (!socket_.open(interface_name_, error)) {
      throw std::runtime_error("failed to open " + interface_name_ + ": " + error);
    }
    // The execution status arrives on its own frame id, so both are filtered
    // in: otherwise a device that reports completion would never be heard.
    if (!socket_.set_filter(
        runtime_can::kResponseFrameId, runtime_can::kStatusFrameId, error))
    {
      throw std::runtime_error("failed to set response filter: " + error);
    }

    diagnostics_publisher_ = create_publisher<diagnostic_msgs::msg::DiagnosticArray>(
      "/diagnostics", rclcpp::QoS(10).reliable());
    diagnostics_timer_ = create_wall_timer(
      std::chrono::milliseconds(diagnostic_period_ms_),
      [this]() {publish_diagnostics();});

    action_server_ = rclcpp_action::create_server<ExecuteDeviceCommand>(
      this,
      "execute_device_command",
      std::bind(&DeviceBridgeNode::handle_goal, this, std::placeholders::_1,
        std::placeholders::_2),
      std::bind(&DeviceBridgeNode::handle_cancel, this, std::placeholders::_1),
      std::bind(&DeviceBridgeNode::handle_accepted, this, std::placeholders::_1));

    // The declared way back from a latched error. Without it the only recovery
    // was restarting the process, which is exactly what a device with a
    // surviving replay cache makes expensive.
    reset_fault_service_ = create_service<robot_task_interfaces::srv::ResetFault>(
      "~/reset_fault",
      std::bind(
        &DeviceBridgeNode::handle_reset_fault, this, std::placeholders::_1,
        std::placeholders::_2));

    RCLCPP_INFO(
      get_logger(),
      "Device Bridge ready on %s max_ack_timeout_ms=%ld stop_timeout_ms=%ld "
      "receive_poll_ms=%ld diagnostic_period_ms=%ld",
      interface_name_.c_str(), max_ack_timeout_ms_, stop_timeout_ms_.count(),
      receive_poll_ms_.count(), diagnostic_period_ms_);
  }

  ~DeviceBridgeNode() override
  {
    running_ = false;
    std::thread worker;
    {
      std::lock_guard<std::mutex> lock(workers_mutex_);
      worker.swap(worker_);
    }
    if (worker.joinable()) {
      worker.join();
    }
  }

  // Stops accepting goals and lets the worker finish: a command already on the
  // wire is stopped, and its result reported, before the process exits.
  void request_shutdown()
  {
    running_ = false;
  }

  bool idle() const
  {
    return !active_goal_;
  }

private:
  enum class WaitResult
  {
    kResponse,
    kTimeout,
    kCanceled,
    kTransportError,
    kShutdown
  };

  static constexpr std::uint8_t kMaxRetries = 1;

  rclcpp_action::GoalResponse handle_goal(
    const rclcpp_action::GoalUUID &,
    std::shared_ptr<const ExecuteDeviceCommand::Goal> goal)
  {
    std::chrono::milliseconds ack_timeout;
    if (!running_) {
      RCLCPP_WARN(
        get_logger(), "Rejecting command_id=%u: bridge is shutting down", goal->command_id);
      return rclcpp_action::GoalResponse::REJECT;
    }
    if (!device_bridge::application_command_id_in_range(goal->command_id)) {
      // IDs at or above kStopCommandIdMin are STOP's, so an ordinary command there
      // could share an identity with a STOP ACK.
      RCLCPP_WARN(
        get_logger(),
        "Rejecting command_id=%u: application command IDs are [1, %u]; "
        "IDs at or above %u are reserved for STOP",
        goal->command_id, runtime_can::kApplicationCommandIdMax,
        runtime_can::kStopCommandIdMin);
      return rclcpp_action::GoalResponse::REJECT;
    }
    if (!device_bridge::duration_to_milliseconds(
        goal->ack_timeout, max_ack_timeout_ms_, ack_timeout))
    {
      RCLCPP_WARN(
        get_logger(), "Rejecting command_id=%u: invalid ack_timeout", goal->command_id);
      return rclcpp_action::GoalResponse::REJECT;
    }
    if (!socket_.is_open()) {
      RCLCPP_WARN(
        get_logger(), "Rejecting command_id=%u: CAN socket is not ready",
        goal->command_id);
      return rclcpp_action::GoalResponse::REJECT;
    }
    // The innermost layer is where a constraint that must hold for every
    // command belongs: everything above can be bypassed by another DDS
    // participant, and this node previously forwarded any opcode and any int32
    // argument straight to the bus.
    if (capabilities_.has_value()) {
      const auto requested_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(ack_timeout).count();
      if (!capabilities_->allows_command(goal->opcode, goal->argument, requested_ms)) {
        RCLCPP_WARN(
          get_logger(),
          "Rejecting command_id=%u: opcode=%u argument=%d ack_timeout_ms=%ld is not in the "
          "capability manifest", goal->command_id, goal->opcode, goal->argument, requested_ms);
        return rclcpp_action::GoalResponse::REJECT;
      }
    }

    bool expected = false;
    // A single active wire transaction keeps response matching unambiguous;
    // concurrent goals could otherwise consume each other's command ACKs.
    if (!active_goal_.compare_exchange_strong(expected, true)) {
      RCLCPP_WARN(get_logger(), "Rejecting command_id=%u: bridge is busy", goal->command_id);
      return rclcpp_action::GoalResponse::REJECT;
    }

    RCLCPP_INFO(
      get_logger(), "Accepting command_id=%u opcode=%u argument=%d ack_timeout_ms=%ld",
      goal->command_id, goal->opcode, goal->argument, ack_timeout.count());
    return rclcpp_action::GoalResponse::ACCEPT_AND_EXECUTE;
  }

  rclcpp_action::CancelResponse handle_cancel(const std::shared_ptr<GoalHandle> goal_handle)
  {
    RCLCPP_INFO(
      get_logger(), "Accepting cancel request for command_id=%u",
      goal_handle->get_goal()->command_id);
    return rclcpp_action::CancelResponse::ACCEPT;
  }

  void handle_accepted(const std::shared_ptr<GoalHandle> goal_handle)
  {
    join_completed_worker();
    diagnostic_state_.begin_command(
      static_cast<std::uint16_t>(goal_handle->get_goal()->command_id));
    std::lock_guard<std::mutex> lock(workers_mutex_);
    worker_ = std::thread([this, goal_handle]() {execute(goal_handle);});
  }

  void join_completed_worker()
  {
    std::thread worker;
    {
      const std::lock_guard<std::mutex> lock(workers_mutex_);
      worker.swap(worker_);
    }
    if (worker.joinable()) {
      worker.join();
    }
  }

  // `interruptible` is true for the command ACK wait, which gives way to a
  // cancel or a shutdown. The STOP ACK wait passes false: shutdown is exactly
  // when a STOP is sent, so that wait runs to its own deadline instead.
  WaitResult receive_response(
    const std::shared_ptr<GoalHandle> & goal_handle,
    const std::uint16_t expected_command_id,
    const std::chrono::milliseconds timeout,
    const bool interruptible,
    runtime_can::Response & response,
    std::string & error)
  {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!interruptible || (running_ && rclcpp::ok())) {
      if (interruptible && goal_handle->is_canceling()) {
        return WaitResult::kCanceled;
      }

      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        return WaitResult::kTimeout;
      }
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
      const auto poll_timeout = std::min(remaining, receive_poll_ms_);

      runtime_can::RawFrame frame;
      std::string receive_error;
      const auto status = socket_.receive(frame, poll_timeout, receive_error);
      if (status == runtime_can::ReceiveStatus::kTimeout) {
        continue;
      }
      if (status == runtime_can::ReceiveStatus::kError) {
        error = receive_error;
        return WaitResult::kTransportError;
      }

      runtime_can::DecodeError decode_error;
      const auto decoded = runtime_can::decode_response(frame, decode_error);
      if (!decoded) {
        RCLCPP_WARN(
          get_logger(), "Ignoring invalid response frame: %s",
          runtime_can::to_string(decode_error).data());
        continue;
      }
      if (decoded->command_id != expected_command_id) {
        RCLCPP_WARN(
          get_logger(), "Ignoring unmatched response command_id=%u expected=%u",
          decoded->command_id, expected_command_id);
        continue;
      }
      response = *decoded;
      return WaitResult::kResponse;
    }
    error = "bridge is shutting down";
    return WaitResult::kShutdown;
  }

  // Trace identity arrives in the goal because this node cannot see ExecuteTask.
  void emit_stage(
    const std::shared_ptr<const ExecuteDeviceCommand::Goal> & goal,
    const std::string & stage,
    const std::string & extra_json = "{}")
  {
    if (stage_log_ == nullptr || !stage_log_->enabled() || goal->trace_id.empty()) {
      return;
    }
    runtime_history::StageEvent event;
    event.trace_id = goal->trace_id;
    event.source_node = "device_bridge";
    event.stage = stage;
    event.event_name = stage;
    event.event_type = "can_bridge";
    event.extra_json = extra_json;
    stage_log_->emit(event);
  }

  void execute(const std::shared_ptr<GoalHandle> & goal_handle)
  {
    struct ActiveGuard
    {
      std::atomic_bool & active;
      ~ActiveGuard() {active = false;}
    } active_guard{active_goal_};

    // An exception escaping a std::thread terminates the process. What can
    // still throw here is a terminal Action transition, the last step of every
    // path, so the device-side sequence including STOP has already run.
    try {
      execute_command(goal_handle);
    } catch (const std::exception & error) {
      RCLCPP_ERROR(get_logger(), "Device command worker failed: %s", error.what());
    } catch (...) {
      RCLCPP_ERROR(get_logger(), "Device command worker failed: unknown exception");
    }
  }

  void execute_command(const std::shared_ptr<GoalHandle> & goal_handle)
  {
    const auto goal = goal_handle->get_goal();
    std::chrono::milliseconds ack_timeout;
    if (!device_bridge::duration_to_milliseconds(
        goal->ack_timeout, max_ack_timeout_ms_, ack_timeout))
    {
      auto result = std::make_shared<ExecuteDeviceCommand::Result>();
      result->outcome = ExecuteDeviceCommand::Result::DEVICE_FAULT;
      result->error_code = device_bridge::kErrorInvalidGoal;
      result->message = "ack_timeout became invalid before execution";
      goal_handle->abort(result);
      return;
    }

    const auto command = runtime_can::Command{
      static_cast<std::uint16_t>(goal->command_id), goal->opcode, goal->argument};
    bool command_sent = false;
    for (std::uint8_t attempt = 0; attempt <= kMaxRetries; ++attempt) {
      // Checked on every attempt, not only before the first: a cancel accepted
      // between an ACK timeout and the retry used to re-send the very command
      // the caller had already asked to stop.
      if (goal_handle->is_canceling()) {
        if (!command_sent) {
          finish_canceled(goal_handle, "command canceled before CAN send");
        } else {
          // The command is already on the wire, so cancel means STOP, not
          // "pretend it never happened".
          stop_and_finish(goal_handle, command.command_id, true, 0, "");
        }
        return;
      }
      // A goal accepted just before shutdown was requested must not reach the
      // wire. Once a command is sent, the ACK wait reports shutdown itself.
      if (!running_ && !command_sent) {
        finish_aborted(
          goal_handle, ExecuteDeviceCommand::Result::SAFE_STOP,
          device_bridge::kErrorShutdown, "bridge is shutting down before CAN send");
        return;
      }

      publish_feedback(goal_handle, ExecuteDeviceCommand::Feedback::SENDING, attempt);
      diagnostic_state_.mark_sending();
      std::string send_error;
      // retry_count distinguishes attempts of one command inside the trace.
      const std::string attempt_extra =
        "{\"command_id\":" + std::to_string(command.command_id) +
        ",\"retry_count\":" + std::to_string(attempt) + "}";
      emit_stage(goal, runtime_history::can_stage::kEncodeStart, attempt_extra);
      const auto frame = runtime_can::encode_command(command);
      emit_stage(goal, runtime_history::can_stage::kEncodeEnd, attempt_extra);
      if (!socket_.send(frame, send_error)) {
        diagnostic_state_.record_transport_error(device_bridge::kErrorTransport);
        publish_diagnostics();
        finish_aborted(
          goal_handle, ExecuteDeviceCommand::Result::SAFE_STOP,
          device_bridge::kErrorTransport, "CAN send failed: " + send_error);
        return;
      }
      command_sent = true;
      publish_feedback(goal_handle, ExecuteDeviceCommand::Feedback::WAITING_ACK, attempt);
      diagnostic_state_.mark_waiting_ack();
      emit_stage(goal, runtime_history::can_stage::kFrameSent, attempt_extra);
      emit_stage(goal, runtime_history::can_stage::kAckWaitStart, attempt_extra);

      runtime_can::Response response;
      std::string wait_error;
      const auto wait_result = receive_response(
        goal_handle, command.command_id, ack_timeout, true, response, wait_error);
      if (wait_result == WaitResult::kResponse) {
        if (goal_handle->is_canceling()) {
          stop_and_finish(goal_handle, command.command_id, true, 0, "");
          return;
        }
        if (response.result_code == 0) {
          diagnostic_state_.record_success();
          publish_diagnostics();
          emit_stage(goal, runtime_history::can_stage::kAckReceived, attempt_extra);
          // The ACK only says the command arrived. What the result means is
          // decided by whether this protocol reports execution separately.
          finish_acknowledged(goal_handle, command.command_id, completion_timeout_);
          return;
        }
        const auto error_code = device_bridge::device_error_code(response.result_code);
        diagnostic_state_.record_device_fault(error_code);
        publish_diagnostics();
        finish_aborted(
          goal_handle, ExecuteDeviceCommand::Result::DEVICE_FAULT,
          error_code,
          "device returned result_code=" + std::to_string(response.result_code));
        return;
      }
      if (wait_result == WaitResult::kCanceled) {
        if (!command_sent) {
          finish_canceled(goal_handle, "command canceled before CAN send");
        } else {
          stop_and_finish(goal_handle, command.command_id, true, 0, "");
        }
        return;
      }
      if (wait_result == WaitResult::kTransportError) {
        diagnostic_state_.record_transport_error(device_bridge::kErrorTransport);
        publish_diagnostics();
        stop_and_finish(
          goal_handle, command.command_id, false, device_bridge::kErrorTransport,
          "CAN receive failed: " + wait_error + "; attempting device STOP");
        return;
      }
      if (wait_result == WaitResult::kShutdown) {
        stop_and_finish(
          goal_handle, command.command_id, false, device_bridge::kErrorShutdown,
          wait_error + "; attempting device STOP");
        return;
      }

      // An ACK timeout is evidence in its own right: without it the expiry of one
      // attempt is only a gap between two timestamps, which is indistinguishable
      // from a stalled process or a truncated log.
      emit_stage(goal, runtime_history::can_stage::kAckTimeout, attempt_extra);

      if (attempt < kMaxRetries) {
        {
          const std::string retry_extra =
            "{\"command_id\":" + std::to_string(command.command_id) +
            ",\"retry_count\":" + std::to_string(attempt + 1) + "}";
          emit_stage(goal, runtime_history::can_stage::kRetryScheduled, retry_extra);
        }
        publish_feedback(goal_handle, ExecuteDeviceCommand::Feedback::RETRYING, attempt + 1);
        diagnostic_state_.record_retry();
        publish_diagnostics();
        RCLCPP_WARN(
          get_logger(), "ACK timeout command_id=%u; retrying with same command_id",
          command.command_id);
        continue;
      }

      publish_feedback(goal_handle, ExecuteDeviceCommand::Feedback::STOPPING, attempt);
      diagnostic_state_.record_ack_timeout(device_bridge::kErrorAckTimeout);
      publish_diagnostics();
      emit_stage(goal, runtime_history::can_stage::kRetryExhausted, attempt_extra);
      stop_and_finish(
        goal_handle, command.command_id, false, device_bridge::kErrorAckTimeout,
        "command ACK timeout; attempting device STOP");
      return;
    }
  }

  // Called once the device ACKed the command. A protocol that reports execution
  // separately is waited on; a protocol that only acknowledges keeps the old
  // meaning, but the result says so explicitly instead of implying motion.
  void finish_acknowledged(
    const std::shared_ptr<GoalHandle> & goal_handle,
    const std::uint16_t command_id,
    const std::chrono::milliseconds completion_timeout)
  {
    if (device_bridge::classify_status(std::nullopt, completion_states_enabled_) ==
      device_bridge::Acknowledgement::kAckOnlyCompleted)
    {
      finish_completed(
        goal_handle, ExecuteDeviceCommand::Feedback::COMPLETION_ACK_ONLY,
        "device acknowledged command; this protocol has no completion state");
      return;
    }

    const auto deadline = std::chrono::steady_clock::now() + completion_timeout;
    while (running_ && rclcpp::ok()) {
      if (goal_handle->is_canceling()) {
        stop_and_finish(goal_handle, command_id, true, 0, "");
        return;
      }
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        // "Executing" without a bound is not a state machine, so an unfinished
        // command is a reported gap, not a completed one.
        stop_and_finish(
          goal_handle, command_id, false, device_bridge::kErrorCompletionTimeout,
          "device did not report completion within " +
          std::to_string(completion_timeout.count()) + " ms; attempting device STOP");
        return;
      }
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
      runtime_can::RawFrame frame;
      std::string receive_error;
      const auto status = socket_.receive(
        frame, std::min(remaining, receive_poll_ms_), receive_error);
      if (status == runtime_can::ReceiveStatus::kTimeout) {
        continue;
      }
      if (status == runtime_can::ReceiveStatus::kError) {
        stop_and_finish(
          goal_handle, command_id, false, device_bridge::kErrorTransport,
          "CAN receive failed while waiting for completion: " + receive_error +
          "; attempting device STOP");
        return;
      }

      runtime_can::DecodeError decode_error;
      const auto decoded = runtime_can::decode_status(frame, decode_error);
      if (!decoded) {
        RCLCPP_WARN(
          get_logger(), "Ignoring invalid status frame: %s",
          runtime_can::to_string(decode_error).data());
        continue;
      }
      // A status for another command must not settle this one.
      if (decoded->command_id != command_id) {
        continue;
      }

      switch (decoded->completion) {
        case runtime_can::Completion::kAccepted:
          publish_feedback(
            goal_handle, ExecuteDeviceCommand::Feedback::WAITING_ACK, 0,
            ExecuteDeviceCommand::Feedback::COMPLETION_ACCEPTED);
          break;
        case runtime_can::Completion::kExecuting:
          publish_feedback(
            goal_handle, ExecuteDeviceCommand::Feedback::EXECUTING, 0,
            ExecuteDeviceCommand::Feedback::COMPLETION_EXECUTING);
          break;
        case runtime_can::Completion::kCompleted:
          finish_completed(
            goal_handle, ExecuteDeviceCommand::Feedback::COMPLETION_COMPLETED,
            "device reported command completed");
          return;
        case runtime_can::Completion::kFaulted: {
            const auto error_code = device_bridge::device_error_code(decoded->fault_code);
            diagnostic_state_.record_device_fault(error_code);
            publish_diagnostics();
            finish_aborted(
              goal_handle, ExecuteDeviceCommand::Result::DEVICE_FAULT, error_code,
              "device reported fault code=" + std::to_string(decoded->fault_code));
            return;
          }
      }
    }
    stop_and_finish(
      goal_handle, command_id, false, device_bridge::kErrorShutdown,
      "bridge shutdown while waiting for completion; attempting device STOP");
  }

  void finish_completed(
    const std::shared_ptr<GoalHandle> & goal_handle, const std::uint8_t completion,
    const std::string & message)
  {
    // The completion state rides the last feedback frame, because Result keeps
    // its existing shape for clients that already read it.
    publish_feedback(goal_handle, ExecuteDeviceCommand::Feedback::SENDING, 0, completion);
    auto result = std::make_shared<ExecuteDeviceCommand::Result>();
    result->outcome = ExecuteDeviceCommand::Result::COMPLETED;
    result->error_code = 0;
    result->message = message;
    goal_handle->succeed(result);
  }

  void stop_and_finish(
    const std::shared_ptr<GoalHandle> & goal_handle,
    const std::uint16_t original_command_id,
    const bool cancellation_requested,
    const std::uint16_t safe_stop_error_code,
    const std::string & safe_stop_message)
  {
    using DeviceState = robot_task_interfaces::msg::DeviceState;
    diagnostic_state_.mark_stopping();

    // One deadline for the whole stop sequence: a refused STOP is retried with
    // a fresh id, but never extends the bound the caller budgeted for.
    const auto stop_deadline = std::chrono::steady_clock::now() + stop_timeout_ms_;
    std::uint16_t stop_command_id = 0;
    runtime_can::Response stop_response;
    WaitResult wait_result = WaitResult::kTimeout;
    std::string wait_error;
    std::string stop_extra;
    for (std::uint8_t attempt = 1; attempt <= device_bridge::kMaxStopAttempts; ++attempt) {
      stop_command_id = allocate_stop_command_id();
      const runtime_can::Command stop_command{
        stop_command_id, runtime_can::kStopOpcode,
        static_cast<std::int32_t>(original_command_id)};
      std::string send_error;
      if (!socket_.send(runtime_can::encode_command(stop_command), send_error)) {
        diagnostic_state_.record_transport_error(device_bridge::kErrorTransport);
        publish_diagnostics();
        finish_safe_stop(
          goal_handle, device_bridge::kErrorTransport,
          "STOP send failed: " + send_error);
        return;
      }
      publish_feedback(goal_handle, ExecuteDeviceCommand::Feedback::STOPPING, 0);

      RCLCPP_WARN(
        get_logger(), "STOP sent stop_command_id=%u original_command_id=%u",
        stop_command_id, original_command_id);
      stop_extra =
        "{\"stop_command_id\":" + std::to_string(stop_command_id) +
        ",\"original_command_id\":" + std::to_string(original_command_id) + "}";
      // The two STOP boundaries the cancel path is measured between.
      emit_stage(goal_handle->get_goal(), "can_stop_sent", stop_extra);
      const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
        stop_deadline - std::chrono::steady_clock::now());
      wait_result = receive_response(
        goal_handle, stop_command_id, std::max(remaining, std::chrono::milliseconds(0)), false,
        stop_response, wait_error);
      const bool refused = wait_result == WaitResult::kResponse &&
        (stop_response.result_code != 0 || stop_response.device_mode != DeviceState::STOPPED);
      if (!refused || attempt == device_bridge::kMaxStopAttempts ||
        std::chrono::steady_clock::now() >= stop_deadline)
      {
        break;
      }
      // The device answered but refused this STOP. A device that kept its
      // replay cache across a bridge restart refuses an id it has already
      // seen, so ask again with an id drawn afresh instead of giving up.
      RCLCPP_WARN(
        get_logger(), "STOP refused stop_command_id=%u result_code=%u; retrying with a new id",
        stop_command_id, stop_response.result_code);
      next_stop_command_id_ = device_bridge::stop_command_id_from(std::random_device{}());
    }
    if (wait_result == WaitResult::kResponse && stop_response.result_code == 0 &&
      stop_response.device_mode == DeviceState::STOPPED)
    {
      emit_stage(goal_handle->get_goal(), "can_stop_acked", stop_extra);
      const auto stop_message = "device STOP acknowledged stop_command_id=" +
        std::to_string(stop_command_id);
      if (cancellation_requested) {
        finish_canceled(goal_handle, stop_message);
      } else {
        finish_safe_stop(
          goal_handle, safe_stop_error_code, safe_stop_message + "; " + stop_message);
      }
      return;
    }
    if (wait_result == WaitResult::kTimeout) {
      diagnostic_state_.record_stop_failure(device_bridge::kErrorStopTimeout);
      publish_diagnostics();
      finish_safe_stop(
        goal_handle, device_bridge::kErrorStopTimeout,
        "device STOP ACK timeout stop_command_id=" + std::to_string(stop_command_id));
      return;
    }
    if (wait_result == WaitResult::kTransportError || wait_result == WaitResult::kShutdown) {
      diagnostic_state_.record_transport_error(device_bridge::kErrorTransport);
      publish_diagnostics();
      finish_safe_stop(
        goal_handle, device_bridge::kErrorTransport,
        "device STOP receive failed: " + wait_error);
      return;
    }
    diagnostic_state_.record_stop_failure(device_bridge::kErrorStopRejected);
    publish_diagnostics();
    finish_safe_stop(
      goal_handle, device_bridge::kErrorStopRejected,
      "device STOP response rejected stop_command_id=" + std::to_string(stop_command_id));
  }

  std::uint16_t allocate_stop_command_id()
  {
    const auto command_id = next_stop_command_id_;
    next_stop_command_id_ = device_bridge::next_stop_command_id(command_id);
    return command_id;
  }

  void publish_feedback(
    const std::shared_ptr<GoalHandle> & goal_handle,
    const std::uint8_t state,
    const std::uint8_t retry_count,
    const std::uint8_t completion = ExecuteDeviceCommand::Feedback::COMPLETION_UNKNOWN)
  {
    auto feedback = std::make_shared<ExecuteDeviceCommand::Feedback>();
    feedback->state = state;
    feedback->retry_count = retry_count;
    feedback->completion = completion;
    // Feedback is advisory and sits between a STOP and the wait for its ACK:
    // a failed publish must not abandon that wait.
    try {
      goal_handle->publish_feedback(feedback);
    } catch (const std::exception & error) {
      RCLCPP_WARN(get_logger(), "Failed to publish feedback: %s", error.what());
    } catch (...) {
      RCLCPP_WARN(get_logger(), "Failed to publish feedback: unknown exception");
    }
  }

  void handle_reset_fault(
    const std::shared_ptr<robot_task_interfaces::srv::ResetFault::Request> request,
    const std::shared_ptr<robot_task_interfaces::srv::ResetFault::Response> response)
  {
    // Resetting mid-command would report ready while a STOP is still in flight
    // or a command is still on the wire. Refuse instead of racing it.
    if (active_goal_.load()) {
      response->accepted = false;
      response->message = "bridge is busy; reset when idle";
      RCLCPP_WARN(get_logger(), "ResetFault refused: a command is still in flight");
      return;
    }
    if (!request->device_id.empty() && request->device_id != device_id_) {
      response->accepted = false;
      response->message = "device_id does not match this bridge: " + device_id_;
      RCLCPP_WARN(
        get_logger(), "ResetFault refused: device_id=%s expected=%s",
        request->device_id.c_str(), device_id_.c_str());
      return;
    }
    // clear_latched_fault=false is a probe: it reports whether an error is
    // latched without clearing it, which a supervising caller needs before it
    // decides to reset.
    const bool was_latched = diagnostic_state_.error_latched();
    if (!request->clear_latched_fault) {
      response->accepted = false;
      response->message = was_latched ?
        "a fault is latched; set clear_latched_fault to clear it" :
        "no fault is latched";
      RCLCPP_INFO(
        get_logger(), "ResetFault probe: latched=%s", was_latched ? "true" : "false");
      return;
    }

    const bool cleared = diagnostic_state_.clear_latched_error();
    publish_diagnostics();
    response->accepted = true;
    response->message = cleared ? "latched fault cleared" : "no fault was latched";
    RCLCPP_INFO(
      get_logger(), "ResetFault: %s", cleared ? "cleared a latched fault" : "nothing latched");
  }

  void publish_diagnostics()
  {
    try {
      diagnostic_msgs::msg::DiagnosticArray message;
      message.header.stamp = now();
      message.status.push_back(diagnostic_state_.snapshot(socket_.is_open()));
      diagnostics_publisher_->publish(message);
    } catch (const std::exception & error) {
      RCLCPP_ERROR(get_logger(), "Failed to publish diagnostics: %s", error.what());
    } catch (...) {
      RCLCPP_ERROR(get_logger(), "Failed to publish diagnostics: unknown exception");
    }
  }

  void finish_canceled(const std::shared_ptr<GoalHandle> & goal_handle, const std::string & message)
  {
    diagnostic_state_.record_canceled();
    publish_diagnostics();
    auto result = std::make_shared<ExecuteDeviceCommand::Result>();
    result->outcome = ExecuteDeviceCommand::Result::CANCELED;
    result->error_code = 0;
    result->message = message;
    goal_handle->canceled(result);
  }

  void finish_safe_stop(
    const std::shared_ptr<GoalHandle> & goal_handle,
    const std::uint16_t error_code,
    const std::string & message)
  {
    finish_aborted(
      goal_handle, ExecuteDeviceCommand::Result::SAFE_STOP,
      error_code, message);
  }

  void finish_aborted(
    const std::shared_ptr<GoalHandle> & goal_handle,
    const std::uint8_t outcome,
    const std::uint16_t error_code,
    const std::string & message)
  {
    auto result = std::make_shared<ExecuteDeviceCommand::Result>();
    result->outcome = outcome;
    result->error_code = error_code;
    result->message = message;
    goal_handle->abort(result);
  }

  std::string interface_name_;
  std::string device_id_;
  std::optional<runtime_capabilities::Manifest> capabilities_;
  std::int64_t max_ack_timeout_ms_{5000};
  std::int64_t diagnostic_period_ms_{1000};
  std::chrono::milliseconds receive_poll_ms_{1};
  std::chrono::milliseconds stop_timeout_ms_{500};
  std::chrono::milliseconds completion_timeout_{30000};
  bool completion_states_enabled_{false};
  // Not a fixed start: the device's replay cache can outlive this process and
  // would refuse a STOP id it has already seen.
  std::uint16_t next_stop_command_id_{
    device_bridge::stop_command_id_from(std::random_device{}())};
  std::atomic_bool running_{true};
  std::atomic_bool active_goal_{false};
  runtime_can::SocketCan socket_;
  std::unique_ptr<runtime_history::StageEventLog> stage_log_;
  device_bridge::DeviceDiagnosticState diagnostic_state_;
  rclcpp::Publisher<diagnostic_msgs::msg::DiagnosticArray>::SharedPtr diagnostics_publisher_;
  rclcpp::TimerBase::SharedPtr diagnostics_timer_;
  rclcpp_action::Server<ExecuteDeviceCommand>::SharedPtr action_server_;
  rclcpp::Service<robot_task_interfaces::srv::ResetFault>::SharedPtr reset_fault_service_;
  std::mutex workers_mutex_;
  std::thread worker_;
};

namespace
{

volatile std::sig_atomic_t stop_requested{};

void request_stop(int) {stop_requested = 1;}

}  // namespace

int main(int argc, char ** argv)
{
  // The default handler shuts the context down at once. A worker that is
  // mid-command then cannot report the STOP it still has to send, and the
  // exception from its next publish used to abort the process.
  rclcpp::init(
    argc, argv, rclcpp::InitOptions{}, rclcpp::SignalHandlerOptions::None);
  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);
  try {
    const auto node = std::make_shared<DeviceBridgeNode>();
    rclcpp::executors::SingleThreadedExecutor executor;
    executor.add_node(node);
    while (stop_requested == 0 && rclcpp::ok()) {
      executor.spin_once(std::chrono::milliseconds(20));
    }
    // Keep serving until the worker has stopped the device and reported the
    // result. The wait is bounded by the worker's own stop deadline.
    node->request_shutdown();
    while (!node->idle() && rclcpp::ok()) {
      executor.spin_once(std::chrono::milliseconds(20));
    }
    executor.remove_node(node);
  } catch (const std::exception & error) {
    RCLCPP_FATAL(rclcpp::get_logger("device_bridge"), "%s", error.what());
    rclcpp::shutdown();
    return 1;
  }
  rclcpp::shutdown();
  return 0;
}
