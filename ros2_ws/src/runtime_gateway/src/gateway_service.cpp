#include "runtime_gateway/gateway_service.hpp"

#include "robot_task_interfaces/error_code.hpp"

#include "runtime_gateway/durable_idempotency.hpp"

#include "runtime_capabilities/manifest.hpp"
#include "runtime_history/stage_event_log.hpp"
#include "runtime_history/store.hpp"

#include "robot_task_interfaces/action/execute_workflow.hpp"

#include <chrono>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <rclcpp/rclcpp.hpp>
#include <rclcpp_action/rclcpp_action.hpp>

namespace runtime_gateway
{
namespace
{

using namespace std::chrono_literals;
using ExecuteWorkflow = robot_task_interfaces::action::ExecuteWorkflow;
using GoalHandle = rclcpp_action::ClientGoalHandle<ExecuteWorkflow>;
constexpr auto kCancelActiveTimeout = 5s;

bool valid(const SubmitWorkflowRequest & request)
{
  constexpr std::uint64_t max_duration_ms =
    static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()) * 1000 + 999;
  return !request.request_id().empty() && !request.workflow_id().empty() &&
         !request.task_id().empty() && !request.target_id().empty() &&
         request.timeout_ms() > 0 && request.timeout_ms() <= max_duration_ms;
}

// The built-in list is what a deployment without a manifest has always used.
bool workflow_allowed(
  const std::optional<runtime_capabilities::Manifest> & capabilities,
  const std::string & workflow_id)
{
  if (!capabilities.has_value()) {
    return workflow_id == "single_task" || workflow_id == "ready_then_task";
  }
  return capabilities->has_workflow(workflow_id);
}

bool active(const RequestRecord & record)
{
  return !is_terminal(record.state);
}

// The layer is carried beside the code so a client reads whose vocabulary the
// number belongs to, instead of inferring it from a range it does not own.
std::uint32_t layer_value(const std::uint16_t code)
{
  return static_cast<std::uint32_t>(robot_task_interfaces::error_code::layer_of(code));
}

void fill_task(const RequestRecord & record, TaskRecord * reply)
{
  reply->set_found(true);
  reply->set_task_id(record.task_id);
  reply->set_target_id(record.target_id);
  reply->set_state(std::string(to_string(record.state)));
  reply->set_outcome(record.outcome);
  reply->set_error_code(record.error_code);
  reply->set_error_layer(layer_value(record.error_code));
  reply->set_message(record.message);
}

void fill_submit(const RequestRecord & record, SubmitWorkflowReply * reply)
{
  reply->set_accepted(
    !is_terminal(record.state));
  reply->set_request_id(record.request_id);
  reply->set_task_id(record.task_id);
  reply->set_state(std::string(to_string(record.state)));
  reply->set_outcome(record.outcome);
  reply->set_error_code(record.error_code);
  reply->set_error_layer(layer_value(record.error_code));
  reply->set_message(record.message);
}

std::int64_t now_ns()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
}

// Fills a reply from the durable ledger alone, for retries the in-memory
// registry can no longer hold (restart or eviction at capacity).
void fill_durable(
  const IdempotencyOutcome & known, const SubmitWorkflowRequest & request,
  SubmitWorkflowReply * reply)
{
  reply->set_accepted(false);
  reply->set_request_id(request.request_id());
  reply->set_task_id(request.task_id());
  reply->set_state(known.state);
  reply->set_outcome(known.outcome);
  reply->set_error_code(known.error_code);
  reply->set_error_layer(layer_value(known.error_code));
  reply->set_message(known.message);
}

// A request the gateway never dispatched. It is not one of the four action
// outcomes because no action ever started; keeping it distinct is what lets a
// rejected request be counted and read back without being confused with a stop
// the device actually performed.
constexpr std::uint8_t kRejectedOutcome = 4;

std::string state_for_outcome(const std::uint8_t outcome)
{
  switch (outcome) {
    case ExecuteWorkflow::Result::COMPLETED: return "COMPLETED";
    case ExecuteWorkflow::Result::CANCELED: return "CANCELED";
    case ExecuteWorkflow::Result::SAFE_STOP: return "SAFE_STOP";
    case ExecuteWorkflow::Result::DEVICE_FAULT: return "DEVICE_FAULT";
    case kRejectedOutcome: return "REJECTED";
    default: return "ABORTED";
  }
}

}  // namespace

struct GatewayService::State
{
  struct PendingGoal
  {
    GoalHandle::SharedPtr handle;
    // Retained so the terminal result can be attributed to the admitted payload.
    RequestRecord payload;
    bool pending{true};
    bool cancel_requested{false};
    bool cancel_dispatched{false};
    bool cancel_failed{false};
  };

  State(
    rclcpp::Node & node, runtime_history::Store & value,
    std::function<void()> before_send_value,
    std::function<void()> before_cancel_lookup_value,
    std::function<void()> before_cancel_dispatch_value)
  : store(value),
    // A second read-only connection: GetStats scans the whole table, and doing
    // it on the writer's lock stalls admission for as long as the scan takes.
    reader(value.path()),
    // One shared description of what may run. When the parameter is empty the
    // gateway keeps the previous hard-coded allowlist, so an existing
    // deployment without a manifest behaves exactly as before.
    capabilities_path(read_parameter(node, "capabilities_file")),
    capabilities(load_capabilities(capabilities_path)),
    durable(store),
    action_client(rclcpp_action::create_client<ExecuteWorkflow>(&node, "execute_workflow")),
    before_send(std::move(before_send_value)),
    before_cancel_lookup(std::move(before_cancel_lookup_value)),
    before_cancel_dispatch(std::move(before_cancel_dispatch_value)), logger(node.get_logger()),
    // The service can be rebuilt against the same node (the restart test does
    // exactly that), and declare_parameter throws the second time. Read it
    // without re-declaring when the node already has it.
    stage_log(read_parameter(node, "stage_event_log_path"), read_capacity(node))
  {}

  static std::size_t read_capacity(rclcpp::Node & node)
  {
    const auto name = std::string("stage_event_queue_capacity");
    std::int64_t value = runtime_history::StageEventLog::kDefaultCapacity;
    if (node.has_parameter(name)) {
      value = node.get_parameter(name).as_int();
    } else {
      value = node.declare_parameter<std::int64_t>(
        name, runtime_history::StageEventLog::kDefaultCapacity);
    }
    if (value < 1 || value > 1000000) {
      throw std::invalid_argument("stage_event_queue_capacity must be in [1, 1000000]");
    }
    return static_cast<std::size_t>(value);
  }

  static std::optional<runtime_capabilities::Manifest> load_capabilities(
    const std::string & path)
  {
    if (path.empty()) {
      // No manifest configured: keep the built-in list rather than refusing
      // every workflow, which is what an empty manifest would do.
      return std::nullopt;
    }
    return runtime_capabilities::Manifest::load(path);
  }

  static std::string read_parameter(rclcpp::Node & node, const std::string & name)
  {
    if (node.has_parameter(name)) {
      return node.get_parameter(name).as_string();
    }
    return node.declare_parameter<std::string>(name, "");
  }

  // Gateway stages are emitted from here so the admission and dispatch
  // boundaries show up in the same RuntimeEvent v2 file the executor and the
  // bridge already write. No new format, no new tracing backend.
  void emit_stage(
    const std::string & trace_id, const std::string & stage,
    const std::uint64_t duration_ns = 0, const std::string & extra_json = "{}")
  {
    if (!stage_log.enabled() || trace_id.empty()) {
      return;
    }
    runtime_history::StageEvent event;
    event.trace_id = trace_id;
    event.source_node = "runtime_gateway";
    event.stage = stage;
    event.event_name = stage;
    event.event_type = "gateway";
    event.duration_ns = duration_ns;
    event.extra_json = extra_json;
    stage_log.emit(event);
  }

  // Admission duration for one submit, so the report can print it without the
  // gateway knowing anything about percentiles.
  void emit_admission_stage(
    const SubmitWorkflowRequest & request, const std::chrono::steady_clock::time_point started)
  {
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started).count();
    // The trace key is task_id, not request_id: task_executor and device_bridge
    // both trace on task_id, so any other key would leave the admission,
    // dispatch and ACK marks in different traces and the report would have
    // nothing to pair. request_id stays in extra_json for correlation.
    emit_stage(
      request.task_id(), "gateway_admission", static_cast<std::uint64_t>(elapsed),
      "{\"workflow_id\":" + runtime_history::json_quote(request.workflow_id()) +
      ",\"request_id\":" + runtime_history::json_quote(request.request_id()) + "}");
  }

  struct ResolveResult
  {
    bool ok{false};
    bool fatal{false};
    std::string state;
    std::string message;
  };

  // Applies an explicit operator decision to an uncertain row. The payload is
  // rebuilt from the stored identity so the fingerprint matches by
  // construction; nothing is dispatched to the device.
  ResolveResult resolve(
    const std::string & request_id, const std::string & state,
    const std::string & message)
  {
    ResolveResult result{false, false, state, message};
    std::optional<runtime_history::IdempotencyRecord> stored;
    try {
      stored = store.get_idempotency(request_id);
    } catch (const std::exception & error) {
      result.fatal = true;
      result.message = error.what();
      return result;
    }
    if (!stored) {
      result.state = "NOT_FOUND";
      result.message = "no durable record for this request_id";
      return result;
    }
    if (is_terminal_state(stored->state)) {
      result.state = stored->state;
      result.message = "request already has a terminal outcome";
      return result;
    }
    try {
      result.ok = durable.resolve_uncertain(
        request_id, stored->fingerprint, state, 0, message, now_ns());
    } catch (const std::exception & error) {
      result.fatal = true;
      result.message = error.what();
      return result;
    }
    if (!result.ok) {
      result.message = "the stored row could not be updated";
      return result;
    }
    {
      const std::lock_guard<std::mutex> lock(mutex);
      registry.transition(request_id, parse_state(state).value_or(RequestState::kAborted), 0, 0,
        message);
    }
    result.state = state;
    return result;
  }

  bool dispatch_cancel(const std::string & request_id, const GoalHandle::SharedPtr & handle)
  {
    {
      const std::lock_guard<std::mutex> lock(mutex);
      const auto goal = goals.find(request_id);
      if (goal == goals.end() || goal->second.cancel_dispatched) {
        return true;
      }
      goal->second.cancel_dispatched = true;
      goal->second.cancel_failed = false;
      ++cancel_dispatches;
    }
    try {
      action_client->async_cancel_goal(handle);
    } catch (const std::exception & error) {
      const std::lock_guard<std::mutex> lock(mutex);
      const auto goal = goals.find(request_id);
      if (goal != goals.end()) {
        goal->second.cancel_dispatched = false;
        goal->second.cancel_failed = true;
        registry.settle(
          request_id, RequestState::kCancelFailed,
          robot_task_interfaces::error_code::kGatewayCancelFailed, error.what());
      }
      changed.notify_all();
      return false;
    }
    changed.notify_all();
    return true;
  }

  // Records a terminal rejection in both the cache and the durable ledger, so
  // a rejected request is not admitted again after a restart.
  // A request rejected here never reaches the executor, so it produced no
  // TaskEvent and left no row: the success rate was computed over
  // successful-to-start runs only and could only be biased upward. Recording the
  // terminal outcome at the point of rejection is what closes that gap.
  void record_rejected(
    const RequestRecord & payload, const std::string & state,
    const std::uint16_t error_code, const std::string & message)
  {
    runtime_history::TaskRecord record;
    record.task_id = payload.task_id;
    record.request_id = payload.request_id;
    record.workflow_id = payload.workflow_id;
    record.target_id = payload.target_id;
    // ABORTED and outcome 4: the request ended without running. It uses a value
    // outside the four action outcomes so GetTask can report REJECTED again
    // rather than presenting a rejected request as a safe stop the device
    // performed.
    record.action_status = 2;
    record.outcome = kRejectedOutcome;
    record.error_code = error_code;
    record.duration_ms = 0;
    record.message = message;
    record.completed_at_ns = now_ns();
    try {
      if (!store.insert(record)) {
        RCLCPP_WARN(
          logger, "rejected request %s already had a history row",
          payload.request_id.c_str());
      }
    } catch (const std::exception & error) {
      RCLCPP_ERROR(
        logger, "failed to record rejected request %s: %s",
        payload.request_id.c_str(), error.what());
    }
  }

  void reject(
    const RequestRecord & payload, const std::string & state, const std::uint16_t error_code,
    const std::string & message)
  {
    registry.settle(
      payload.request_id, parse_state(state).value_or(RequestState::kAborted), error_code,
      message);
    if (!durable.complete(payload, state, 0, error_code, message, now_ns())) {
      RCLCPP_ERROR(
        logger, "failed to persist durable %s request_id=%s", state.c_str(),
        payload.request_id.c_str());
    }
    record_rejected(payload, state, error_code, message);
  }

  runtime_history::Store & store;
  runtime_history::Store::Reader reader;
  std::string capabilities_path;
  std::optional<runtime_capabilities::Manifest> capabilities;
  DurableIdempotency durable;
  RequestRegistry registry;
  rclcpp_action::Client<ExecuteWorkflow>::SharedPtr action_client;
  std::function<void()> before_send;
  std::function<void()> before_cancel_lookup;
  std::function<void()> before_cancel_dispatch;
  rclcpp::Logger logger;
  runtime_history::StageEventLog stage_log;
  mutable std::mutex mutex;
  std::condition_variable changed;
  std::unordered_map<std::string, PendingGoal> goals;
  bool stopping{false};
  std::size_t cancel_dispatches{0};
};

GatewayService::GatewayService(
  rclcpp::Node & node, runtime_history::Store & store,
  std::function<void()> before_send,
  std::function<void()> before_cancel_lookup,
  std::function<void()> before_cancel_dispatch)
: state_(std::make_shared<State>(
      node, store, std::move(before_send), std::move(before_cancel_lookup),
      std::move(before_cancel_dispatch)))
{}

GatewayService::~GatewayService() = default;

grpc::Status GatewayService::SubmitWorkflow(
  grpc::ServerContext *, const SubmitWorkflowRequest * request, SubmitWorkflowReply * reply)
{
  {
    const std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping) {
      return {grpc::StatusCode::UNAVAILABLE, "gateway is shutting down"};
    }
  }
  if (!valid(*request)) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "required fields and timeout_ms must be valid"};
  }
  const auto admission_started = std::chrono::steady_clock::now();
  const RequestRecord initial{
    request->request_id(), request->task_id(), request->target_id(), request->workflow_id(),
    request->timeout_ms(), RequestState::kSubmitting, 0, 0, ""};

  // Live duplicates are handled by the in-memory registry so an in-flight
  // retry still reports its real state instead of an unknown one.
  const auto inserted = state_->registry.insert(initial);
  if (inserted == InsertResult::DUPLICATE) {
    fill_submit(*state_->registry.get_by_request_id(request->request_id()), reply);
    return grpc::Status::OK;
  }
  if (inserted == InsertResult::CONFLICT) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "request_id conflicts with an existing request"};
  }
  if (inserted == InsertResult::CAPACITY) {
    // The in-memory cache is full, but the durable ledger can still replay a
    // known request; an unknown one is refused rather than risked.
    const auto known = state_->durable.lookup(request->request_id());
    if (known) {
      fill_durable(*known, *request, reply);
      return grpc::Status::OK;
    }
    return {grpc::StatusCode::RESOURCE_EXHAUSTED, "request registry capacity reached"};
  }

  // A live duplicate already returned above, so reaching this point means a
  // new dispatch. `task_id` is the history primary key: a reused one would
  // silently drop the new terminal record and make GetTask answer with the
  // older run. The in-memory check is bounded and forgets on restart; the
  // recorded row is what actually decides.
  try {
    if (state_->store.get(request->task_id()).has_value()) {
      state_->registry.erase(request->request_id());
      return {grpc::StatusCode::INVALID_ARGUMENT,
        "task_id already belongs to a recorded task"};
    }
  } catch (const std::exception & error) {
    state_->registry.erase(request->request_id());
    return {grpc::StatusCode::UNAVAILABLE, error.what()};
  }

  // The registry is bounded and forgets on restart, so only the durable ledger
  // can stop a replay from reaching the device.
  const auto admission = state_->durable.admit(initial, now_ns());
  if (admission.decision == IdempotencyDecision::UNAVAILABLE) {
    // The reservation must not outlive a failed admission: it carries this
    // payload's fingerprint, and a later retry of the authoritative request
    // would then be compared against it and rejected as a conflict.
    state_->registry.erase(request->request_id());
    return {grpc::StatusCode::UNAVAILABLE, admission.message};
  }
  if (admission.decision == IdempotencyDecision::CONFLICT) {
    state_->registry.erase(request->request_id());
    return {grpc::StatusCode::INVALID_ARGUMENT, "request_id conflicts with a durable request"};
  }
  if (admission.decision == IdempotencyDecision::UNCERTAIN) {
    // A crash between admission and dispatch leaves the outcome unknown: never
    // guess that a redispatch is safe.
    state_->registry.settle(
      request->request_id(), RequestState::kUncertain,
      admission.error_code == 0 ? 409 : admission.error_code,
      admission.message.empty() ? "prior dispatch outcome unknown" : admission.message);
    fill_submit(*state_->registry.get_by_request_id(request->request_id()), reply);
    return grpc::Status::OK;
  }
  if (admission.decision == IdempotencyDecision::REPLAY) {
    state_->registry.transition(
      request->request_id(), parse_state(admission.state).value_or(RequestState::kUncertain),
      admission.outcome, admission.error_code, admission.message);
    fill_submit(*state_->registry.get_by_request_id(request->request_id()), reply);
    return grpc::Status::OK;
  }

  if (!workflow_allowed(state_->capabilities, request->workflow_id())) {
    state_->reject(
      initial, "REJECTED", robot_task_interfaces::error_code::kGatewayNotAllowlisted,
      "workflow is not allowlisted");
    fill_submit(*state_->registry.get_by_request_id(request->request_id()), reply);
    return grpc::Status::OK;
  }
  if (!state_->action_client->wait_for_action_server(0s)) {
    state_->reject(
      initial, "REJECTED", robot_task_interfaces::error_code::kGatewayUnavailable,
      "orchestrator unavailable");
    return {grpc::StatusCode::UNAVAILABLE, "orchestrator unavailable"};
  }

  {
    const std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping) {
      state_->reject(
        initial, "REJECTED", robot_task_interfaces::error_code::kGatewayUnavailable,
        "gateway is shutting down");
      return {grpc::StatusCode::UNAVAILABLE, "gateway is shutting down"};
    }
    state_->goals.emplace(request->request_id(), State::PendingGoal{nullptr, initial});
  }

  ExecuteWorkflow::Goal goal;
  goal.request_id = request->request_id();
  goal.workflow_id = request->workflow_id();
  goal.task_id = request->task_id();
  goal.target_id = request->target_id();
  goal.allowed_duration.sec = static_cast<std::int32_t>(request->timeout_ms() / 1000);
  goal.allowed_duration.nanosec = static_cast<std::uint32_t>((request->timeout_ms() % 1000) *
    1000000);

  const std::weak_ptr<State> weak_state = state_;
  rclcpp_action::Client<ExecuteWorkflow>::SendGoalOptions options;
  options.goal_response_callback =
    [weak_state, request_id = request->request_id()](const GoalHandle::SharedPtr handle) {
      if (const auto state = weak_state.lock()) {
        bool cancel = false;
        if (handle) {
          {
            const std::lock_guard<std::mutex> lock(state->mutex);
            const auto goal = state->goals.find(request_id);
            if (goal == state->goals.end()) {
              return;
            }
            goal->second.pending = false;
            goal->second.handle = handle;
            cancel = state->stopping || goal->second.cancel_requested;
            state->registry.transition(
              request_id, cancel ? RequestState::kCanceling : RequestState::kRunning, 0, 0,
              cancel ? "cancel requested" : "accepted");
          }
          state->changed.notify_all();
          if (cancel) {
            state->dispatch_cancel(request_id, handle);
          }
        } else {
          RequestRecord payload;
          bool rejected = false;
          {
            const std::lock_guard<std::mutex> lock(state->mutex);
            const auto goal = state->goals.find(request_id);
            if (goal != state->goals.end()) {
              goal->second.pending = false;
              payload = goal->second.payload;
              state->goals.erase(goal);
              rejected = true;
            }
          }
          if (rejected && !payload.request_id.empty()) {
            // A rejection is terminal. Persisting only the in-memory copy made a
            // restarted gateway see the request as UNCERTAIN instead of refused.
            if (!state->durable.complete(
                payload, "REJECTED", 0,
                robot_task_interfaces::error_code::kGatewayNotAllowlisted,
                "goal rejected", now_ns()))
            {
              RCLCPP_ERROR(
                state->logger, "failed to persist durable rejection request_id=%s",
                request_id.c_str());
            }
            const std::lock_guard<std::mutex> lock(state->mutex);
            state->registry.settle(
              request_id, RequestState::kRejected,
              robot_task_interfaces::error_code::kGatewayNotAllowlisted, "goal rejected");
          }
          state->changed.notify_all();
        }
      }
    };
  options.result_callback =
    [weak_state, request_id = request->request_id()](const GoalHandle::WrappedResult & result) {
      if (const auto state = weak_state.lock()) {
        std::uint8_t outcome = ExecuteWorkflow::Result::SAFE_STOP;
        std::uint16_t error_code = robot_task_interfaces::error_code::kGatewayCancelFailed;
        std::string message = "workflow result unavailable";
        if (result.result) {
          outcome = result.result->outcome;
          error_code = result.result->error_code;
          message = result.result->message;
        }
        RequestRecord payload;
        {
          const std::lock_guard<std::mutex> lock(state->mutex);
          state->registry.settle(
            request_id, parse_state(state_for_outcome(outcome)).value_or(
              RequestState::kAborted), error_code, message);
          // Capture the admitted payload before the goal is erased.
          const auto goal = state->goals.find(request_id);
          if (goal != state->goals.end()) {
            payload = goal->second.payload;
          }
          state->goals.erase(request_id);
        }
        // Durable terminal result: the next retry replays it without dispatch.
        const auto terminal = payload.request_id.empty() ? false : state->durable.complete(
          payload, state_for_outcome(outcome), outcome, error_code, message, now_ns());
        if (!terminal) {
          RCLCPP_ERROR(
            state->logger, "failed to persist durable terminal result request_id=%s",
            request_id.c_str());
        }
        state->changed.notify_all();
      }
    };

  std::shared_future<GoalHandle::SharedPtr> future;
  try {
    if (state_->before_send) {
      state_->before_send();
    }
    RCLCPP_INFO(
      state_->logger, "Dispatching ExecuteWorkflow Goal request_id=%s task_id=%s",
      request->request_id().c_str(), request->task_id().c_str());
    // Admission is bounded here: the durable row is written above, and the
    // dispatch starts now. The stage separates the two for the report.
    state_->emit_admission_stage(*request, admission_started);
    state_->emit_stage(
      request->task_id(), "gateway_dispatch", 0,
      "{\"workflow_id\":" + runtime_history::json_quote(request->workflow_id()) +
      ",\"request_id\":" + runtime_history::json_quote(request->request_id()) + "}");
    future = state_->action_client->async_send_goal(goal, options);
  } catch (const std::exception & error) {
    {
      const std::lock_guard<std::mutex> lock(state_->mutex);
      state_->goals.erase(request->request_id());
      state_->registry.settle(
        request->request_id(), RequestState::kRejected,
        robot_task_interfaces::error_code::kGatewayUnavailable, error.what());
    }
    // The goal never reached the orchestrator, so this rejection is final.
    state_->durable.complete(
        initial, "REJECTED", 0,
        robot_task_interfaces::error_code::kGatewayUnavailable, error.what(), now_ns());
    state_->changed.notify_all();
    return {grpc::StatusCode::UNAVAILABLE, error.what()};
  }
  if (future.wait_for(500ms) != std::future_status::ready) {
    GoalHandle::SharedPtr late_handle;
    {
      const std::lock_guard<std::mutex> lock(state_->mutex);
      const auto pending = state_->goals.find(request->request_id());
      if (pending != state_->goals.end()) {
        const bool already_canceling = pending->second.cancel_requested;
        pending->second.cancel_requested = true;
        late_handle = pending->second.handle;
        if (!already_canceling) {
          state_->registry.settle(
            request->request_id(), RequestState::kTimedOut,
            robot_task_interfaces::error_code::kGatewayGoalResponseTimeout,
            "goal response exceeded 500ms");
        }
      }
    }
    if (late_handle) {
      state_->dispatch_cancel(request->request_id(), late_handle);
    }
    return {grpc::StatusCode::DEADLINE_EXCEEDED, "goal response exceeded 500ms"};
  }
  const auto handle = future.get();
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    state_->changed.wait_for(
      lock, 50ms, [&]() {
        const auto pending = state_->goals.find(request->request_id());
        return pending == state_->goals.end() || !pending->second.pending;
      });
  }
  const auto current = state_->registry.get_by_request_id(request->request_id()).value();
  fill_submit(current, reply);
  reply->set_accepted(handle != nullptr);
  if (!handle) {
    reply->set_state("REJECTED");
    reply->set_error_code(robot_task_interfaces::error_code::kGatewayNotAllowlisted);
    reply->set_error_layer(
      layer_value(robot_task_interfaces::error_code::kGatewayNotAllowlisted));
    reply->set_message("goal rejected");
  }
  return grpc::Status::OK;
}

grpc::Status GatewayService::CancelWorkflow(
  grpc::ServerContext *, const CancelWorkflowRequest * request, CancelWorkflowReply * reply)
{
  if (request->request_id().empty()) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "request_id is required"};
  }
  const auto record = state_->registry.get_by_request_id(request->request_id());
  if (!record) {
    reply->set_state("NOT_FOUND");
    reply->set_message("request not found");
    return grpc::Status::OK;
  }
  if (state_->before_cancel_lookup) {
    state_->before_cancel_lookup();
  }
  GoalHandle::SharedPtr handle;
  {
    const std::lock_guard<std::mutex> lock(state_->mutex);
    const auto value = state_->goals.find(request->request_id());
    if (value != state_->goals.end()) {
      value->second.cancel_requested = true;
      handle = value->second.handle;
      state_->registry.transition(
        request->request_id(), RequestState::kCanceling, record->outcome,
        record->error_code, "cancel requested");
    }
  }
  if (!handle) {
    const auto latest = state_->registry.get_by_request_id(request->request_id());
    if (!latest) {
      reply->set_state("NOT_FOUND");
      reply->set_message("request not found");
      return grpc::Status::OK;
    }
    if (latest->state != RequestState::kCanceling) {
      reply->set_state(std::string(to_string(latest->state)));
      reply->set_outcome(latest->outcome);
      reply->set_error_code(latest->error_code);
      reply->set_error_layer(layer_value(latest->error_code));
      reply->set_message(latest->message);
      return grpc::Status::OK;
    }
  }
  if (handle) {
    if (state_->before_cancel_dispatch) {
      state_->before_cancel_dispatch();
    }
    if (!state_->dispatch_cancel(request->request_id(), handle)) {
      return {grpc::StatusCode::INTERNAL, "failed to dispatch workflow cancel"};
    }
    const auto latest = state_->registry.get_by_request_id(request->request_id());
    if (latest && !active(*latest)) {
      reply->set_state(std::string(to_string(latest->state)));
      reply->set_outcome(latest->outcome);
      reply->set_error_code(latest->error_code);
      reply->set_error_layer(layer_value(latest->error_code));
      reply->set_message(latest->message);
      return grpc::Status::OK;
    }
  }
  reply->set_accepted(true);
  reply->set_state("CANCELING");
  reply->set_message("cancel requested");
  return grpc::Status::OK;
}

grpc::Status GatewayService::GetTask(
  grpc::ServerContext *, const GetTaskRequest * request, TaskRecord * reply)
{
  if (request->task_id().empty()) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "task_id is required"};
  }
  const auto memory = state_->registry.get_by_task_id(request->task_id());
  if (memory && active(*memory)) {
    fill_task(*memory, reply);
    return grpc::Status::OK;
  }
  try {
    const auto stored = state_->store.get(request->task_id());
    if (!stored) {
      if (memory) {
        fill_task(*memory, reply);
        return grpc::Status::OK;
      }
      reply->set_task_id(request->task_id());
      reply->set_state("NOT_FOUND");
      return grpc::Status::OK;
    }
    reply->set_found(true);
    reply->set_task_id(stored->task_id);
    reply->set_request_id(stored->request_id);
    reply->set_workflow_id(stored->workflow_id);
    reply->set_goal_id(stored->goal_id);
    reply->set_target_id(stored->target_id);
    reply->set_state(state_for_outcome(stored->outcome));
    reply->set_action_status(stored->action_status);
    reply->set_outcome(stored->outcome);
    reply->set_error_code(stored->error_code);
    reply->set_duration_ms(stored->duration_ms);
    reply->set_message(stored->message);
    reply->set_completed_at_ns(stored->completed_at_ns);
    return grpc::Status::OK;
  } catch (const std::exception & error) {
    return {grpc::StatusCode::INTERNAL, error.what()};
  }
}

grpc::Status GatewayService::ResolveUncertain(
  grpc::ServerContext *, const ResolveUncertainRequest * request,
  ResolveUncertainReply * reply)
{
  if (request->request_id().empty()) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "request_id is required"};
  }
  if (!is_terminal_state(request->state())) {
    return {grpc::StatusCode::INVALID_ARGUMENT,
      "state must be a terminal outcome: COMPLETED, CANCELED, SAFE_STOP, "
      "DEVICE_FAULT, ABORTED or REJECTED"};
  }

  // The ledger is the authority. A missing row, an already-terminal row and a
  // write that did not apply are reported distinctly instead of collapsing
  // into one failure, and nothing is redispatched to the device.
  const auto resolved = state_->resolve(
    request->request_id(), request->state(), request->message());
  if (resolved.fatal) {
    return {grpc::StatusCode::UNAVAILABLE, resolved.message};
  }
  reply->set_resolved(resolved.ok);
  reply->set_state(resolved.state);
  reply->set_message(resolved.message);
  return grpc::Status::OK;
}

grpc::Status GatewayService::GetStats(
  grpc::ServerContext *, const GetStatsRequest *, RuntimeStats * reply)
{
  try {
    const auto stats = state_->reader.stats();
    reply->set_has_data(stats.has_data);
    reply->set_sample_count(stats.sample_count);
    for (const auto count : stats.outcome_counts) {
      reply->add_outcome_counts(count);
    }
    reply->set_p50_ms(stats.p50_ms);
    reply->set_p95_ms(stats.p95_ms);
    reply->set_p99_ms(stats.p99_ms);
    reply->set_max_ms(stats.max_ms);
    reply->set_has_failure_data(stats.has_failure_data);
    reply->set_failure_count(stats.failure_count);
    reply->set_failure_p50_ms(stats.failure_p50_ms);
    reply->set_failure_p95_ms(stats.failure_p95_ms);
    reply->set_failure_p99_ms(stats.failure_p99_ms);
    reply->set_failure_max_ms(stats.failure_max_ms);
    reply->set_rejected_count(stats.rejected_count);
    reply->set_state(stats.has_data ? "AVAILABLE" : "EMPTY");
    return grpc::Status::OK;
  } catch (const std::exception & error) {
    return {grpc::StatusCode::INTERNAL, error.what()};
  }
}

grpc::Status GatewayService::ListCapabilities(
  grpc::ServerContext *, const ListCapabilitiesRequest *, CapabilitiesReply * reply)
{
  const auto & capabilities = state_->capabilities;
  if (!capabilities.has_value()) {
    // No manifest: report the built-in allowlist that is actually enforced and
    // mark it unavailable, rather than answering with an empty set that would
    // read like "nothing may run".
    reply->set_available(false);
    reply->set_source_path(state_->capabilities_path);
    reply->set_message("no capability manifest loaded; built-in workflow allowlist in use");
    for (const char * id : {"single_task", "ready_then_task"}) {
      auto * workflow = reply->add_workflows();
      workflow->set_id(id);
      workflow->set_requires_ready(true);
    }
    return grpc::Status::OK;
  }
  const auto & manifest = *capabilities;
  reply->set_available(true);
  reply->set_source_path(state_->capabilities_path);
  reply->set_message("capability manifest");
  reply->mutable_limits()->set_max_duration_ms(
    static_cast<std::uint64_t>(manifest.limits().max_duration_ms));
  reply->mutable_limits()->set_max_steps(
    static_cast<std::uint64_t>(manifest.limits().max_steps));
  for (const auto & entry : manifest.workflows()) {
    auto * workflow = reply->add_workflows();
    workflow->set_id(entry.id);
    workflow->set_requires_ready(entry.requires_ready);
    for (const auto & step : entry.steps) {
      workflow->add_steps(step);
    }
  }
  for (const auto & target_id : manifest.target_ids()) {
    auto * target = reply->add_targets();
    target->set_id(target_id);
    const auto argument = manifest.target_argument(target_id);
    target->set_argument(argument ? *argument : 0);
  }
  for (const auto & command : manifest.commands()) {
    auto * entry = reply->add_commands();
    entry->set_opcode(command.opcode);
    entry->set_name(command.name);
    for (const auto argument : command.arguments) {
      entry->add_arguments(argument);
    }
    entry->set_max_duration_ms(static_cast<std::uint64_t>(command.max_duration_ms));
  }
  return grpc::Status::OK;
}

void GatewayService::stop_accepting()
{
  const std::lock_guard<std::mutex> lock(state_->mutex);
  state_->stopping = true;
}

std::size_t GatewayService::prune_durable()
{
  return state_->durable.prune(now_ns());
}

void GatewayService::cancel_active()
{
  std::vector<std::pair<std::string, GoalHandle::SharedPtr>> handles;
  {
    const std::lock_guard<std::mutex> lock(state_->mutex);
    state_->stopping = true;
    for (auto & [request_id, goal] : state_->goals) {
      goal.cancel_requested = true;
      state_->registry.transition(
        request_id, RequestState::kCanceling, 0, 0, "shutdown cancel requested");
      if (goal.handle && !goal.cancel_dispatched) {
        handles.emplace_back(request_id, goal.handle);
      }
    }
  }
  for (const auto & [request_id, handle] : handles) {
    (void)state_->dispatch_cancel(request_id, handle);
  }
  std::unique_lock<std::mutex> lock(state_->mutex);
  const bool drained = state_->changed.wait_for(
    lock, kCancelActiveTimeout, [this]() {
      for (const auto & [request_id, goal] : state_->goals) {
        (void)request_id;
        if (!goal.cancel_failed) {
          return false;
        }
      }
      return true;
    });
  if (!drained) {
    std::string request_ids;
    for (const auto & [request_id, goal] : state_->goals) {
      (void)goal;
      if (!request_ids.empty()) {
        request_ids += ",";
      }
      request_ids += request_id;
    }
    lock.unlock();
    throw std::runtime_error("timed out waiting for workflow cancellation: " + request_ids);
  }
  for (const auto & [request_id, goal] : state_->goals) {
    if (goal.cancel_failed) {
      throw std::runtime_error("failed to dispatch cancel for request " + request_id);
    }
  }
}

void GatewayService::clear()
{
  state_->registry.clear();
}

std::size_t GatewayService::active_request_count() const {return state_->registry.size();}

std::size_t GatewayService::cancel_dispatch_count() const
{
  const std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->cancel_dispatches;
}

runtime_history::StageEventLog::Stats GatewayService::stage_event_stats() const
{
  return state_->stage_log.stats();
}

}  // namespace runtime_gateway
