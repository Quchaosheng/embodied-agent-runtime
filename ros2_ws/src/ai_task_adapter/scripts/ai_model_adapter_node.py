#!/usr/bin/env python3
"""Submit an allowlisted ExecuteWorkflow goal selected by an OpenAI-compatible model."""

from __future__ import annotations

from dataclasses import dataclass
import json
import math
import os
from pathlib import Path
import sys
import time

module_dir = Path(__file__).resolve().parent
source_module_dir = module_dir.parent / 'ai_task_adapter'
sys.path.insert(0, str(source_module_dir if source_module_dir.is_dir() else module_dir))

from action_msgs.msg import GoalStatus  # noqa: E402
from capabilities import (  # noqa: E402
    CapabilityManifestError,
    load_capability_manifest,
)
from exit_codes import (  # noqa: E402
    EXIT_ACCEPTANCE_CANCELED,
    EXIT_ACCEPTANCE_UNCONFIRMED,
    EXIT_CLARIFICATION,
    EXIT_FAILED,
    EXIT_OK,
    EXIT_REFUSED,
    EXIT_REJECTED,
)
from model_contract import (  # noqa: E402
    ModelPlanError,
    OUTCOME_CLARIFICATION,
    OUTCOME_PLAN,
    OUTCOME_REFUSE,
    parse_model_response,
)
from model_runtime import (  # noqa: E402
    BackendResult,
    FaultInjectingBackend,
    make_request_context,
    MockBackend,
    ModelAdmission,
    ModelRecorder,
    ModelRuntimeErrorCode,
    ModelRuntimeMetrics,
    OpenAICompatibleBackend,
    ReplayBackend,
)
from plan_validation import (  # noqa: E402
    belief_report,
    build_replan_request,
    DeviceBelief,
    dry_run_report,
    PlanValidationError,
    PlanValidator,
)

import rclpy  # noqa: E402
from rclpy.action import ActionClient  # noqa: E402
from rclpy.node import Node  # noqa: E402
from robot_task_interfaces.action import ExecuteWorkflow  # noqa: E402
from robot_task_interfaces.msg import DeviceState  # noqa: E402

# The exit status distinguishes the ways a dispatch can end, because they call
# for different operator action: a rejected request is a client mistake, a
# cancelled one is known to be stopped, and an unconfirmed one may still be
# running on the device. A refusal and a clarification are successful answers
# from the model, not plan failures, and get their own statuses. The constants
# live in exit_codes so the resident service reports the same outcomes.
MAX_REPLANS_LIMIT = 5


@dataclass(frozen=True)
class _AttemptOutcome:
    exit_code: int
    retry_prompt: str = ''


class AiModelAdapterNode(Node):

    def __init__(self) -> None:
        super().__init__('ai_model_adapter')
        self._request = self.declare_parameter('request', 'Go to dock_a.').value
        self._request_id = self.declare_parameter('request_id', 'model_demo_1').value
        self._task_id = self.declare_parameter('task_id', 'model_task_1').value
        self._mode = self.declare_parameter('mode', 'disabled').value
        self._api_style = self.declare_parameter('api_style', 'chat_completions').value
        self._endpoint = self.declare_parameter('model_endpoint', '').value
        self._model_name = self.declare_parameter('model_name', '').value
        self._api_key_env = self.declare_parameter(
            'api_key_env', 'OPENAI_API_KEY'
        ).value
        self._timeout_sec = float(
            self.declare_parameter('model_timeout_sec', 10.0).value
        )
        self._observation_timestamp_ns = int(
            self.declare_parameter('observation_timestamp_ns', 0).value
        )
        self._observation_ttl_ms = int(
            self.declare_parameter('observation_ttl_ms', 3000).value
        )
        self._inference_deadline_ms = int(
            self.declare_parameter('inference_deadline_ms', 2500).value
        )
        self._server_wait_sec = float(
            self.declare_parameter('action_server_wait_sec', 2.0).value
        )
        self._output_version = self.declare_parameter(
            'model_output_version', 'workflow-plan/v1'
        ).value
        self._record_path = self.declare_parameter('model_record_path', '').value
        self._replay_path = self.declare_parameter('model_replay_path', '').value
        self._metrics_path = self.declare_parameter('model_metrics_path', '').value
        self._fault_mode = self.declare_parameter('model_fault_mode', 'none').value
        self._mock_response = self.declare_parameter(
            'mock_response',
            '{"workflow_id":"single_task","target_id":"dock_a","duration_ms":1000}',
        ).value
        self._admission = ModelAdmission(
            dedup_window_ms=int(
                self.declare_parameter('model_dedup_window_ms', 5000).value
            ),
            failure_window_ms=int(
                self.declare_parameter('model_failure_window_ms', 30000).value
            ),
            max_failures=int(
                self.declare_parameter('model_failure_storm_count', 3).value
            ),
            max_future_skew_ms=int(
                self.declare_parameter('observation_max_future_skew_ms', 100).value
            ),
            # Without a path the failure window is per process, i.e. per
            # invocation for this tool, so the storm threshold never triggers.
            failure_state_path=(
                self.declare_parameter('model_failure_state_path', '').value or None
            ),
        )
        self._metrics = ModelRuntimeMetrics()
        self._action_timeout_sec = float(
            self.declare_parameter('action_result_timeout_sec', 15.0).value
        )
        self._max_duration_ms = int(
            self.declare_parameter('max_duration_ms', 5000).value
        )
        self._workflows = list(
            self.declare_parameter(
                'workflow_ids', ['single_task', 'ready_then_task']
            ).value
        )
        self._targets = list(
            self.declare_parameter('targets', ['dock_a', 'home']).value
        )
        self._max_plan_steps = int(
            self.declare_parameter('max_plan_steps', 1).value
        )
        self._dry_run = bool(self.declare_parameter('dry_run', False).value)
        self._max_replans = int(self.declare_parameter('max_replans', 1).value)
        self._device_state_topic = self.declare_parameter(
            'device_state_topic', 'device_state'
        ).value
        self._device_state_ttl_ms = int(
            self.declare_parameter('device_state_ttl_ms', 3000).value
        )
        self._require_device_state = bool(
            self.declare_parameter('require_device_state', True).value
        )
        self._late_acceptance_grace_sec = float(
            self.declare_parameter('late_acceptance_grace_sec', 3.0).value
        )
        if (
            not math.isfinite(self._late_acceptance_grace_sec)
            or self._late_acceptance_grace_sec < 0
            or self._late_acceptance_grace_sec > 60
        ):
            raise ValueError('late_acceptance_grace_sec must be in [0, 60]')

        requires_ready: dict[str, bool] = {
            workflow_id: True for workflow_id in self._workflows
        }
        target_arguments: dict[str, int] = {}
        capabilities_file = self.declare_parameter('capabilities_file', '').value
        if capabilities_file:
            try:
                manifest = load_capability_manifest(capabilities_file)
            except CapabilityManifestError as error:
                raise ValueError(str(error)) from error
            # The manifest is the single allowlist source: workflows, targets,
            # duration bound, step bound and declared preconditions all come
            # from it, so the schema offered to the model cannot drift from
            # what the runtime will accept.
            self._workflows = list(manifest.workflows)
            self._targets = list(manifest.targets)
            self._max_duration_ms = manifest.max_duration_ms
            self._max_plan_steps = manifest.max_steps
            requires_ready = dict(manifest.requires_ready)
            target_arguments = dict(manifest.target_arguments)
        elif self._max_plan_steps > 1:
            # Without a manifest every configured workflow is assumed to
            # require readiness; there is no richer precondition to read.
            pass
        self._validator = None
        if (
            self._workflows
            and self._targets
            and self._max_duration_ms > 0
            and self._max_plan_steps > 0
        ):
            self._validator = PlanValidator(
                workflows=self._workflows,
                targets=self._targets,
                max_duration_ms=self._max_duration_ms,
                max_steps=self._max_plan_steps,
                requires_ready=requires_ready,
                target_arguments=target_arguments,
            )
        self._device_belief: DeviceBelief | None = None
        self._device_state_subscription = None
        if self._device_state_topic:
            self._device_state_subscription = self.create_subscription(
                DeviceState,
                self._device_state_topic,
                self._on_device_state,
                10,
            )
        self._client = ActionClient(self, ExecuteWorkflow, 'execute_workflow')
        self._awaiting_acceptance = False
        self._late_acceptance_handled = False

    def _on_device_state(self, message: DeviceState) -> None:
        self._device_belief = DeviceBelief(
            mode=int(message.mode),
            fault_code=int(message.fault_code),
            last_command_id=int(message.last_command_id),
            device_id=str(message.device_id),
            observed_at_ns=time.monotonic_ns(),
        )

    def _validate_configuration(self) -> int | None:
        if self._mode not in {'openai_compatible', 'mock', 'replay'}:
            self.get_logger().error(
                'mode must be openai_compatible, mock, or replay; '
                'model calls are disabled by default'
            )
            return 2
        if not self._request or not self._request_id or not self._task_id:
            self.get_logger().error(
                'request, request_id, and task_id must not be empty'
            )
            return 2
        if (
            not math.isfinite(self._timeout_sec)
            or not math.isfinite(self._action_timeout_sec)
            or self._timeout_sec <= 0
            or self._action_timeout_sec <= 0
        ):
            self.get_logger().error('positive model and action timeouts are required')
            return 2
        if self._mode == 'openai_compatible' and (
            not self._endpoint or not self._model_name
        ):
            self.get_logger().error('model_endpoint and model_name are required')
            return 2
        if self._mode == 'replay' and not self._replay_path:
            self.get_logger().error('model_replay_path is required in replay mode')
            return 2
        if self._max_duration_ms <= 0 or not self._workflows or not self._targets:
            self.get_logger().error(
                'max_duration_ms and non-empty allowlists are required'
            )
            return 2
        if not math.isfinite(self._server_wait_sec) or self._server_wait_sec <= 0:
            self.get_logger().error('action_server_wait_sec must be positive')
            return 2
        if self._observation_ttl_ms <= 0 or self._inference_deadline_ms <= 0:
            self.get_logger().error(
                'observation TTL and inference deadline must be positive'
            )
            return 2
        if self._max_plan_steps <= 0:
            self.get_logger().error('max_plan_steps must be positive')
            return 2
        if self._max_replans < 0 or self._max_replans > MAX_REPLANS_LIMIT:
            self.get_logger().error(
                f'max_replans must be in [0, {MAX_REPLANS_LIMIT}]'
            )
            return 2
        if self._device_state_ttl_ms <= 0:
            self.get_logger().error('device_state_ttl_ms must be positive')
            return 2
        return None

    def run(self) -> int:
        config_error = self._validate_configuration()
        if config_error is not None:
            return config_error
        prompt = self._request
        replans_used = 0
        while True:
            attempt = replans_used
            request_id = self._request_id
            task_id = self._task_id
            if attempt:
                request_id = f'{self._request_id}-replan-{attempt}'
                task_id = f'{self._task_id}-replan-{attempt}'
            outcome = self._run_once(prompt, request_id, task_id, attempt)
            if outcome.retry_prompt and replans_used < self._max_replans:
                replans_used += 1
                self._metrics.note_replan()
                self.get_logger().info(
                    're-planning after failed attempt '
                    f'{attempt + 1} ({replans_used}/{self._max_replans})'
                )
                prompt = outcome.retry_prompt
                continue
            if outcome.retry_prompt:
                self.get_logger().error(
                    're-plan budget exhausted after '
                    f'{replans_used} re-plan(s); reporting the last failure'
                )
            return outcome.exit_code

    def _run_once(
        self,
        prompt: str,
        request_id: str,
        task_id: str,
        replan_attempt: int,
    ) -> _AttemptOutcome:
        now_ns = time.monotonic_ns()
        context = make_request_context(
            request_id=request_id,
            request=prompt,
            observation_timestamp_ns=self._observation_timestamp_ns,
            observation_ttl_ms=self._observation_ttl_ms,
            inference_deadline_ms=self._inference_deadline_ms,
            output_version=self._output_version,
            now_ns=now_ns,
            session_id=getattr(self, '_session_id', ''),
        )
        self._metrics.begin_request()
        admission_error = self._admission.admit(context, now_ns)
        if admission_error:
            self._metrics.note_rejection(admission_error)
            self.get_logger().error(f'model request rejected: {admission_error}')
            return _AttemptOutcome(EXIT_REJECTED)

        try:
            backend = FaultInjectingBackend(self._build_backend(), self._fault_mode)
            result = backend.invoke(context, prompt)
        except (OSError, ValueError) as error:
            self._metrics.note_rejection('backend_configuration_error')
            self.get_logger().error(f'model backend rejected: {error}')
            return _AttemptOutcome(EXIT_REJECTED)
        self._metrics.note_backend(result)
        if not result.succeeded:
            reason_code = result.error_code or ModelRuntimeErrorCode.BACKEND_FAILURE
            if self._admission.note_backend_failure(time.monotonic_ns()):
                reason_code = ModelRuntimeErrorCode.FALLBACK_STORM
            self._record(
                context,
                result,
                'rejected',
                reason_code,
                None,
                outcome='invalid',
                detail={'reason': f'backend failure: {reason_code}'},
            )
            self._metrics.note_rejection(reason_code)
            self.get_logger().error(f'model plan rejected: {reason_code}')
            return _AttemptOutcome(EXIT_REJECTED)
        output_error = self._admission.output_allowed(context, time.monotonic_ns())
        if output_error:
            self._record(
                context,
                result,
                'rejected',
                output_error,
                None,
                outcome='invalid',
                detail={'reason': output_error},
            )
            self._metrics.note_rejection(output_error)
            self.get_logger().error(f'model plan rejected: {output_error}')
            return _AttemptOutcome(EXIT_REJECTED)

        try:
            outcome = parse_model_response(
                result.content, self._workflows, self._targets, self._max_duration_ms
            )
        except ModelPlanError as error:
            invalid_result = BackendResult(
                result.backend,
                None,
                result.latency_ns,
                ModelRuntimeErrorCode.INVALID_PLAN,
                result.replayed,
                result.provider_response_id,
            )
            self._record(
                context,
                invalid_result,
                'rejected',
                ModelRuntimeErrorCode.INVALID_PLAN,
                None,
                outcome='invalid',
                detail={'reason': str(error)},
            )
            self._metrics.note_rejection(ModelRuntimeErrorCode.INVALID_PLAN)
            self.get_logger().error(f'model response rejected: {error}')
            return _AttemptOutcome(EXIT_REJECTED)

        if outcome.kind == OUTCOME_REFUSE:
            self._record(
                context,
                result,
                'refused',
                '',
                None,
                outcome=OUTCOME_REFUSE,
                detail={'reason': outcome.reason},
            )
            self._metrics.note_refusal(outcome.reason)
            self.get_logger().info(f'model refused the instruction: {outcome.reason}')
            return _AttemptOutcome(EXIT_REFUSED)
        if outcome.kind == OUTCOME_CLARIFICATION:
            detail = {'question': outcome.question, 'options': list(outcome.options)}
            self._record(
                context,
                result,
                'clarification',
                '',
                None,
                outcome=OUTCOME_CLARIFICATION,
                detail=detail,
            )
            self._metrics.note_clarification()
            self.get_logger().info(
                'model requested clarification: '
                f'question={outcome.question} options={detail["options"]}'
            )
            return _AttemptOutcome(EXIT_CLARIFICATION)

        try:
            validated = self._validator.validate(
                outcome.steps,
                now_ns=time.monotonic_ns(),
                belief=self._device_belief,
                device_state_ttl_ms=self._device_state_ttl_ms,
                require_device_state=self._require_device_state,
            )
        except PlanValidationError as error:
            self._record_sequence(
                context,
                result,
                'rejected',
                ModelRuntimeErrorCode.PLAN_REJECTED,
                None,
                outcome=OUTCOME_PLAN,
                detail={'reason': str(error), **error.public_dict()},
                steps=outcome.steps,
            )
            self._metrics.note_rejection(ModelRuntimeErrorCode.PLAN_REJECTED)
            self.get_logger().error(f'model plan rejected: {error}')
            retry_prompt = ''
            if replan_attempt < self._max_replans:
                retry_prompt = self._replan_prompt(
                    f'plan validation failed: {error}'
                )
            return _AttemptOutcome(EXIT_REJECTED, retry_prompt=retry_prompt)

        if self._dry_run:
            report = dry_run_report(validated)
            self._record_sequence(
                context,
                result,
                'accepted',
                '',
                outcome.plan,
                outcome=OUTCOME_PLAN,
                detail=report,
                steps=outcome.steps,
            )
            self._metrics.note_acceptance()
            print(json.dumps(report, sort_keys=True, separators=(',', ':')))
            return _AttemptOutcome(EXIT_OK)

        if len(outcome.steps) != 1:
            message = (
                'validated multi-step plan cannot be dispatched: ExecuteWorkflow '
                'accepts one workflow per goal (#103)'
            )
            self._record_sequence(
                context,
                result,
                'rejected',
                ModelRuntimeErrorCode.PLAN_REJECTED,
                None,
                outcome=OUTCOME_PLAN,
                detail={'reason': message},
                steps=outcome.steps,
            )
            self._metrics.note_rejection(ModelRuntimeErrorCode.PLAN_REJECTED)
            self.get_logger().error(message)
            return _AttemptOutcome(EXIT_REJECTED)

        plan = outcome.plan
        self._record(
            context,
            result,
            'accepted',
            '',
            plan,
            outcome=OUTCOME_PLAN,
            detail={'expected_transitions': list(validated.transitions)},
        )
        self._metrics.note_acceptance()

        self.get_logger().info(
            'validated model plan '
            f'workflow_id={plan.workflow_id} target_id={plan.target_id} '
            f'duration_ms={plan.duration_ms}'
        )
        # Waiting for the server and dispatching must fit inside what is left of
        # the inference deadline; the check above only covered the model call.
        server_wait_sec = self._remaining_sec(context, self._server_wait_sec)
        if server_wait_sec <= 0.0:
            self._record(
                context, result, 'rejected', ModelRuntimeErrorCode.STALE_OUTPUT, plan,
                outcome=OUTCOME_PLAN, detail={'reason': 'plan expired before dispatch'},
            )
            self._metrics.note_rejection(ModelRuntimeErrorCode.STALE_OUTPUT)
            self.get_logger().error(
                'model plan expired before the ExecuteWorkflow server was available'
            )
            return _AttemptOutcome(EXIT_REJECTED)
        if not self._client.wait_for_server(timeout_sec=server_wait_sec):
            self.get_logger().error(
                'ExecuteWorkflow server not available within the remaining budget '
                f'({server_wait_sec:.3f} s)'
            )
            self._metrics.note_task(False)
            return _AttemptOutcome(1)
        # The server can appear after the deadline; the plan is stale by then.
        if context.expired(time.monotonic_ns()):
            self._record(
                context, result, 'rejected', ModelRuntimeErrorCode.STALE_OUTPUT, plan,
                outcome=OUTCOME_PLAN, detail={'reason': 'plan expired while waiting'},
            )
            self._metrics.note_rejection(ModelRuntimeErrorCode.STALE_OUTPUT)
            self.get_logger().error(
                'model plan expired while waiting for the ExecuteWorkflow server'
            )
            return _AttemptOutcome(EXIT_REJECTED)

        goal = ExecuteWorkflow.Goal()
        goal.request_id = request_id
        goal.task_id = task_id
        goal.workflow_id = plan.workflow_id
        goal.target_id = plan.target_id
        goal.allowed_duration.sec = plan.duration_ms // 1000
        goal.allowed_duration.nanosec = (plan.duration_ms % 1000) * 1_000_000
        send_future = self._client.send_goal_async(goal)
        # The request is already at the server; a slow acceptance response must
        # not leave an accepted goal running with nobody able to cancel it.
        send_future.add_done_callback(self._cancel_on_late_acceptance)
        rclpy.spin_until_future_complete(self, send_future, timeout_sec=5.0)
        if not send_future.done():
            # The old code armed the callback and returned here. main() destroyed
            # the node and shut rclpy down immediately afterwards, so nothing was
            # spinning and the callback could never fire: the server accepted the
            # goal seconds later and ran it to completion while the caller had
            # been told the request failed. The grace window below is the work
            # that was missing - the process stays alive long enough for a late
            # acceptance to arrive and be cancelled.
            self._awaiting_acceptance = True
            self.get_logger().error(
                'ExecuteWorkflow goal response timed out; waiting '
                f'{self._late_acceptance_grace_sec:.1f} s for a late acceptance to '
                'cancel instead of leaving the goal unattended'
            )
            # Disarm before spinning: the done-callback runs inside the spin that
            # completes the future, and both paths would otherwise cancel the same
            # goal.
            self._awaiting_acceptance = False
            rclpy.spin_until_future_complete(
                self, send_future, timeout_sec=self._late_acceptance_grace_sec
            )
            if not send_future.done():
                # Nothing arrived inside the window either. The goal may still be
                # accepted after this process exits, so this is not a clean
                # failure and must not be reported as one.
                self.get_logger().error(
                    'ExecuteWorkflow acceptance is unconfirmed: no response inside '
                    'the grace window, so a goal may still be accepted and run '
                    'unattended'
                )
                self._metrics.note_task(False)
                return _AttemptOutcome(EXIT_ACCEPTANCE_UNCONFIRMED)
            self._awaiting_acceptance = False
            self._late_acceptance_handled = True
            handle = send_future.result()
            if handle is not None and handle.accepted:
                # Accepted late, inside the window: cancel it and say so, which is
                # a different outcome from "the server refused it".
                self.get_logger().error(
                    'ExecuteWorkflow accepted the goal after the response timeout; '
                    'cancelling it'
                )
                try:
                    handle.cancel_goal_async()
                except Exception as error:
                    self.get_logger().error(
                        f'late ExecuteWorkflow cancellation failed: {error}; '
                        'the goal outcome is unconfirmed'
                    )
                    self._metrics.note_task(False)
                    return _AttemptOutcome(EXIT_ACCEPTANCE_UNCONFIRMED)
                self._metrics.note_task(False)
                return _AttemptOutcome(EXIT_ACCEPTANCE_CANCELED)
            self._metrics.note_task(False)
            return _AttemptOutcome(EXIT_REJECTED)
        try:
            goal_handle = send_future.result()
        except Exception as error:
            self.get_logger().error(f'ExecuteWorkflow goal request failed: {error}')
            self._awaiting_acceptance = False
            self._metrics.note_task(False)
            return _AttemptOutcome(EXIT_FAILED)
        self._awaiting_acceptance = False
        if goal_handle is None or not goal_handle.accepted:
            self.get_logger().error('ExecuteWorkflow goal rejected')
            self._metrics.note_task(False)
            return _AttemptOutcome(EXIT_REJECTED)

        result_future = goal_handle.get_result_async()
        rclpy.spin_until_future_complete(
            self, result_future, timeout_sec=self._action_timeout_sec
        )
        if not result_future.done():
            self.get_logger().error(
                'ExecuteWorkflow result timed out; requesting cancellation'
            )
            cancel_future = goal_handle.cancel_goal_async()
            rclpy.spin_until_future_complete(self, cancel_future, timeout_sec=2.0)
            self._record_outcome(
                context, result, plan, completed=False,
                detail={'reason': 'result_timeout'},
            )
            self._metrics.note_task(False)
            return _AttemptOutcome(EXIT_FAILED)
        try:
            action_result = result_future.result()
        except Exception as error:
            self.get_logger().error(f'ExecuteWorkflow result failed: {error}')
            self._record_outcome(
                context, result, plan, completed=False,
                detail={'reason': 'result_failed'},
            )
            self._metrics.note_task(False)
            return _AttemptOutcome(EXIT_FAILED)
        if action_result is None:
            self.get_logger().error('ExecuteWorkflow returned no result')
            self._record_outcome(
                context, result, plan, completed=False,
                detail={'reason': 'no_result'},
            )
            self._metrics.note_task(False)
            return _AttemptOutcome(EXIT_FAILED)
        self.get_logger().info(
            f'ExecuteWorkflow outcome={action_result.result.outcome} '
            f'error_code={action_result.result.error_code} '
            f'message={action_result.result.message}'
        )
        completed = (
            action_result.status == GoalStatus.STATUS_SUCCEEDED
            and action_result.result.outcome == ExecuteWorkflow.Result.COMPLETED
        )
        previous_result = {
            'outcome': int(action_result.result.outcome),
            'error_code': int(action_result.result.error_code),
            'message': str(action_result.result.message),
        }
        self._record_outcome(
            context, result, plan, completed=completed, detail=previous_result
        )
        self._metrics.note_task(completed)
        if completed:
            return _AttemptOutcome(EXIT_OK)
        retry_prompt = ''
        if replan_attempt < self._max_replans:
            retry_prompt = self._replan_prompt(
                'ExecuteWorkflow did not complete: '
                f'outcome={previous_result["outcome"]} '
                f'error_code={previous_result["error_code"]} '
                f'message={previous_result["message"]}',
                previous_result=previous_result,
            )
        return _AttemptOutcome(EXIT_FAILED, retry_prompt=retry_prompt)

    def _replan_prompt(
        self, failure: str, previous_result: dict[str, object] | None = None
    ) -> str:
        return build_replan_request(
            self._request,
            failure=failure,
            previous_result=previous_result,
            device_state=belief_report(
                self._device_belief,
                now_ns=time.monotonic_ns(),
                device_state_ttl_ms=self._device_state_ttl_ms,
            ),
        )

    @staticmethod
    def _remaining_sec(context, limit_sec: float) -> float:
        """Seconds left before the plan deadline, capped by limit_sec."""
        remaining_ns = context.deadline_ns - time.monotonic_ns()
        return min(limit_sec, remaining_ns / 1_000_000_000)

    def _cancel_on_late_acceptance(self, future) -> None:
        """
        Cancel a goal accepted after the caller already reported a timeout.

        run() also spins a bounded grace window after the timeout, and handles a
        late acceptance itself so it can report which of the three outcomes
        happened. This callback is the backstop for an acceptance that arrives
        after that window, when run() is no longer waiting.
        """
        if not self._awaiting_acceptance or self._late_acceptance_handled:
            return
        # run() arms this flag only after the wait has already timed out, so a
        # callback firing here is by definition late.
        try:
            handle = future.result() if future.done() else None
        except Exception:
            return
        self._late_acceptance_handled = True
        if handle is None or not handle.accepted:
            return
        self.get_logger().error(
            'ExecuteWorkflow accepted the goal after the response timeout; '
            'cancelling it so it cannot run unattended'
        )
        try:
            handle.cancel_goal_async()
        except Exception as error:
            self.get_logger().error(
                f'late ExecuteWorkflow cancellation failed: {error}; '
                'the goal outcome is unconfirmed'
            )

    def _build_backend(self):
        if self._mode == 'mock':
            return MockBackend(self._mock_response)
        if self._mode == 'replay':
            return ReplayBackend(self._replay_path)
        api_key = ''
        if self._api_key_env:
            api_key = os.environ.get(self._api_key_env, '')
            if not api_key:
                raise ValueError(
                    f'required API key environment variable is empty: {self._api_key_env}'
                )
        return OpenAICompatibleBackend(
            endpoint=self._endpoint,
            model_name=self._model_name,
            api_key=api_key,
            workflows=self._workflows,
            targets=self._targets,
            max_duration_ms=self._max_duration_ms,
            timeout_sec=self._timeout_sec,
            api_style=self._api_style,
            max_steps=self._max_plan_steps,
        )

    def _record(
        self,
        context,
        result,
        status,
        reason_code,
        plan,
        *,
        outcome: str = '',
        detail: dict[str, object] | None = None,
        steps=None,
    ) -> None:
        if self._record_path:
            ModelRecorder(self._record_path).record(
                context,
                result,
                status=status,
                reason_code=reason_code,
                plan=plan,
                outcome=outcome,
                detail=detail,
                steps=steps,
            )

    def _record_sequence(
        self,
        context,
        result,
        status,
        reason_code,
        plan,
        *,
        outcome: str = '',
        detail: dict[str, object] | None = None,
        steps=(),
    ) -> None:
        step_list = list(steps)
        self._record(
            context,
            result,
            status,
            reason_code,
            plan,
            outcome=outcome,
            detail=detail,
            steps=step_list if len(step_list) > 1 else None,
        )

    def _record_outcome(
        self,
        context,
        result,
        plan,
        *,
        completed: bool,
        detail: dict[str, object],
    ) -> None:
        """Record the execution result next to the model call that produced it."""
        self._record(
            context,
            result,
            'result',
            '',
            plan,
            outcome='completed' if completed else 'failed',
            detail={'completed': completed, **detail},
        )

    def flush_metrics(self) -> None:
        if self._metrics_path:
            self._metrics.write(self._metrics_path)


def main() -> int:
    rclpy.init()
    node = AiModelAdapterNode()
    try:
        return node.run()
    finally:
        node.flush_metrics()
        node.destroy_node()
        rclpy.shutdown()


if __name__ == '__main__':
    raise SystemExit(main())
