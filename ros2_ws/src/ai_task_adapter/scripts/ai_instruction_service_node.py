#!/usr/bin/env python3
"""
Resident AI instruction service: sessions, bounded model calls, one dispatch at a time.

Unlike the one-shot ``ai_model_adapter_node.py``, this node stays alive. It
serves ``submit_instruction`` (text + session_id -> accepted, handle, outcome)
and ``reset_instruction_session``; each session keeps a bounded history that is
passed to the model with the next instruction. Model calls, results and
failures are recorded with both the session id and a request id, so a later
instruction can refer to what happened before.

The model still cannot address the runtime directly: every plan goes through the
same parser, state-model validator and ``ExecuteWorkflow`` boundary as the
one-shot adapter, and a plan that fails validation is never dispatched.
"""

from __future__ import annotations

import math
import os
from pathlib import Path
import sys
import threading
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
    EXIT_FAILED,
    EXIT_REJECTED,
)
from instruction_service import (  # noqa: E402
    DispatchOutcome,
    InstructionService,
    ServiceSettings,
    SessionStore,
)
from model_runtime import (  # noqa: E402
    FaultInjectingBackend,
    MockBackend,
    ModelAdmission,
    ModelRuntimeMetrics,
    OpenAICompatibleBackend,
    ReplayBackend,
)
from plan_validation import (  # noqa: E402
    DeviceBelief,
    PlanValidator,
)

import rclpy  # noqa: E402
from rclpy.action import ActionClient  # noqa: E402
from rclpy.callback_groups import ReentrantCallbackGroup  # noqa: E402
from rclpy.executors import MultiThreadedExecutor  # noqa: E402
from rclpy.node import Node  # noqa: E402
from rclpy.parameter import Parameter  # noqa: E402
from robot_task_interfaces.action import ExecuteWorkflow  # noqa: E402
from robot_task_interfaces.msg import DeviceState  # noqa: E402
from robot_task_interfaces.srv import (  # noqa: E402
    ResetInstructionSession,
    SubmitInstruction,
)

MAX_REPLANS_LIMIT = 5


class AiInstructionServiceNode(Node):
    """Serve instructions from a resident node, one at a time."""

    def __init__(
        self, parameter_overrides: dict[str, object] | None = None
    ) -> None:
        overrides = None
        if parameter_overrides:
            overrides = [
                Parameter(str(name), value=value)
                for name, value in parameter_overrides.items()
            ]
        super().__init__('ai_instruction_service', parameter_overrides=overrides)
        self._mode = self.declare_parameter('mode', 'disabled').value
        self._api_style = self.declare_parameter('api_style', 'chat_completions').value
        self._endpoint = self.declare_parameter('model_endpoint', '').value
        self._model_name = self.declare_parameter('model_name', '').value
        self._api_key_env = self.declare_parameter(
            'api_key_env', 'OPENAI_API_KEY').value
        self._timeout_sec = float(
            self.declare_parameter('model_timeout_sec', 10.0).value)
        self._observation_timestamp_ns = int(
            self.declare_parameter('observation_timestamp_ns', 0).value)
        self._observation_ttl_ms = int(
            self.declare_parameter('observation_ttl_ms', 3000).value)
        self._inference_deadline_ms = int(
            self.declare_parameter('inference_deadline_ms', 2500).value)
        self._server_wait_sec = float(
            self.declare_parameter('action_server_wait_sec', 2.0).value)
        self._action_timeout_sec = float(
            self.declare_parameter('action_result_timeout_sec', 15.0).value)
        self._late_acceptance_grace_sec = float(
            self.declare_parameter('late_acceptance_grace_sec', 3.0).value)
        self._output_version = self.declare_parameter(
            'model_output_version', 'workflow-plan/v1').value
        self._record_path = self.declare_parameter('model_record_path', '').value
        self._replay_path = self.declare_parameter('model_replay_path', '').value
        self._metrics_path = self.declare_parameter('model_metrics_path', '').value
        self._fault_mode = self.declare_parameter('model_fault_mode', 'none').value
        self._mock_response = self.declare_parameter(
            'mock_response',
            '{"outcome":"plan","workflow_id":"single_task","target_id":"dock_a",'
            '"duration_ms":1000}').value
        self._max_duration_ms = int(
            self.declare_parameter('max_duration_ms', 5000).value)
        self._workflows = list(self.declare_parameter(
            'workflow_ids', ['single_task', 'ready_then_task']).value)
        self._targets = list(self.declare_parameter(
            'targets', ['dock_a', 'home']).value)
        self._max_plan_steps = int(
            self.declare_parameter('max_plan_steps', 1).value)
        self._dry_run = bool(self.declare_parameter('dry_run', False).value)
        self._max_replans = int(self.declare_parameter('max_replans', 1).value)
        self._device_state_topic = self.declare_parameter(
            'device_state_topic', 'device_state').value
        self._device_state_ttl_ms = int(
            self.declare_parameter('device_state_ttl_ms', 3000).value)
        self._require_device_state = bool(
            self.declare_parameter('require_device_state', True).value)
        self._session_history_size = int(
            self.declare_parameter('session_history_size', 8).value)
        self._max_sessions = int(
            self.declare_parameter('max_sessions', 32).value)
        submit_service_name = self.declare_parameter(
            'submit_service_name', 'submit_instruction').value
        reset_service_name = self.declare_parameter(
            'reset_service_name', 'reset_instruction_session').value
        self._validate_configuration()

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
            self._workflows = list(manifest.workflows)
            self._targets = list(manifest.targets)
            self._max_duration_ms = manifest.max_duration_ms
            self._max_plan_steps = manifest.max_steps
            requires_ready = dict(manifest.requires_ready)
            target_arguments = dict(manifest.target_arguments)

        self._validator = PlanValidator(
            workflows=self._workflows,
            targets=self._targets,
            max_duration_ms=self._max_duration_ms,
            max_steps=self._max_plan_steps,
            requires_ready=requires_ready,
            target_arguments=target_arguments,
        )
        self._admission = ModelAdmission(
            dedup_window_ms=int(
                self.declare_parameter('model_dedup_window_ms', 5000).value),
            failure_window_ms=int(
                self.declare_parameter('model_failure_window_ms', 30000).value),
            max_failures=int(
                self.declare_parameter('model_failure_storm_count', 3).value),
            max_future_skew_ms=int(
                self.declare_parameter('observation_max_future_skew_ms', 100).value),
            failure_state_path=(
                self.declare_parameter('model_failure_state_path', '').value or None),
        )
        self._metrics = ModelRuntimeMetrics()
        self._backend = FaultInjectingBackend(self._build_backend(), self._fault_mode)

        self._device_belief: DeviceBelief | None = None
        self._callback_group = ReentrantCallbackGroup()
        self._device_state_subscription = None
        if self._device_state_topic:
            self._device_state_subscription = self.create_subscription(
                DeviceState,
                self._device_state_topic,
                self._on_device_state,
                10,
                callback_group=self._callback_group,
            )
        self._client = ActionClient(
            self,
            ExecuteWorkflow,
            'execute_workflow',
            callback_group=self._callback_group,
        )
        settings = ServiceSettings(
            workflows=tuple(self._workflows),
            targets=tuple(self._targets),
            max_duration_ms=self._max_duration_ms,
            max_plan_steps=self._max_plan_steps,
            output_version=self._output_version,
            observation_timestamp_ns=self._observation_timestamp_ns,
            observation_ttl_ms=self._observation_ttl_ms,
            inference_deadline_ms=self._inference_deadline_ms,
            device_state_ttl_ms=self._device_state_ttl_ms,
            require_device_state=self._require_device_state,
            dry_run=self._dry_run,
            max_replans=self._max_replans,
            record_path=self._record_path,
            fault_mode=self._fault_mode,
        )
        self._engine = InstructionService(
            settings=settings,
            backend=self._backend,
            dispatcher=self._dispatch,
            validator=self._validator,
            admission=self._admission,
            metrics=self._metrics,
            device_state=lambda: self._device_belief,
            sessions=SessionStore(
                max_entries_per_session=self._session_history_size,
                max_sessions=self._max_sessions,
            ),
        )
        self._submit_service = self.create_service(
            SubmitInstruction,
            submit_service_name,
            self._handle_submit,
            callback_group=self._callback_group,
        )
        self._reset_service = self.create_service(
            ResetInstructionSession,
            reset_service_name,
            self._handle_reset,
            callback_group=self._callback_group,
        )

    @property
    def engine(self) -> InstructionService:
        return self._engine

    def _validate_configuration(self) -> None:
        if self._mode not in {'openai_compatible', 'mock', 'replay'}:
            raise ValueError(
                'mode must be openai_compatible, mock, or replay; '
                'model calls are disabled by default')
        if (
            not math.isfinite(self._timeout_sec)
            or not math.isfinite(self._action_timeout_sec)
            or self._timeout_sec <= 0
            or self._action_timeout_sec <= 0
        ):
            raise ValueError('positive model and action timeouts are required')
        if self._mode == 'openai_compatible' and (
            not self._endpoint or not self._model_name
        ):
            raise ValueError('model_endpoint and model_name are required')
        if self._mode == 'replay' and not self._replay_path:
            raise ValueError('model_replay_path is required in replay mode')
        if self._max_duration_ms <= 0 or not self._workflows or not self._targets:
            raise ValueError('max_duration_ms and non-empty allowlists are required')
        if not math.isfinite(self._server_wait_sec) or self._server_wait_sec <= 0:
            raise ValueError('action_server_wait_sec must be positive')
        if self._observation_ttl_ms <= 0 or self._inference_deadline_ms <= 0:
            raise ValueError('observation TTL and inference deadline must be positive')
        if self._max_plan_steps <= 0:
            raise ValueError('max_plan_steps must be positive')
        if self._max_replans < 0 or self._max_replans > MAX_REPLANS_LIMIT:
            raise ValueError(f'max_replans must be in [0, {MAX_REPLANS_LIMIT}]')
        if self._device_state_ttl_ms <= 0:
            raise ValueError('device_state_ttl_ms must be positive')
        if (
            not math.isfinite(self._late_acceptance_grace_sec)
            or self._late_acceptance_grace_sec < 0
            or self._late_acceptance_grace_sec > 60
        ):
            raise ValueError('late_acceptance_grace_sec must be in [0, 60]')
        if self._session_history_size <= 0 or self._max_sessions <= 0:
            raise ValueError('session bounds must be positive')

    def _on_device_state(self, message: DeviceState) -> None:
        self._device_belief = DeviceBelief(
            mode=int(message.mode),
            fault_code=int(message.fault_code),
            last_command_id=int(message.last_command_id),
            device_id=str(message.device_id),
            observed_at_ns=time.monotonic_ns(),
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
                    f'required API key environment variable is empty: {self._api_key_env}')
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

    def _handle_submit(self, request, response):
        outcome = self._engine.submit(request.text, request.session_id)
        response.accepted = bool(outcome.accepted)
        response.request_id = outcome.request_id
        response.outcome = outcome.outcome
        response.exit_code = int(outcome.exit_code)
        response.message = outcome.message
        self.get_logger().info(
            'instruction handled '
            f'session={request.session_id} request_id={outcome.request_id} '
            f'outcome={outcome.outcome} exit_code={outcome.exit_code} '
            f'replans={outcome.replans_used}'
        )
        return response

    def _handle_reset(self, request, response):
        if not request.session_id.strip():
            response.cleared = False
            response.message = 'session_id must not be empty'
            return response
        response.cleared = self._engine.reset_session(request.session_id)
        response.message = (
            'session cleared' if response.cleared else 'session not found')
        return response

    @staticmethod
    def _wait_future(future, timeout_sec: float) -> bool:
        """Wait for an rclpy Future while other executor threads keep spinning."""
        if future.done():
            return True
        event = threading.Event()

        def signal(_future) -> None:
            event.set()

        future.add_done_callback(signal)
        if not event.wait(timeout_sec):
            return False
        return future.done()

    def _dispatch(self, plan, request_id: str, task_id: str) -> DispatchOutcome:
        if not self._client.wait_for_server(timeout_sec=self._server_wait_sec):
            return DispatchOutcome(
                exit_code=1,
                completed=False,
                message=(
                    'ExecuteWorkflow server not available within '
                    f'{self._server_wait_sec:.3f} s'),
                retryable=False,
                detail={'reason': 'server_unavailable'},
            )
        goal = ExecuteWorkflow.Goal()
        goal.request_id = request_id
        goal.task_id = task_id
        goal.workflow_id = plan.workflow_id
        goal.target_id = plan.target_id
        goal.allowed_duration.sec = plan.duration_ms // 1000
        goal.allowed_duration.nanosec = (plan.duration_ms % 1000) * 1_000_000
        send_future = self._client.send_goal_async(goal)
        if not self._wait_future(send_future, 5.0):
            # The goal may already be at the server. Wait out the grace window
            # so an acceptance that arrives late can be cancelled instead of
            # running unattended; the resident process is still alive to do it.
            if not self._wait_future(send_future, self._late_acceptance_grace_sec):
                return DispatchOutcome(
                    exit_code=EXIT_ACCEPTANCE_UNCONFIRMED,
                    completed=False,
                    message=(
                        'ExecuteWorkflow acceptance is unconfirmed inside the grace '
                        'window; the goal may still be accepted and run unattended'),
                    retryable=False,
                    detail={'reason': 'acceptance_unconfirmed'},
                )
            handle = send_future.result() if send_future.done() else None
            if handle is not None and handle.accepted:
                try:
                    handle.cancel_goal_async()
                except Exception as error:
                    return DispatchOutcome(
                        exit_code=EXIT_ACCEPTANCE_UNCONFIRMED,
                        completed=False,
                        message=f'late ExecuteWorkflow cancellation failed: {error}',
                        retryable=False,
                        detail={'reason': 'late_cancel_failed'},
                    )
                return DispatchOutcome(
                    exit_code=EXIT_ACCEPTANCE_CANCELED,
                    completed=False,
                    message=(
                        'ExecuteWorkflow accepted the goal after the response timeout; '
                        'cancelled'),
                    retryable=False,
                    detail={'reason': 'late_acceptance_cancelled'},
                )
            return DispatchOutcome(
                exit_code=EXIT_REJECTED,
                completed=False,
                message='ExecuteWorkflow rejected the goal after the response timeout',
                retryable=False,
                detail={'reason': 'late_rejection'},
            )
        try:
            goal_handle = send_future.result()
        except Exception as error:
            return DispatchOutcome(
                exit_code=EXIT_FAILED,
                completed=False,
                message=f'ExecuteWorkflow goal request failed: {error}',
                retryable=False,
                detail={'reason': 'goal_request_failed'},
            )
        if goal_handle is None or not goal_handle.accepted:
            return DispatchOutcome(
                exit_code=EXIT_REJECTED,
                completed=False,
                message='ExecuteWorkflow goal rejected',
                retryable=False,
                detail={'reason': 'goal_rejected'},
            )
        result_future = goal_handle.get_result_async()
        if not self._wait_future(result_future, self._action_timeout_sec):
            cancel_future = goal_handle.cancel_goal_async()
            self._wait_future(cancel_future, 2.0)
            return DispatchOutcome(
                exit_code=EXIT_FAILED,
                completed=False,
                message='ExecuteWorkflow result timed out; cancellation requested',
                retryable=False,
                detail={'reason': 'result_timeout'},
            )
        try:
            action_result = result_future.result()
        except Exception as error:
            return DispatchOutcome(
                exit_code=EXIT_FAILED,
                completed=False,
                message=f'ExecuteWorkflow result failed: {error}',
                retryable=False,
                detail={'reason': 'result_failed'},
            )
        if action_result is None:
            return DispatchOutcome(
                exit_code=EXIT_FAILED,
                completed=False,
                message='ExecuteWorkflow returned no result',
                retryable=False,
                detail={'reason': 'no_result'},
            )
        completed = (
            action_result.status == GoalStatus.STATUS_SUCCEEDED
            and action_result.result.outcome == ExecuteWorkflow.Result.COMPLETED
        )
        return DispatchOutcome(
            exit_code=0 if completed else EXIT_FAILED,
            completed=completed,
            outcome=int(action_result.result.outcome),
            error_code=int(action_result.result.error_code),
            message=str(action_result.result.message),
            detail={'action_status': int(action_result.status)},
        )

    def flush_metrics(self) -> None:
        if self._metrics_path:
            self._metrics.write(self._metrics_path)


def main() -> int:
    rclpy.init()
    try:
        node = AiInstructionServiceNode()
    except Exception as error:
        print(f'ai_instruction_service startup failed: {error}', file=sys.stderr)
        rclpy.shutdown()
        return 2
    executor = MultiThreadedExecutor(num_threads=4)
    executor.add_node(node)
    try:
        executor.spin()
    except KeyboardInterrupt:
        pass
    finally:
        node.flush_metrics()
        executor.shutdown()
        node.destroy_node()
        if rclpy.ok():
            rclpy.shutdown()
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
