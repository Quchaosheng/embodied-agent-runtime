"""Integration tests for the resident AI instruction service over real ROS 2."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import uuid

SCRIPT_DIR = Path(__file__).resolve().parents[1] / 'scripts'
PACKAGE_DIR = Path(__file__).resolve().parents[1]
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))
if str(PACKAGE_DIR) not in sys.path:
    sys.path.insert(0, str(PACKAGE_DIR))


def _ros_site_paths():
    """Directories that hold rclpy and installed interface Python modules."""
    prefixes = [
        os.environ.get('AMENT_PREFIX_PATH', ''),
        os.environ.get('COLCON_PREFIX_PATH', ''),
        os.environ.get('ROS_PREFIX_PATH', ''),
        os.environ.get('ROS_DISTRO_ROOT', ''),
    ]
    candidates = [
        Path(value) for prefix in prefixes
        for value in prefix.split(os.pathsep) if value
    ]
    candidates.append(Path('/opt/ros') / os.environ.get('ROS_DISTRO', 'jazzy'))
    py = f'python{sys.version_info.major}.{sys.version_info.minor}'
    found = []
    for prefix in candidates:
        site = prefix / 'lib' / py / 'site-packages'
        if site.is_dir():
            found.append(str(site))
    return found


def _add_ros_python_path():
    """Make rclpy and installed interfaces importable when ctest replaces PYTHONPATH."""
    for site in _ros_site_paths():
        if site not in sys.path:
            sys.path.append(site)


_add_ros_python_path()

import ai_instruction_service_node as service_module  # noqa: E402
from ai_task_adapter.instruction_service import (  # noqa: E402
    build_session_prompt,
    prompt_fingerprint,
    SessionEntry,
)
from ai_task_adapter.model_contract import parse_model_response  # noqa: E402
from ai_task_adapter.model_runtime import (  # noqa: E402
    make_request_context,
    MockBackend,
    ModelRecorder,
)
import rclpy  # noqa: E402
from rclpy.action import ActionServer, CancelResponse, GoalResponse  # noqa: E402
from rclpy.executors import MultiThreadedExecutor  # noqa: E402
from rclpy.node import Node  # noqa: E402
from robot_task_interfaces.action import ExecuteWorkflow  # noqa: E402
from robot_task_interfaces.msg import DeviceState  # noqa: E402
from robot_task_interfaces.srv import (  # noqa: E402
    ResetInstructionSession,
    SubmitInstruction,
)

WORKFLOWS = ['single_task', 'ready_then_task']
TARGETS = ['dock_a', 'home']


def _new_marker():
    return uuid.uuid4().hex[:8]


def _append_replay_record(path, request_text, plan):
    context = make_request_context(
        request_id='replay-fixture',
        request=request_text,
        observation_timestamp_ns=0,
        observation_ttl_ms=3000,
        inference_deadline_ms=2500,
        now_ns=0,
    )
    content = json.dumps(plan)
    result = MockBackend(content).invoke(context, request_text)
    outcome = parse_model_response(content, WORKFLOWS, TARGETS, 5000)
    ModelRecorder(path).record(
        context, result, status='accepted', reason_code='', plan=outcome.plan)


class _Harness:
    """Start the service node plus a client node, and tear both down."""

    def __init__(self, overrides):
        self.suffix = _new_marker()
        self.submit_name = f'test_submit_{self.suffix}'
        self.reset_name = f'test_reset_{self.suffix}'
        params = {
            'submit_service_name': self.submit_name,
            'reset_service_name': self.reset_name,
        }
        params.update(overrides)
        self.node = service_module.AiInstructionServiceNode(parameter_overrides=params)
        self.executor = MultiThreadedExecutor(num_threads=4)
        self.executor.add_node(self.node)
        self.thread = threading.Thread(target=self.executor.spin, daemon=True)
        self.thread.start()
        self.client_node = Node(f'ai_instruction_client_test_{self.suffix}')
        self.submit_client = self.client_node.create_client(
            SubmitInstruction, self.submit_name)
        self.reset_client = self.client_node.create_client(
            ResetInstructionSession, self.reset_name)

    def wait_ready(self, timeout_sec=5.0):
        deadline = time.monotonic() + timeout_sec
        while time.monotonic() < deadline:
            rclpy.spin_once(self.client_node, timeout_sec=0.05)
            if (self.submit_client.service_is_ready()
                    and self.reset_client.service_is_ready()):
                return True
        return False

    def _call(self, client, request, timeout_sec=20.0):
        future = client.call_async(request)
        deadline = time.monotonic() + timeout_sec
        while not future.done() and time.monotonic() < deadline:
            rclpy.spin_once(self.client_node, timeout_sec=0.05)
        if not future.done():
            raise RuntimeError('service call timed out')
        return future.result()

    def submit(self, text, session_id):
        request = SubmitInstruction.Request()
        request.text = text
        request.session_id = session_id
        return self._call(self.submit_client, request)

    def reset(self, session_id):
        request = ResetInstructionSession.Request()
        request.session_id = session_id
        return self._call(self.reset_client, request)

    def shutdown(self):
        self.submit_client.destroy()
        self.reset_client.destroy()
        self.client_node.destroy_node()
        self.executor.shutdown()
        self.thread.join(timeout=5.0)
        self.node.destroy_node()


class InstructionServiceNodeTest(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        rclpy.init()

    @classmethod
    def tearDownClass(cls):
        rclpy.shutdown()

    def test_two_instructions_in_one_session_second_sees_first_result(self):
        with tempfile.TemporaryDirectory() as directory:
            replay_path = Path(directory) / 'replay.jsonl'
            record_path = Path(directory) / 'records.jsonl'
            first_plan = {
                'workflow_id': 'single_task', 'target_id': 'dock_a', 'duration_ms': 1000}
            second_plan = {
                'workflow_id': 'single_task', 'target_id': 'home', 'duration_ms': 2000}
            _append_replay_record(replay_path, 'Go to dock_a.', first_plan)
            # Predict the exact second prompt: the first turn's result is the
            # dry-run summary the engine records in the session.
            first_summary = 'dry run validated plan: single_task->dock_a (1000ms)'
            expected_second_prompt = build_session_prompt(
                'Go now to home.',
                [SessionEntry('Go to dock_a.', first_summary, 'handle-1', 0)],
            )
            _append_replay_record(replay_path, expected_second_prompt, second_plan)

            harness = _Harness({
                'mode': 'replay',
                'model_replay_path': str(replay_path),
                'model_record_path': str(record_path),
                'dry_run': True,
                'require_device_state': False,
            })
            try:
                self.assertTrue(harness.wait_ready())
                first = harness.submit('Go to dock_a.', 'kitchen')
                second = harness.submit('Go now to home.', 'kitchen')
                reset = harness.reset('kitchen')
                after_reset = harness.submit('Go to dock_a.', 'kitchen')
                reset_again = harness.reset('kitchen')
                entries = harness.node.engine.sessions.entries('kitchen')
                rows = [
                    json.loads(line)
                    for line in record_path.read_text(encoding='utf-8').splitlines()
                ]
            finally:
                harness.shutdown()

        self.assertTrue(first.accepted)
        self.assertEqual(first.exit_code, 0)
        self.assertEqual(first.outcome, 'dry_run')
        self.assertTrue(first.request_id.startswith('kitchen-'))
        self.assertTrue(second.accepted)
        self.assertEqual(second.exit_code, 0)
        self.assertIn('single_task->home', second.message)
        self.assertNotEqual(first.request_id, second.request_id)
        self.assertTrue(reset.cleared)
        self.assertIn('cleared=True', f'cleared={reset.cleared}')
        # With the session cleared the prompt is the bare instruction again, so
        # it matches the first recording and not the history-carrying one.
        self.assertTrue(after_reset.accepted)
        self.assertEqual(after_reset.exit_code, 0)
        # The post-reset instruction created a fresh turn, so the next reset
        # finds and clears it.
        self.assertTrue(reset_again.cleared)
        self.assertEqual(len(entries), 0)
        # Rows: first attempt, second attempt, and the post-reset attempt.
        self.assertEqual([row['status'] for row in rows], ['accepted'] * 3)
        self.assertEqual(
            [row['request']['request_id'] for row in rows],
            [first.request_id, second.request_id, after_reset.request_id],
        )
        self.assertTrue(all(row['request']['session_id'] == 'kitchen' for row in rows))
        self.assertEqual(
            rows[0]['request']['request_fingerprint'],
            prompt_fingerprint('Go to dock_a.'),
        )
        self.assertEqual(
            rows[1]['request']['request_fingerprint'],
            prompt_fingerprint(expected_second_prompt),
        )
        self.assertIn('assistant result:', expected_second_prompt)
        self.assertEqual(
            rows[2]['request']['request_fingerprint'],
            prompt_fingerprint('Go to dock_a.'),
        )

    def test_invalid_input_and_unknown_reset_are_reported(self):
        harness = _Harness({
            'mode': 'mock',
            'dry_run': True,
            'require_device_state': False,
        })
        try:
            self.assertTrue(harness.wait_ready())
            empty = harness.submit('   ', 'kitchen')
            no_session = harness.submit('Go to dock_a.', '  ')
            reset = harness.reset('missing-session')
        finally:
            harness.shutdown()
        self.assertFalse(empty.accepted)
        self.assertEqual(empty.exit_code, 2)
        self.assertEqual(empty.outcome, 'rejected')
        self.assertIn('empty', empty.message)
        self.assertFalse(no_session.accepted)
        self.assertEqual(no_session.exit_code, 2)
        self.assertFalse(reset.cleared)

    def test_device_state_topic_gates_the_plan(self):
        topic = f'test_device_state_{_new_marker()}'
        harness = _Harness({
            'mode': 'mock',
            'dry_run': True,
            'require_device_state': True,
            'device_state_topic': topic,
            'device_state_ttl_ms': 5000,
        })
        publisher = harness.client_node.create_publisher(DeviceState, topic, 10)
        try:
            self.assertTrue(harness.wait_ready())
            missing = harness.submit('Go to dock_a.', 'ops')

            fault = DeviceState()
            fault.device_id = 'virtual_ecu_1'
            fault.mode = DeviceState.FAULT
            fault.fault_code = 302
            fault.last_command_id = 7
            deadline = time.monotonic() + 3.0
            while time.monotonic() < deadline:
                publisher.publish(fault)
                rclpy.spin_once(harness.client_node, timeout_sec=0.05)
                if (harness.node._device_belief is not None
                        and harness.node._device_belief.fault_code == 302):
                    break
            faulted = harness.submit('Go to dock_a.', 'ops')

            normal = DeviceState()
            normal.device_id = 'virtual_ecu_1'
            normal.mode = DeviceState.NORMAL
            normal.fault_code = 0
            deadline = time.monotonic() + 3.0
            while time.monotonic() < deadline:
                publisher.publish(normal)
                rclpy.spin_once(harness.client_node, timeout_sec=0.05)
                if (harness.node._device_belief is not None
                        and harness.node._device_belief.mode == DeviceState.NORMAL):
                    break
            ready = harness.submit('Go to dock_a.', 'ops')
        finally:
            harness.shutdown()

        # The service accepted the request (valid text/session); the *plan* was
        # rejected with exit code 2 and an explained outcome.
        self.assertTrue(missing.accepted)
        self.assertEqual(missing.exit_code, 2)
        self.assertEqual(missing.outcome, 'rejected')
        self.assertIn('no device state', missing.message)
        self.assertTrue(faulted.accepted)
        self.assertEqual(faulted.exit_code, 2)
        self.assertEqual(faulted.outcome, 'rejected')
        self.assertIn('requires device_ready', faulted.message)
        self.assertIn('fault_code=302', faulted.message)
        self.assertTrue(ready.accepted)
        self.assertEqual(ready.exit_code, 0)
        self.assertEqual(ready.outcome, 'dry_run')


class _FakeWorkflowServer(Node):
    """Accepts ExecuteWorkflow goals and answers from a scripted outcome list."""

    def __init__(self, outcomes, suffix):
        super().__init__(f'fake_workflow_server_{suffix}')
        self._outcomes = list(outcomes)
        self.goals = []
        self._server = ActionServer(
            self,
            ExecuteWorkflow,
            'execute_workflow',
            execute_callback=self._execute,
            goal_callback=self._goal,
            cancel_callback=self._cancel,
        )

    @staticmethod
    def _goal(_goal_request):
        return GoalResponse.ACCEPT

    @staticmethod
    def _cancel(_goal_handle):
        return CancelResponse.ACCEPT

    def _execute(self, goal_handle):
        goal = goal_handle.request
        self.goals.append({
            'request_id': goal.request_id,
            'task_id': goal.task_id,
            'workflow_id': goal.workflow_id,
            'target_id': goal.target_id,
        })
        outcome, error_code, message = (
            self._outcomes.pop(0) if self._outcomes else (0, 0, 'done'))
        result = ExecuteWorkflow.Result()
        result.outcome = outcome
        result.error_code = error_code
        result.message = message
        goal_handle.succeed()
        return result


class InstructionServiceDispatchTest(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        rclpy.init()

    @classmethod
    def tearDownClass(cls):
        rclpy.shutdown()

    def test_resident_service_dispatches_and_replans_after_device_fault(self):
        suffix = _new_marker()
        server_node = _FakeWorkflowServer([(3, 302, 'device fault'), (0, 0, 'done')], suffix)
        server_executor = MultiThreadedExecutor(num_threads=2)
        server_executor.add_node(server_node)
        server_thread = threading.Thread(target=server_executor.spin, daemon=True)
        server_thread.start()
        harness = _Harness({
            'mode': 'mock',
            'dry_run': False,
            'require_device_state': False,
            'max_replans': 1,
        })
        try:
            self.assertTrue(harness.wait_ready())
            deadline = time.monotonic() + 5.0
            while time.monotonic() < deadline and not harness.node._client.server_is_ready():
                rclpy.spin_once(harness.client_node, timeout_sec=0.05)
            outcome = harness.submit('Go to dock_a.', 'session-dispatch')
            goals = list(server_node.goals)
            snapshot = harness.node._metrics.snapshot()
        finally:
            harness.shutdown()
            server_executor.shutdown()
            server_thread.join(timeout=5.0)
            server_node.destroy_node()

        self.assertTrue(outcome.accepted)
        self.assertEqual(outcome.exit_code, 0)
        self.assertEqual(outcome.outcome, 'plan')
        self.assertIn('single_task->dock_a', outcome.message)
        self.assertEqual(len(goals), 2)
        self.assertEqual(goals[0]['task_id'], outcome.request_id)
        self.assertEqual(goals[1]['task_id'], outcome.request_id + '-replan-1')
        self.assertEqual(goals[0]['workflow_id'], 'single_task')
        self.assertEqual(goals[0]['target_id'], 'dock_a')
        self.assertEqual(snapshot['replan_count'], 1)
        self.assertEqual(snapshot['task_failure_count'], 1)
        self.assertEqual(snapshot['task_success_count'], 1)


class ThinClientTest(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        rclpy.init()

    @classmethod
    def tearDownClass(cls):
        rclpy.shutdown()

    def _client_env(self):
        env = dict(os.environ)
        entries = [str(PACKAGE_DIR), *_ros_site_paths()]
        existing = env.get('PYTHONPATH', '')
        if existing:
            entries.append(existing)
        env['PYTHONPATH'] = os.pathsep.join(entries)
        return env

    def test_thin_client_submits_and_resets_through_the_service(self):
        harness = _Harness({
            'mode': 'mock',
            'dry_run': True,
            'require_device_state': False,
        })
        try:
            self.assertTrue(harness.wait_ready())
            submit = subprocess.run(
                [
                    sys.executable, str(SCRIPT_DIR / 'submit_instruction_client.py'),
                    '--service-name', harness.submit_name,
                    '--reset-service-name', harness.reset_name,
                    '--session-id', 'cli-session',
                    '--timeout-sec', '20',
                    '--',
                    'Go to dock_a.',
                ],
                capture_output=True,
                text=True,
                timeout=30,
                env=self._client_env(),
                check=False,
            )
            reset = subprocess.run(
                [
                    sys.executable, str(SCRIPT_DIR / 'submit_instruction_client.py'),
                    '--service-name', harness.submit_name,
                    '--reset-service-name', harness.reset_name,
                    '--session-id', 'cli-session',
                    '--timeout-sec', '20',
                    '--reset',
                ],
                capture_output=True,
                text=True,
                timeout=30,
                env=self._client_env(),
                check=False,
            )
        finally:
            harness.shutdown()
        self.assertEqual(submit.returncode, 0, submit.stderr)
        self.assertIn('accepted=True', submit.stdout)
        self.assertIn('outcome=dry_run', submit.stdout)
        self.assertIn('request_id=cli-session-', submit.stdout)
        self.assertEqual(reset.returncode, 0, reset.stderr)
        self.assertIn('cleared=True', reset.stdout)


if __name__ == '__main__':
    unittest.main()
