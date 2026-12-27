import json
from pathlib import Path
import tempfile
import unittest

from ai_task_adapter.model_contract import (
    ModelWorkflowPlan,
    parse_model_plan,
    parse_model_response,
)
from ai_task_adapter.model_runtime import (
    BackendResult,
    FaultInjectingBackend,
    make_request_context,
    MockBackend,
    ModelAdmission,
    ModelRecorder,
    ModelRuntimeErrorCode,
    ModelRuntimeMetrics,
    ReplayBackend,
)

REQUEST = 'Go to dock_a.'
RESPONSE = '{"workflow_id":"single_task","target_id":"dock_a","duration_ms":1000}'


def context(request_id='request-1'):
    return make_request_context(
        request_id=request_id,
        request=REQUEST,
        observation_timestamp_ns=1_000_000_000,
        observation_ttl_ms=500,
        inference_deadline_ms=250,
        now_ns=1_010_000_000,
    )


class ModelRuntimeTest(unittest.TestCase):

    def test_context_has_bounded_deadline_and_no_raw_request(self):
        value = context()
        self.assertEqual(value.deadline_ns, 1_260_000_000)
        self.assertFalse(value.expired(1_259_999_999))
        self.assertTrue(value.expired(1_260_000_001))
        self.assertNotIn(REQUEST, json.dumps(value.public_dict()))

    def test_recording_replays_only_one_normalized_plan(self):
        request_context = context()
        result = MockBackend(RESPONSE).invoke(request_context, REQUEST)
        plan = parse_model_plan(RESPONSE, ['single_task'], ['dock_a'], 5000)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'records.jsonl'
            ModelRecorder(path).record(
                request_context,
                result,
                status='accepted',
                reason_code='',
                plan=plan,
            )
            raw = path.read_text(encoding='utf-8')
            self.assertNotIn(REQUEST, raw)
            replay = ReplayBackend(path).invoke(request_context, REQUEST)
        self.assertTrue(replay.succeeded)
        self.assertTrue(replay.replayed)
        self.assertEqual(json.loads(replay.content), json.loads(RESPONSE))

    def test_refusals_and_clarifications_are_recorded_with_reason_and_replay(self):
        request_context = context()
        cases = [
            (
                'refused',
                '{"outcome":"refuse","reason":"dock_a is blocked"}',
                {'reason': 'dock_a is blocked'},
                'refuse',
            ),
            (
                'clarification',
                '{"outcome":"needs_clarification","question":"Which door?",'
                '"options":["dock_a","home"]}',
                {'question': 'Which door?', 'options': ['dock_a', 'home']},
                'needs_clarification',
            ),
        ]
        for status, response, detail, outcome_kind in cases:
            with self.subTest(status=status):
                parsed = parse_model_response(
                    response, ['single_task'], ['dock_a', 'home'], 5000)
                result = MockBackend(response).invoke(request_context, REQUEST)
                with tempfile.TemporaryDirectory() as directory:
                    path = Path(directory) / 'records.jsonl'
                    row = ModelRecorder(path).record(
                        request_context,
                        result,
                        status=status,
                        reason_code='',
                        plan=None,
                        outcome=parsed.kind,
                        detail=detail,
                    )
                    raw = path.read_text(encoding='utf-8')
                    replayed = ReplayBackend(path).invoke(request_context, REQUEST)
                self.assertEqual(row['outcome'], outcome_kind)
                self.assertNotIn(REQUEST, raw)
                self.assertTrue(replayed.succeeded)
                self.assertTrue(replayed.replayed)
                outcome = parse_model_response(
                    replayed.content, ['single_task'], ['dock_a', 'home'], 5000)
                self.assertEqual(outcome.kind, outcome_kind)
                if status == 'refused':
                    self.assertEqual(outcome.reason, 'dock_a is blocked')
                else:
                    self.assertEqual(outcome.options, ('dock_a', 'home'))

    def test_sequence_plan_is_recorded_and_replayed(self):
        request_context = context()
        steps = (
            ModelWorkflowPlan('single_task', 'dock_a', 500),
            ModelWorkflowPlan('ready_then_task', 'home', 700),
        )
        result = MockBackend(RESPONSE).invoke(request_context, REQUEST)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'records.jsonl'
            ModelRecorder(path).record(
                request_context,
                result,
                status='accepted',
                reason_code='',
                plan=None,
                outcome='plan',
                steps=steps,
            )
            replayed = ReplayBackend(path).invoke(request_context, REQUEST)
        self.assertTrue(replayed.succeeded)
        parsed = parse_model_response(
            replayed.content, ['single_task', 'ready_then_task'], ['dock_a', 'home'], 5000)
        self.assertEqual([step.target_id for step in parsed.steps], ['dock_a', 'home'])

    def test_session_id_is_recorded_but_raw_request_is_not(self):
        request_context = make_request_context(
            request_id='request-1',
            request=REQUEST,
            observation_timestamp_ns=1_000_000_000,
            observation_ttl_ms=500,
            inference_deadline_ms=250,
            now_ns=1_010_000_000,
            session_id='session-42',
        )
        result = MockBackend(RESPONSE).invoke(request_context, REQUEST)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'records.jsonl'
            row = ModelRecorder(path).record(
                request_context,
                result,
                status='accepted',
                reason_code='',
                plan=parse_model_plan(RESPONSE, ['single_task'], ['dock_a'], 5000),
            )
            raw = path.read_text(encoding='utf-8')
        self.assertEqual(row['request']['session_id'], 'session-42')
        self.assertEqual(row['request']['request_id'], 'request-1')
        self.assertNotIn(REQUEST, raw)

    def test_result_row_does_not_confuse_replay(self):
        request_context = context()
        result = MockBackend(RESPONSE).invoke(request_context, REQUEST)
        plan = parse_model_plan(RESPONSE, ['single_task'], ['dock_a'], 5000)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'records.jsonl'
            recorder = ModelRecorder(path)
            recorder.record(
                request_context, result, status='accepted', reason_code='', plan=plan)
            recorder.record(
                request_context,
                result,
                status='result',
                reason_code='',
                plan=plan,
                outcome='completed',
                detail={'completed': True, 'outcome': 0, 'error_code': 0},
            )
            replay = ReplayBackend(path).invoke(request_context, REQUEST)
        self.assertTrue(replay.succeeded)
        self.assertEqual(json.loads(replay.content), json.loads(RESPONSE))

    def test_duplicate_recording_match_fails_closed(self):
        request_context = context()
        result = BackendResult('mock', RESPONSE, 10)
        plan = parse_model_plan(RESPONSE, ['single_task'], ['dock_a'], 5000)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'records.jsonl'
            recorder = ModelRecorder(path)
            for _ in range(2):
                recorder.record(
                    request_context,
                    result,
                    status='accepted',
                    reason_code='',
                    plan=plan,
                )
            replay = ReplayBackend(path).invoke(request_context, REQUEST)
        self.assertFalse(replay.succeeded)
        self.assertEqual(replay.error_code, ModelRuntimeErrorCode.REPLAY_MISS)

    def test_malformed_recording_is_rejected_during_load(self):
        malformed = {
            'schema_version': 'model-runtime-record/v1',
            'request': {'output_version': 'workflow-plan/v1'},
            'result': {'latency_ns': 10},
            'status': 'accepted',
            'plan': json.loads(RESPONSE),
        }
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'records.jsonl'
            path.write_text(json.dumps(malformed) + '\n', encoding='utf-8')
            with self.assertRaisesRegex(ValueError, 'invalid model recording fields'):
                ReplayBackend(path)

    def test_fault_modes_never_return_a_command(self):
        expected = {
            'timeout': ModelRuntimeErrorCode.TIMEOUT,
            'duplicate_response': ModelRuntimeErrorCode.DUPLICATE_RESPONSE,
            'service_crash': ModelRuntimeErrorCode.SERVICE_CRASH,
            'stale_output': ModelRuntimeErrorCode.STALE_OUTPUT,
            'fallback_storm': ModelRuntimeErrorCode.FALLBACK_STORM,
        }
        for mode, error_code in expected.items():
            with self.subTest(mode=mode):
                result = FaultInjectingBackend(MockBackend(RESPONSE), mode).invoke(
                    context(), REQUEST
                )
                self.assertFalse(result.succeeded)
                self.assertEqual(result.error_code, error_code)

    def test_admission_rejects_duplicate_stale_future_and_failure_storm(self):
        admission = ModelAdmission(
            dedup_window_ms=100,
            failure_window_ms=50,
            max_failures=3,
            max_future_skew_ms=10,
        )
        request_context = context()
        self.assertEqual(admission.admit(request_context, 1_010_000_000), '')
        self.assertEqual(
            admission.admit(request_context, 1_011_000_000), 'duplicate_request'
        )
        self.assertEqual(
            admission.output_allowed(request_context, 1_270_000_000),
            'model_output_expired',
        )
        future = make_request_context(
            request_id='future',
            request=REQUEST,
            observation_timestamp_ns=2_000_000_000,
            observation_ttl_ms=500,
            inference_deadline_ms=250,
            now_ns=1_000_000_000,
        )
        self.assertEqual(
            admission.admit(future, 1_000_000_000), 'observation_timestamp_future'
        )
        self.assertFalse(admission.note_backend_failure(3_000_000_000))
        self.assertFalse(admission.note_backend_failure(3_010_000_000))
        self.assertTrue(admission.note_backend_failure(3_020_000_000))

    def test_metrics_report_latency_rejection_degradation_and_task_success(self):
        metrics = ModelRuntimeMetrics()
        metrics.begin_request()
        metrics.note_backend(BackendResult('mock', RESPONSE, 1_000_000))
        metrics.note_acceptance()
        metrics.note_task(True)
        metrics.begin_request()
        metrics.note_backend(
            BackendResult('openai_compatible', None, 3_000_000, 'timeout'),
            degraded=True,
        )
        metrics.note_rejection('timeout')
        report = metrics.snapshot()
        self.assertEqual(report['rejection_rate'], 0.5)
        self.assertEqual(report['degradation_rate'], 0.5)
        self.assertEqual(report['task_success_rate'], 1.0)
        self.assertEqual(report['model_latency_ms']['p50'], 2.0)
        self.assertEqual(report['reason_counts'], {'timeout': 1})

    def test_refusal_and_clarification_are_not_counted_as_plan_failures(self):
        metrics = ModelRuntimeMetrics()
        metrics.begin_request()
        metrics.note_backend(BackendResult('mock', 'refuse', 1_000_000))
        metrics.note_refusal('outside the allowlist')
        metrics.begin_request()
        metrics.note_backend(BackendResult('mock', 'clarify', 1_000_000))
        metrics.note_clarification()
        metrics.begin_request()
        metrics.note_rejection('invalid_plan')
        report = metrics.snapshot()
        self.assertEqual(report['request_count'], 3)
        self.assertEqual(report['refused_count'], 1)
        self.assertEqual(report['clarification_count'], 1)
        self.assertEqual(report['rejected_count'], 1)
        self.assertEqual(report['rejection_rate'], 1 / 3)
        self.assertEqual(report['refusal_rate'], 1 / 3)
        self.assertEqual(report['clarification_rate'], 1 / 3)
        self.assertEqual(
            report['refusal_reason_counts'], {'outside the allowlist': 1})
        self.assertEqual(report['reason_counts'], {'invalid_plan': 1})
        self.assertEqual(report['schema_version'], 'model-runtime-metrics/v2')

    def test_failure_window_survives_a_new_instance_when_a_path_is_given(self):
        # The adapter builds one node per invocation, so in-process history can
        # never reach a storm threshold; a persisted file is what makes the
        # configured limit mean anything.
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory) / 'failures.json'
            for index in range(3):
                admission = ModelAdmission(
                    dedup_window_ms=5000,
                    failure_window_ms=60000,
                    max_failures=3,
                    max_future_skew_ms=100,
                    failure_state_path=str(state),
                )
                storm = admission.note_backend_failure(1_000 + index)
                self.assertEqual(storm, index == 2)

    def test_failure_window_stays_in_process_without_a_path(self):
        for index in range(3):
            admission = ModelAdmission(
                dedup_window_ms=5000,
                failure_window_ms=60000,
                max_failures=3,
                max_future_skew_ms=100,
            )
            # Documented behaviour: one invocation cannot accumulate.
            self.assertFalse(admission.note_backend_failure(1_000 + index))

    def test_unwritable_failure_state_degrades_instead_of_raising(self):
        admission = ModelAdmission(
            dedup_window_ms=5000,
            failure_window_ms=60000,
            max_failures=3,
            max_future_skew_ms=100,
            failure_state_path='/proc/definitely/not/writable/failures.json',
        )
        self.assertFalse(admission.note_backend_failure(1_000))

    def test_node_wires_explicit_backends_without_implicit_mock_fallback(self):
        node = Path(__file__).resolve().parents[1] / 'scripts/ai_model_adapter_node.py'
        source = node.read_text(encoding='utf-8')
        for parameter in (
            'observation_ttl_ms',
            'inference_deadline_ms',
            'model_output_version',
            'model_record_path',
            'model_replay_path',
            'model_metrics_path',
            'model_fault_mode',
        ):
            self.assertIn(parameter, source)
        self.assertIn("self._mode == 'mock'", source)
        self.assertIn("self._mode == 'replay'", source)
        self.assertNotIn('fallback_to_mock', source)
        self.assertNotIn('MockBackend(', source.split('def _build_backend', 1)[0])


if __name__ == '__main__':
    unittest.main()
