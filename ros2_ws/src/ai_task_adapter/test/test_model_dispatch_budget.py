"""
Dispatch budget tests for the model adapter submission path.

These drive the real `AiModelAdapterNode.run()` with stubbed ROS clients and a
controlled clock, so the assertions are about the adapter's own decisions rather
than about a real Action server.
"""

import contextlib
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import types
import unittest
from unittest import mock

SCRIPT_DIR = Path(__file__).resolve().parents[1] / 'scripts'
sys.path.insert(0, str(SCRIPT_DIR))


def _add_ros_python_path():
    """Make rclpy/action_msgs importable when ctest replaces PYTHONPATH."""
    try:
        import action_msgs  # noqa: F401
        return
    except ImportError:
        pass
    prefixes = [os.environ.get('AMENT_PREFIX_PATH', ''),
                os.environ.get('COLCON_PREFIX_PATH', ''),
                os.environ.get('ROS_PREFIX_PATH', ''),
                os.environ.get('ROS_DISTRO_ROOT', '')]
    candidates = [Path(value) for prefix in prefixes
                  for value in prefix.split(os.pathsep) if value]
    candidates.append(Path('/opt/ros') / os.environ.get('ROS_DISTRO', 'jazzy'))
    for prefix in candidates:
        py = f'python{sys.version_info.major}.{sys.version_info.minor}'
        site = prefix / 'lib' / py / 'site-packages'
        if site.is_dir() and str(site) not in sys.path:
            sys.path.append(str(site))


_add_ros_python_path()

import ai_model_adapter_node as adapter_module  # noqa: E402
from model_runtime import make_request_context, MockBackend, ModelRecorder  # noqa: E402
from plan_validation import (  # noqa: E402
    belief_report,
    build_replan_request,
    DeviceBelief,
    PlanValidator,
)


class FakeLogger:

    def error(self, message):
        pass

    def info(self, message):
        pass


class FakeFuture:

    def __init__(self, done=True, result=None):
        self._done = done
        self._result = result
        self._callbacks = []

    def done(self):
        return self._done

    def result(self):
        return self._result

    def add_done_callback(self, callback):
        self._callbacks.append(callback)
        if self._done:
            callback(self)


DEFAULT_RESULT = {
    'status': adapter_module.GoalStatus.STATUS_SUCCEEDED,
    'outcome': 0,
    'error_code': 0,
    'message': 'done',
}


class FakeGoalHandle:

    accepted = True

    def __init__(self, result_spec=None):
        spec = dict(DEFAULT_RESULT)
        if result_spec is not None:
            spec.update(result_spec)
        self.cancelled = 0
        self.result = types.SimpleNamespace(
            status=spec['status'],
            result=types.SimpleNamespace(
                outcome=spec['outcome'],
                error_code=spec['error_code'],
                message=spec['message'],
            ),
        )

    def get_result_async(self):
        return FakeFuture(done=True, result=self.result)

    def cancel_goal_async(self):
        self.cancelled += 1
        return FakeFuture(done=True, result=None)


class LateAcceptFuture(FakeFuture):
    """A send future that stays pending until the test resolves it."""

    def __init__(self):
        super().__init__(done=False)
        self._callbacks = []

    def add_done_callback(self, callback):
        self._callbacks.append(callback)

    def resolve(self, handle):
        self._result = handle
        self._done = True
        for callback in self._callbacks:
            callback(self)


class FakeActionClient:

    def __init__(self, wait_ok=True, wait_cost_ns=0, send_done=True, results=None):
        self.wait_ok = wait_ok
        self.wait_cost_ns = wait_cost_ns
        self.send_done = send_done
        self.results = list(results) if results is not None else None
        self.wait_timeout_sec = None
        self.sent = 0
        self.last_goal = None
        self.last_handle = None
        self.goals = []
        self.pending_future = None

    def wait_for_server(self, timeout_sec=None):
        self.wait_timeout_sec = timeout_sec
        if self.wait_cost_ns:
            clock.advance(self.wait_cost_ns)
        return self.wait_ok

    def send_goal_async(self, goal):
        self.sent += 1
        self.last_goal = goal
        self.goals.append(goal)
        if self.send_done:
            result_spec = self.results.pop(0) if self.results else None
            self.last_handle = FakeGoalHandle(result_spec)
            return FakeFuture(done=True, result=self.last_handle)
        self.pending_future = LateAcceptFuture()
        return self.pending_future


class FakeClock:

    def __init__(self):
        self.now_ns = 0

    def monotonic_ns(self):
        return self.now_ns

    def advance(self, delta_ns):
        self.now_ns += delta_ns


clock = FakeClock()


def build_node(**overrides):
    node = adapter_module.AiModelAdapterNode.__new__(adapter_module.AiModelAdapterNode)
    node._request = 'Go to dock_a.'
    node._request_id = 'model-test-1'
    node._task_id = 'model-task-1'
    node._mode = 'mock'
    node._api_style = 'chat_completions'
    node._endpoint = ''
    node._model_name = ''
    node._api_key_env = ''
    node._timeout_sec = 10.0
    node._server_wait_sec = 2.0
    node._observation_timestamp_ns = 0
    node._observation_ttl_ms = 5000
    node._inference_deadline_ms = 2500
    node._output_version = 'workflow-plan/v1'
    node._record_path = ''
    node._replay_path = ''
    node._metrics_path = ''
    node._fault_mode = 'none'
    node._mock_response = (
        '{"workflow_id":"single_task","target_id":"dock_a","duration_ms":1000}'
    )
    node._workflows = ['single_task', 'ready_then_task']
    node._targets = ['dock_a', 'home']
    node._max_duration_ms = 5000
    node._action_timeout_sec = 5.0
    node._admission = adapter_module.ModelAdmission(
        dedup_window_ms=5000,
        failure_window_ms=60000,
        max_failures=3,
        max_future_skew_ms=1000,
    )
    node._metrics = adapter_module.ModelRuntimeMetrics()
    node._client = FakeActionClient()
    node._awaiting_acceptance = False
    node._late_acceptance_handled = False
    node._late_acceptance_grace_sec = 3.0
    node._max_plan_steps = 1
    node._dry_run = False
    node._max_replans = 1
    node._device_state_topic = ''
    node._device_state_ttl_ms = 3000
    node._require_device_state = True
    node._validator = PlanValidator(
        workflows=node._workflows,
        targets=node._targets,
        max_duration_ms=node._max_duration_ms,
        max_steps=node._max_plan_steps,
    )
    node._device_belief = DeviceBelief(
        mode=0,
        fault_code=0,
        last_command_id=0,
        device_id='virtual_ecu_1',
        observed_at_ns=0,
    )
    node._session_id = ''
    node.get_logger = lambda: FakeLogger()
    for key, value in overrides.items():
        setattr(node, key, value)
    return node


class ModelDispatchBudgetTest(unittest.TestCase):

    def setUp(self):
        self._patches = [
            mock.patch.object(adapter_module.time, 'monotonic_ns', clock.monotonic_ns),
            mock.patch.object(adapter_module.rclpy, 'spin_until_future_complete',
                              lambda *args, **kwargs: None),
        ]
        for patch in self._patches:
            patch.start()
        clock.now_ns = 0

    def tearDown(self):
        for patch in reversed(self._patches):
            patch.stop()

    def test_server_wait_is_capped_by_the_remaining_budget(self):
        client = FakeActionClient()
        node = build_node(_client=client, _server_wait_sec=2.0)
        node.run()
        self.assertIsNotNone(client.wait_timeout_sec)
        self.assertLessEqual(client.wait_timeout_sec, 2.0)
        self.assertGreater(client.wait_timeout_sec, 0.0)
        self.assertEqual(client.sent, 1)

    def test_expired_plan_is_not_dispatched_after_the_server_appears(self):
        # Default deadline is 2.5 s; the server only shows up at 3 s.
        client = FakeActionClient(wait_ok=True, wait_cost_ns=3_000_000_000)
        node = build_node(_client=client)
        exit_code = node.run()
        self.assertNotEqual(exit_code, 0)
        self.assertEqual(client.sent, 0)

    def test_unavailable_server_reports_failure_without_dispatch(self):
        client = FakeActionClient(wait_ok=False)
        node = build_node(_client=client)
        exit_code = node.run()
        self.assertEqual(exit_code, 1)
        self.assertEqual(client.sent, 0)


class PumpedSpin:
    """
    A stand-in for rclpy.spin_until_future_complete that pumps for real.

    The old tests resolved the fake future by hand after run() returned, which is
    precisely the work no live node was doing - so they passed while the shipped
    process could never deliver the cancel. This pump delivers an acceptance
    during the spin the production code performs, and fails the case if nothing
    is spinning to receive it.
    """

    def __init__(self, future=None, handle_factory=None, grace_timeout_sec=None):
        self.future = future
        self.handle_factory = handle_factory
        # The acceptance is delivered only on the spin that runs the grace window,
        # which is the bounded wait the production code added. Delivering it on the
        # first spin would mean the acceptance was not late at all.
        self.grace_timeout_sec = grace_timeout_sec
        self.calls = 0
        self.pumped_while_pending = 0

    def __call__(self, node, future, timeout_sec=None):
        self.calls += 1
        if future is not self.future or future.done():
            return None
        if self.grace_timeout_sec is not None and timeout_sec != self.grace_timeout_sec:
            return None
        self.pumped_while_pending += 1
        future.resolve(self.handle_factory())
        return None


class ModelLateAcceptanceTest(unittest.TestCase):
    """A goal accepted after the response timeout must not run unattended."""

    def setUp(self):
        self._patches = [
            mock.patch.object(adapter_module.time, 'monotonic_ns', clock.monotonic_ns),
        ]
        for patch in self._patches:
            patch.start()
        clock.now_ns = 0
        self._pump = None

    def tearDown(self):
        for patch in reversed(self._patches):
            patch.stop()

    def _install_pump(self, **kwargs):
        self._pump = PumpedSpin(**kwargs)
        patcher = mock.patch.object(
            adapter_module.rclpy, 'spin_until_future_complete', self._pump
        )
        patcher.start()
        self._patches.append(patcher)

    def test_acceptance_inside_the_grace_window_is_cancelled(self):
        client = FakeActionClient(send_done=False)
        node = build_node(_client=client)
        self._install_pump(
            future=None, handle_factory=FakeGoalHandle,
            grace_timeout_sec=node._late_acceptance_grace_sec,
        )
        # The pump needs the future, which only exists once send_goal_async runs,
        # so bind it after construction.
        node._client = client
        original = client.send_goal_async

        def send(goal):
            future = original(goal)
            self._pump.future = future
            return future

        client.send_goal_async = send
        exit_code = node.run()

        # The acceptance arrived while the process was still spinning, and was
        # cancelled: that is the outcome the issue asked for.
        self.assertEqual(exit_code, adapter_module.EXIT_ACCEPTANCE_CANCELED)
        self.assertEqual(client.sent, 1)
        self.assertEqual(client.pending_future.result().cancelled, 1)
        self.assertGreater(self._pump.pumped_while_pending, 0)

    def test_no_acceptance_inside_the_window_is_reported_unconfirmed(self):
        client = FakeActionClient(send_done=False)
        node = build_node(_client=client)

        # Never resolves: the grace window expires with the outcome unknown.
        class SilentPump:
            calls = 0

            def __call__(self, _node, future, timeout_sec=None):
                self.calls += 1
                return None

        pump = SilentPump()
        patcher = mock.patch.object(
            adapter_module.rclpy, 'spin_until_future_complete', pump
        )
        patcher.start()
        self._patches.append(patcher)

        exit_code = node.run()
        # Not a clean failure: the goal may still be accepted after exit.
        self.assertEqual(exit_code, adapter_module.EXIT_ACCEPTANCE_UNCONFIRMED)
        self.assertEqual(client.sent, 1)

    def test_rejection_inside_the_window_is_not_cancelled(self):
        class RejectedHandle(FakeGoalHandle):
            accepted = False

        client = FakeActionClient(send_done=False)
        node = build_node(_client=client)
        self._install_pump(future=None, handle_factory=RejectedHandle)
        original = client.send_goal_async

        def send(goal):
            future = original(goal)
            self._pump.future = future
            return future

        client.send_goal_async = send
        exit_code = node.run()

        self.assertEqual(exit_code, adapter_module.EXIT_REJECTED)
        self.assertEqual(client.pending_future.result().cancelled, 0)

    def test_acceptance_before_the_timeout_is_not_cancelled(self):
        client = FakeActionClient()
        node = build_node(_client=client)
        patcher = mock.patch.object(
            adapter_module.rclpy, 'spin_until_future_complete', lambda *a, **k: None
        )
        patcher.start()
        self._patches.append(patcher)
        node.run()
        self.assertEqual(client.last_handle.cancelled, 0)


def _append_replay_record(path, request_text, plan):
    """Write one recorded model answer so ReplayBackend can match the prompt."""
    request_context = make_request_context(
        request_id='replay-fixture',
        request=request_text,
        observation_timestamp_ns=0,
        observation_ttl_ms=3000,
        inference_deadline_ms=2500,
        now_ns=0,
    )
    content = json.dumps(plan)
    result = MockBackend(content).invoke(request_context, request_text)
    outcome = adapter_module.parse_model_response(
        content, ['single_task', 'ready_then_task'], ['dock_a', 'home'], 5000
    )
    ModelRecorder(path).record(
        request_context, result, status='accepted', reason_code='', plan=outcome.plan
    )


class ModelOutcomeTest(unittest.TestCase):
    """Refusal, clarification and malformed answers are reported distinctly."""

    def setUp(self):
        self._patches = [
            mock.patch.object(adapter_module.time, 'monotonic_ns', clock.monotonic_ns),
            mock.patch.object(
                adapter_module.rclpy, 'spin_until_future_complete', lambda *a, **k: None
            ),
        ]
        for patch in self._patches:
            patch.start()
        clock.now_ns = 0

    def tearDown(self):
        for patch in reversed(self._patches):
            patch.stop()

    @staticmethod
    def _rows(path):
        return [json.loads(line) for line in Path(path).read_text(encoding='utf-8').splitlines()]

    def test_refusal_is_first_class_and_never_dispatched(self):
        client = FakeActionClient()
        with tempfile.TemporaryDirectory() as directory:
            record_path = Path(directory) / 'records.jsonl'
            node = build_node(
                _client=client,
                _mock_response=(
                    '{"outcome":"refuse","reason":"target is outside the allowlist"}'
                ),
                _record_path=str(record_path),
            )
            exit_code = node.run()
            rows = self._rows(record_path)
        self.assertEqual(exit_code, adapter_module.EXIT_REFUSED)
        self.assertEqual(client.sent, 0)
        snapshot = node._metrics.snapshot()
        self.assertEqual(snapshot['refused_count'], 1)
        self.assertEqual(snapshot['rejected_count'], 0)
        self.assertEqual(snapshot['rejection_rate'], 0.0)
        self.assertEqual(
            snapshot['refusal_reason_counts'], {'target is outside the allowlist': 1}
        )
        self.assertEqual(len(rows), 1)
        self.assertEqual(rows[0]['status'], 'refused')
        self.assertEqual(rows[0]['outcome'], 'refuse')
        self.assertEqual(rows[0]['detail']['reason'], 'target is outside the allowlist')

    def test_clarification_is_first_class_and_never_dispatched(self):
        response = json.dumps({
            'outcome': 'needs_clarification',
            'question': 'Which door should I use?',
            'options': ['dock_a', 'home'],
        })
        client = FakeActionClient()
        with tempfile.TemporaryDirectory() as directory:
            record_path = Path(directory) / 'records.jsonl'
            node = build_node(
                _client=client,
                _mock_response=response,
                _record_path=str(record_path),
            )
            exit_code = node.run()
            rows = self._rows(record_path)
        self.assertEqual(exit_code, adapter_module.EXIT_CLARIFICATION)
        self.assertNotEqual(exit_code, adapter_module.EXIT_REFUSED)
        self.assertEqual(client.sent, 0)
        snapshot = node._metrics.snapshot()
        self.assertEqual(snapshot['clarification_count'], 1)
        self.assertEqual(snapshot['rejected_count'], 0)
        self.assertEqual(snapshot['rejection_rate'], 0.0)
        self.assertEqual(len(rows), 1)
        self.assertEqual(rows[0]['status'], 'clarification')
        self.assertEqual(rows[0]['outcome'], 'needs_clarification')
        self.assertEqual(rows[0]['detail']['question'], 'Which door should I use?')
        self.assertEqual(rows[0]['detail']['options'], ['dock_a', 'home'])

    def test_malformed_response_is_reported_as_a_rejection_not_a_refusal(self):
        bad_responses = {
            'not-json': '{"outcome":"plan","workflow_id":"single_task",'
                        '"target_id":"charger","duration_ms":1000}',
            'unknown-outcome': '{"outcome":"maybe","reason":"unsure"}',
            'missing-options': '{"outcome":"needs_clarification","question":"Which?"}',
        }
        for name, response in bad_responses.items():
            with self.subTest(name=name):
                client = FakeActionClient()
                with tempfile.TemporaryDirectory() as directory:
                    record_path = Path(directory) / 'records.jsonl'
                    node = build_node(
                        _client=client,
                        _mock_response=response,
                        _record_path=str(record_path),
                    )
                    exit_code = node.run()
                    rows = self._rows(record_path)
                self.assertEqual(exit_code, adapter_module.EXIT_REJECTED)
                self.assertEqual(client.sent, 0)
                snapshot = node._metrics.snapshot()
                self.assertEqual(snapshot['rejected_count'], 1)
                self.assertEqual(snapshot['refused_count'], 0)
                self.assertEqual(snapshot['clarification_count'], 0)
                self.assertEqual(snapshot['reason_counts'], {'invalid_plan': 1})
                self.assertEqual(rows[0]['status'], 'rejected')
                self.assertEqual(rows[0]['outcome'], 'invalid')
                self.assertEqual(rows[0]['detail']['reason'] != '', True)


class ModelPlanValidationDispatchTest(unittest.TestCase):
    """The validator gates dispatch; a rejected plan never reaches the Action."""

    def setUp(self):
        self._patches = [
            mock.patch.object(adapter_module.time, 'monotonic_ns', clock.monotonic_ns),
            mock.patch.object(
                adapter_module.rclpy, 'spin_until_future_complete', lambda *a, **k: None
            ),
        ]
        for patch in self._patches:
            patch.start()
        clock.now_ns = 0

    def tearDown(self):
        for patch in reversed(self._patches):
            patch.stop()

    @staticmethod
    def _rows(path):
        return [json.loads(line) for line in Path(path).read_text(encoding='utf-8').splitlines()]

    def test_too_many_steps_is_rejected_before_dispatch(self):
        response = json.dumps({
            'outcome': 'plan',
            'steps': [
                {'workflow_id': 'single_task', 'target_id': 'dock_a', 'duration_ms': 500},
                {'workflow_id': 'single_task', 'target_id': 'home', 'duration_ms': 500},
            ],
        })
        client = FakeActionClient()
        with tempfile.TemporaryDirectory() as directory:
            record_path = Path(directory) / 'records.jsonl'
            node = build_node(
                _client=client,
                _mock_response=response,
                _max_replans=0,
                _record_path=str(record_path),
            )
            exit_code = node.run()
            rows = self._rows(record_path)
        self.assertEqual(exit_code, adapter_module.EXIT_REJECTED)
        self.assertEqual(client.sent, 0)
        self.assertEqual(node._metrics.snapshot()['reason_counts'], {'plan_rejected': 1})
        self.assertEqual(rows[0]['detail']['code'], 'too_many_steps')

    def test_unready_or_faulted_device_rejects_the_plan_before_dispatch(self):
        belief = DeviceBelief(
            mode=2,
            fault_code=302,
            last_command_id=7,
            device_id='virtual_ecu_1',
            observed_at_ns=0,
        )
        client = FakeActionClient()
        with tempfile.TemporaryDirectory() as directory:
            record_path = Path(directory) / 'records.jsonl'
            node = build_node(
                _client=client,
                _device_belief=belief,
                _max_replans=0,
                _record_path=str(record_path),
            )
            exit_code = node.run()
            rows = self._rows(record_path)
        self.assertEqual(exit_code, adapter_module.EXIT_REJECTED)
        self.assertEqual(client.sent, 0)
        self.assertEqual(rows[0]['detail']['code'], 'precondition_unmet')
        self.assertEqual(rows[0]['detail']['predicate'], 'device_ready')
        self.assertEqual(rows[0]['detail']['step_index'], 0)

    def test_stale_and_missing_device_state_are_refused(self):
        stale = DeviceBelief(mode=0, fault_code=0, observed_at_ns=0)
        client = FakeActionClient()
        with tempfile.TemporaryDirectory() as directory:
            record_path = Path(directory) / 'records.jsonl'
            node = build_node(
                _client=client,
                _device_belief=stale,
                _max_replans=0,
                _record_path=str(record_path),
            )
            clock.now_ns = 3_500_000_000
            exit_code = node.run()
            rows = self._rows(record_path)
        self.assertEqual(exit_code, adapter_module.EXIT_REJECTED)
        self.assertEqual(client.sent, 0)
        self.assertEqual(rows[0]['detail']['code'], 'stale_device_state')

        client = FakeActionClient()
        with tempfile.TemporaryDirectory() as directory:
            record_path = Path(directory) / 'records.jsonl'
            node = build_node(
                _client=client,
                _device_belief=None,
                _max_replans=0,
                _record_path=str(record_path),
            )
            clock.now_ns = 0
            exit_code = node.run()
            rows = self._rows(record_path)
        self.assertEqual(exit_code, adapter_module.EXIT_REJECTED)
        self.assertEqual(client.sent, 0)
        self.assertEqual(rows[0]['detail']['code'], 'device_state_unavailable')

        # Explicitly opting out keeps the offline path usable and reports that
        # the initial state was assumed.
        client = FakeActionClient()
        node = build_node(
            _client=client,
            _device_belief=None,
            _require_device_state=False,
            _max_replans=0,
        )
        self.assertEqual(node.run(), 0)
        self.assertEqual(client.sent, 1)

    def test_dry_run_returns_the_validated_plan_and_expected_transitions(self):
        client = FakeActionClient()
        with tempfile.TemporaryDirectory() as directory:
            record_path = Path(directory) / 'records.jsonl'
            node = build_node(
                _client=client,
                _dry_run=True,
                _record_path=str(record_path),
            )
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                exit_code = node.run()
            rows = self._rows(record_path)
        self.assertEqual(exit_code, 0)
        self.assertEqual(client.sent, 0)
        report = json.loads(output.getvalue())
        self.assertTrue(report['dry_run'])
        self.assertFalse(report['dispatched'])
        self.assertEqual(
            report['plan'],
            [{'workflow_id': 'single_task', 'target_id': 'dock_a', 'duration_ms': 1000}],
        )
        self.assertEqual(len(report['expected_transitions']), 1)
        self.assertEqual(report['expected_transitions'][0]['to_mode'], 'normal')
        self.assertEqual(rows[0]['status'], 'accepted')
        self.assertFalse(rows[0]['detail']['dispatched'])

    def test_dry_run_covers_a_bounded_sequence_but_dispatch_refuses_it(self):
        two_steps = json.dumps({
            'outcome': 'plan',
            'steps': [
                {'workflow_id': 'single_task', 'target_id': 'dock_a', 'duration_ms': 500},
                {'workflow_id': 'ready_then_task', 'target_id': 'home', 'duration_ms': 500},
            ],
        })

        def sequence_node(**overrides):
            node = build_node(_mock_response=two_steps, _max_plan_steps=2, **overrides)
            node._validator = PlanValidator(
                workflows=node._workflows,
                targets=node._targets,
                max_duration_ms=node._max_duration_ms,
                max_steps=2,
            )
            return node

        client = FakeActionClient()
        node = sequence_node(_client=client, _dry_run=True)
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            exit_code = node.run()
        self.assertEqual(exit_code, 0)
        self.assertEqual(client.sent, 0)
        report = json.loads(output.getvalue())
        self.assertEqual(len(report['plan']), 2)
        self.assertEqual(len(report['expected_transitions']), 2)

        client = FakeActionClient()
        node = sequence_node(_client=client, _dry_run=False, _max_replans=0)
        exit_code = node.run()
        self.assertEqual(exit_code, adapter_module.EXIT_REJECTED)
        self.assertEqual(client.sent, 0)
        self.assertEqual(node._metrics.snapshot()['reason_counts'], {'plan_rejected': 1})


class ModelReplanTest(unittest.TestCase):
    """A failed step is re-planned a bounded number of times, with context."""

    def setUp(self):
        self._patches = [
            mock.patch.object(adapter_module.time, 'monotonic_ns', clock.monotonic_ns),
            mock.patch.object(
                adapter_module.rclpy, 'spin_until_future_complete', lambda *a, **k: None
            ),
        ]
        for patch in self._patches:
            patch.start()
        clock.now_ns = 0

    def tearDown(self):
        for patch in reversed(self._patches):
            patch.stop()

    @staticmethod
    def _rows(path):
        return [json.loads(line) for line in Path(path).read_text(encoding='utf-8').splitlines()]

    @staticmethod
    def _belief(mode=0, fault_code=0):
        return DeviceBelief(
            mode=mode,
            fault_code=fault_code,
            last_command_id=0,
            device_id='virtual_ecu_1',
            observed_at_ns=0,
        )

    def _replan_prompt(self, belief, outcome=3, error_code=302, message='device fault'):
        return build_replan_request(
            'Go to dock_a.',
            failure=(
                'ExecuteWorkflow did not complete: '
                f'outcome={outcome} error_code={error_code} message={message}'
            ),
            previous_result={
                'outcome': outcome,
                'error_code': error_code,
                'message': message,
            },
            device_state=belief_report(
                belief, now_ns=0, device_state_ttl_ms=3000
            ),
        )

    def test_replan_after_failure_carries_result_fault_and_state(self):
        belief = self._belief()
        with tempfile.TemporaryDirectory() as directory:
            replay_path = Path(directory) / 'replay.jsonl'
            record_path = Path(directory) / 'records.jsonl'
            _append_replay_record(
                replay_path,
                'Go to dock_a.',
                {'workflow_id': 'single_task', 'target_id': 'dock_a', 'duration_ms': 1000},
            )
            replan_prompt = self._replan_prompt(belief)
            self.assertIn('error_code=302', replan_prompt)
            self.assertIn('mode=normal', replan_prompt)
            self.assertIn('fault_code=0', replan_prompt)
            _append_replay_record(
                replay_path,
                replan_prompt,
                {'workflow_id': 'single_task', 'target_id': 'home', 'duration_ms': 2000},
            )
            client = FakeActionClient(results=[
                {'outcome': 3, 'error_code': 302, 'message': 'device fault'},
                {'outcome': 0, 'error_code': 0, 'message': 'recovered'},
            ])
            node = build_node(
                _client=client,
                _mode='replay',
                _replay_path=str(replay_path),
                _device_belief=belief,
                _max_replans=1,
                _record_path=str(record_path),
            )
            exit_code = node.run()
            rows = self._rows(record_path)
        self.assertEqual(exit_code, 0)
        self.assertEqual(client.sent, 2)
        self.assertEqual(client.goals[0].task_id, 'model-task-1')
        self.assertEqual(client.goals[0].target_id, 'dock_a')
        self.assertEqual(client.goals[1].task_id, 'model-task-1-replan-1')
        self.assertEqual(client.goals[1].request_id, 'model-test-1-replan-1')
        self.assertEqual(client.goals[1].target_id, 'home')
        snapshot = node._metrics.snapshot()
        self.assertEqual(snapshot['replan_count'], 1)
        self.assertEqual(snapshot['accepted_count'], 2)
        self.assertEqual(snapshot['task_success_count'], 1)
        self.assertEqual(snapshot['task_failure_count'], 1)
        self.assertEqual(
            [row['status'] for row in rows],
            ['accepted', 'result', 'accepted', 'result'],
        )
        self.assertEqual(rows[1]['outcome'], 'failed')
        self.assertEqual(rows[1]['detail']['error_code'], 302)
        self.assertEqual(rows[3]['outcome'], 'completed')

    def test_a_faulted_device_state_blocks_the_replanned_dispatch(self):
        normal = self._belief()
        faulted = self._belief(mode=2, fault_code=302)
        with tempfile.TemporaryDirectory() as directory:
            replay_path = Path(directory) / 'replay.jsonl'
            _append_replay_record(
                replay_path,
                'Go to dock_a.',
                {'workflow_id': 'single_task', 'target_id': 'dock_a', 'duration_ms': 1000},
            )
            fault_prompt = self._replan_prompt(faulted)
            self.assertIn('mode=fault', fault_prompt)
            self.assertIn('fault_code=302', fault_prompt)
            _append_replay_record(
                replay_path,
                fault_prompt,
                {'workflow_id': 'single_task', 'target_id': 'home', 'duration_ms': 2000},
            )
            client = FakeActionClient(results=[
                {'outcome': 3, 'error_code': 302, 'message': 'device fault'},
            ])
            node = build_node(
                _client=client,
                _mode='replay',
                _replay_path=str(replay_path),
                _device_belief=normal,
                _max_replans=1,
            )
            original = client.send_goal_async

            def send(goal):
                future = original(goal)
                # The device state topic now reports the fault the action hit.
                node._device_belief = faulted
                return future

            client.send_goal_async = send
            exit_code = node.run()
        self.assertEqual(exit_code, adapter_module.EXIT_REJECTED)
        self.assertEqual(client.sent, 1)
        snapshot = node._metrics.snapshot()
        self.assertEqual(snapshot['replan_count'], 1)
        self.assertEqual(snapshot['reason_counts'], {'plan_rejected': 1})

    def test_replan_count_is_bounded(self):
        client = FakeActionClient(results=[
            {'outcome': 3, 'error_code': 302, 'message': 'device fault'},
            {'outcome': 3, 'error_code': 302, 'message': 'device fault again'},
            {'outcome': 0, 'error_code': 0, 'message': 'unreachable third attempt'},
        ])
        node = build_node(_client=client, _max_replans=1)
        exit_code = node.run()
        self.assertEqual(exit_code, adapter_module.EXIT_FAILED)
        self.assertEqual(client.sent, 2)
        snapshot = node._metrics.snapshot()
        self.assertEqual(snapshot['replan_count'], 1)
        self.assertEqual(snapshot['task_failure_count'], 2)

        client = FakeActionClient(results=[
            {'outcome': 3, 'error_code': 302, 'message': 'device fault'},
        ])
        node = build_node(_client=client, _max_replans=0)
        exit_code = node.run()
        self.assertEqual(exit_code, adapter_module.EXIT_FAILED)
        self.assertEqual(client.sent, 1)
        self.assertEqual(node._metrics.snapshot()['replan_count'], 0)


if __name__ == '__main__':
    unittest.main()
