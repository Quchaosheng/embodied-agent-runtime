"""Session, re-plan and recording behaviour of the resident instruction engine."""

import json
from pathlib import Path
import tempfile
import unittest

from ai_task_adapter import instruction_service as service_module
from ai_task_adapter.exit_codes import EXIT_ACCEPTANCE_UNCONFIRMED
from ai_task_adapter.instruction_service import (
    build_session_prompt,
    DispatchOutcome,
    InstructionService,
    ServiceSettings,
    SessionEntry,
    SessionStore,
    summarize_plan,
)
from ai_task_adapter.model_runtime import (
    BackendResult,
    ModelAdmission,
    ModelBackend,
    ModelRuntimeMetrics,
)
from ai_task_adapter.plan_validation import DeviceBelief, PlanValidator

WORKFLOWS = ('single_task', 'ready_then_task')
TARGETS = ('dock_a', 'home')


def plan(workflow='single_task', target='dock_a', duration=1000):
    return {'outcome': 'plan', 'workflow_id': workflow, 'target_id': target,
            'duration_ms': duration}


class RecordingBackend(ModelBackend):

    def __init__(self, responses, clock=None, advance_ns=0):
        self.responses = list(responses)
        self.prompts = []
        self.contexts = []
        self.clock = clock
        self.advance_ns = advance_ns

    @property
    def name(self):
        return 'recording'

    def invoke(self, context, request):
        self.prompts.append(request)
        self.contexts.append(context)
        if self.clock is not None:
            self.clock.advance(self.advance_ns)
        content = self.responses.pop(0) if len(self.responses) > 1 else self.responses[0]
        return BackendResult(self.name, content, 1_000_000)


class FakeClock:

    def __init__(self, now_ns=1_000_000_000):
        self.now_ns = now_ns

    def __call__(self):
        return self.now_ns

    def advance(self, delta_ns):
        self.now_ns += delta_ns


class ScriptedDispatcher:

    def __init__(self, outcomes=None):
        self.outcomes = list(outcomes or [])
        self.calls = []

    def __call__(self, workflow_plan, request_id, task_id):
        self.calls.append((workflow_plan, request_id, task_id))
        if self.outcomes:
            outcome = self.outcomes.pop(0)
        else:
            outcome = DispatchOutcome(
                exit_code=0, completed=True, outcome=0, error_code=0,
                message='done')
        if callable(outcome):
            outcome = outcome(self.calls[-1])
        return outcome


def make_engine(
    *,
    responses,
    dispatcher=None,
    max_replans=1,
    dry_run=False,
    max_plan_steps=1,
    require_device_state=True,
    record_path='',
    sessions=None,
    clock=None,
    belief_provider=None,
    backend_kwargs=None,
):
    clock = clock or FakeClock()
    belief = DeviceBelief(
        mode=0,
        fault_code=0,
        last_command_id=0,
        device_id='virtual_ecu_1',
        observed_at_ns=clock.now_ns,
    )
    if belief_provider is None:
        def belief_provider():
            return belief
    backend = RecordingBackend(responses, **(backend_kwargs or {}))
    validator = PlanValidator(
        workflows=WORKFLOWS,
        targets=TARGETS,
        max_duration_ms=5000,
        max_steps=max_plan_steps,
    )
    settings = ServiceSettings(
        workflows=WORKFLOWS,
        targets=TARGETS,
        max_duration_ms=5000,
        max_plan_steps=max_plan_steps,
        observation_timestamp_ns=0,
        observation_ttl_ms=5000,
        inference_deadline_ms=2500,
        device_state_ttl_ms=3000,
        require_device_state=require_device_state,
        dry_run=dry_run,
        max_replans=max_replans,
        record_path=record_path,
    )
    metrics = ModelRuntimeMetrics()
    engine = InstructionService(
        settings=settings,
        backend=backend,
        dispatcher=None if dry_run else (dispatcher or ScriptedDispatcher()),
        validator=validator,
        admission=ModelAdmission(
            dedup_window_ms=5000,
            failure_window_ms=60000,
            max_failures=3,
            max_future_skew_ms=1000,
        ),
        metrics=metrics,
        device_state=belief_provider,
        sessions=sessions,
        clock=clock,
    )
    return engine, backend, metrics, clock


class SessionContextTest(unittest.TestCase):

    def test_second_instruction_in_a_session_sees_the_first_result(self):
        dispatcher = ScriptedDispatcher()
        engine, backend, metrics, _ = make_engine(
            responses=[json.dumps(plan()), json.dumps(plan(target='home'))],
            dispatcher=dispatcher,
        )
        first = engine.submit('Go to dock_a.', 'kitchen')
        second = engine.submit('Now go home.', 'kitchen')

        self.assertTrue(first.accepted)
        self.assertEqual(first.exit_code, 0)
        self.assertEqual(first.outcome, 'plan')
        self.assertEqual(first.request_id, backend.contexts[0].request_id)
        self.assertEqual(first.request_id, f'kitchen-{first.request_id.split("-")[1]}-0001')
        self.assertNotEqual(first.request_id, second.request_id)
        self.assertEqual(len(backend.prompts), 2)
        # The first prompt has no history; the second carries the first result.
        self.assertEqual(backend.prompts[0], 'Go to dock_a.')
        self.assertIn('Go to dock_a.', backend.prompts[1])
        self.assertIn('dispatched and completed: single_task->dock_a (1000ms)',
                      backend.prompts[1])
        self.assertIn('Now go home.', backend.prompts[1])
        # Both model calls are attributed to the session and their own request.
        self.assertEqual(backend.contexts[0].session_id, 'kitchen')
        self.assertEqual(backend.contexts[1].session_id, 'kitchen')
        self.assertEqual(backend.contexts[0].request_id, first.request_id)
        self.assertEqual(backend.contexts[1].request_id, second.request_id)
        self.assertEqual(len(dispatcher.calls), 2)
        self.assertEqual(dispatcher.calls[1][0].target_id, 'home')
        entries = engine.sessions.entries('kitchen')
        self.assertEqual([entry.instruction for entry in entries],
                         ['Go to dock_a.', 'Now go home.'])
        snapshot = metrics.snapshot()
        self.assertEqual(snapshot['accepted_count'], 2)
        self.assertEqual(snapshot['task_success_count'], 2)

    def test_explicit_reset_and_sessions_are_isolated(self):
        engine, backend, _, _ = make_engine(
            responses=[json.dumps(plan())], dispatcher=ScriptedDispatcher())
        engine.submit('Go to dock_a.', 'kitchen')
        engine.submit('Go to dock_a.', 'garage')
        self.assertEqual(backend.prompts[1], 'Go to dock_a.')
        self.assertTrue(engine.reset_session('kitchen'))
        self.assertFalse(engine.reset_session('kitchen'))
        engine.submit('Go to dock_a.', 'kitchen')
        self.assertEqual(backend.prompts[2], 'Go to dock_a.')
        self.assertEqual(engine.sessions.session_ids(), ('garage', 'kitchen'))

    def test_session_history_and_session_count_are_bounded(self):
        store = SessionStore(max_entries_per_session=2, max_sessions=2)
        engine, backend, _, _ = make_engine(
            responses=[json.dumps(plan())],
            dispatcher=ScriptedDispatcher(),
            sessions=store,
        )
        for text in ('one', 'two', 'three', 'four'):
            engine.submit(text, 's1')
        self.assertEqual(len(store.entries('s1')), 2)
        # Only the two most recent turns are handed to the model.
        self.assertNotIn('one', backend.prompts[-1])
        self.assertIn('three', backend.prompts[-1])
        self.assertIn('four', backend.prompts[-1])
        engine.submit('other', 's2')
        engine.submit('third', 's3')
        self.assertEqual(store.session_ids(), ('s2', 's3'))

    def test_prompt_is_truncated_to_the_model_request_bound(self):
        entries = [
            SessionEntry(f'instruction {index} ' + 'x' * 300, 'result ' + 'y' * 300,
                         f'r{index}', index)
            for index in range(10)
        ]
        prompt = build_session_prompt('current', entries, max_chars=900)
        self.assertLessEqual(len(prompt), 900)
        self.assertIn('current', prompt)
        self.assertNotIn('instruction 0 ', prompt)
        self.assertEqual(build_session_prompt('plain', []), 'plain')

    def test_summarize_plan_is_stable(self):
        from ai_task_adapter.model_contract import ModelWorkflowPlan
        self.assertEqual(
            summarize_plan([
                ModelWorkflowPlan('single_task', 'dock_a', 1000),
                ModelWorkflowPlan('ready_then_task', 'home', 250),
            ]),
            'single_task->dock_a (1000ms), ready_then_task->home (250ms)',
        )


class SessionOutcomeTest(unittest.TestCase):

    def test_refusal_and_clarification_become_context_for_the_next_turn(self):
        refusal = json.dumps({'outcome': 'refuse', 'reason': 'charger is not allowlisted'})
        clarification = json.dumps({
            'outcome': 'needs_clarification',
            'question': 'Which door?',
            'options': ['dock_a', 'home'],
        })
        engine, backend, metrics, _ = make_engine(
            responses=[refusal, clarification, json.dumps(plan())],
            dispatcher=ScriptedDispatcher(),
        )
        first = engine.submit('Charge the robot.', 's1')
        second = engine.submit('Open the door.', 's1')
        third = engine.submit('Go to dock_a.', 's1')

        self.assertTrue(first.accepted)
        self.assertEqual(first.exit_code, service_module.EXIT_REFUSED)
        self.assertEqual(first.outcome, 'refused')
        self.assertEqual(second.exit_code, service_module.EXIT_CLARIFICATION)
        self.assertEqual(second.outcome, 'needs_clarification')
        self.assertEqual(third.exit_code, 0)
        self.assertIn('refused: charger is not allowlisted', backend.prompts[1])
        self.assertIn('asked for clarification: Which door?', backend.prompts[2])
        self.assertIn("options=['dock_a', 'home']", backend.prompts[2])
        snapshot = metrics.snapshot()
        self.assertEqual(snapshot['refused_count'], 1)
        self.assertEqual(snapshot['clarification_count'], 1)
        self.assertEqual(snapshot['rejected_count'], 0)
        self.assertEqual(snapshot['task_success_count'], 1)

    def test_input_errors_are_reported_without_calling_the_model(self):
        engine, backend, metrics, _ = make_engine(
            responses=[json.dumps(plan())], dispatcher=ScriptedDispatcher())
        for text, session_id in (('', 's'), ('   ', 's'), ('x' * 4097, 's'),
                                 ('go', ''), ('go', '   '), ('go', 's' * 129)):
            with self.subTest(text=len(text), session_id=len(session_id)):
                outcome = engine.submit(text, session_id)
                self.assertFalse(outcome.accepted)
                self.assertEqual(outcome.exit_code, service_module.EXIT_REJECTED)
                self.assertEqual(outcome.outcome, 'rejected')
        self.assertEqual(backend.prompts, [])
        self.assertEqual(metrics.snapshot()['request_count'], 0)


class ReplanEngineTest(unittest.TestCase):

    def test_validation_rejection_is_replanned_once_and_never_dispatched(self):
        rejected = json.dumps({
            'outcome': 'plan',
            'steps': [
                {'workflow_id': 'single_task', 'target_id': 'dock_a', 'duration_ms': 500},
                {'workflow_id': 'single_task', 'target_id': 'home', 'duration_ms': 500},
            ],
        })
        dispatcher = ScriptedDispatcher()
        engine, backend, metrics, _ = make_engine(
            responses=[rejected, json.dumps(plan())],
            dispatcher=dispatcher,
            max_plan_steps=1,
        )
        outcome = engine.submit('Go to dock_a.', 's1')
        self.assertTrue(outcome.accepted)
        self.assertEqual(outcome.exit_code, 0)
        self.assertEqual(outcome.replans_used, 1)
        self.assertEqual(len(backend.prompts), 2)
        self.assertEqual(len(dispatcher.calls), 1)
        self.assertIn('plan validation failed', backend.prompts[1])
        self.assertIn('limit is 1', backend.prompts[1])
        snapshot = metrics.snapshot()
        self.assertEqual(snapshot['replan_count'], 1)
        self.assertEqual(snapshot['reason_counts'], {'plan_rejected': 1})
        self.assertEqual(snapshot['accepted_count'], 1)
        self.assertEqual(
            engine.sessions.entries('s1')[0].outcome,
            'dispatched and completed: single_task->dock_a (1000ms)',
        )

    def test_failed_dispatch_is_replanned_with_result_and_fault_code(self):
        def fail_first(call):
            if len(dispatcher.calls) == 1:
                return DispatchOutcome(
                    exit_code=service_module.EXIT_FAILED,
                    completed=False,
                    outcome=3,
                    error_code=302,
                    message='device fault',
                )
            return DispatchOutcome(exit_code=0, completed=True, message='done')

        dispatcher = ScriptedDispatcher([fail_first])
        # Response 1 is consumed by the first attempt; response 2 by the retry.
        engine, backend, metrics, _ = make_engine(
            responses=[json.dumps(plan()), json.dumps(plan(target='home'))],
            dispatcher=dispatcher,
            max_replans=1,
        )
        outcome = engine.submit('Go to dock_a.', 's1')
        self.assertEqual(outcome.exit_code, 0)
        self.assertEqual(outcome.outcome, 'plan')
        self.assertEqual(outcome.replans_used, 1)
        self.assertEqual(len(dispatcher.calls), 2)
        self.assertEqual(dispatcher.calls[1][0].target_id, 'home')
        self.assertEqual(backend.prompts[0], 'Go to dock_a.')
        retry_prompt = backend.prompts[1]
        self.assertIn('Previous result:', retry_prompt)
        self.assertIn('error_code=302', retry_prompt)
        self.assertIn('Device state: mode=normal', retry_prompt)
        self.assertIn('fault_code=0', retry_prompt)
        self.assertEqual(backend.contexts[1].request_id,
                         backend.contexts[0].request_id + '-replan-1')
        self.assertEqual(dispatcher.calls[1][1], backend.contexts[1].request_id)
        snapshot = metrics.snapshot()
        self.assertEqual(snapshot['replan_count'], 1)
        self.assertEqual(snapshot['task_failure_count'], 1)
        self.assertEqual(snapshot['task_success_count'], 1)

    def test_faulted_device_state_is_in_the_prompt_and_blocks_the_retry(self):
        state = {
            'belief': DeviceBelief(
                mode=0, fault_code=0, last_command_id=0, device_id='virtual_ecu_1',
                observed_at_ns=1_000_000_000),
        }

        def fail_and_fault(call):
            if len(dispatcher.calls) == 1:
                state['belief'] = DeviceBelief(
                    mode=2, fault_code=302, last_command_id=7,
                    device_id='virtual_ecu_1', observed_at_ns=1_000_000_000)
                return DispatchOutcome(
                    exit_code=service_module.EXIT_FAILED,
                    completed=False,
                    outcome=3,
                    error_code=302,
                    message='device fault',
                )
            return DispatchOutcome(exit_code=0, completed=True)

        dispatcher = ScriptedDispatcher([fail_and_fault])
        engine, backend, metrics, _ = make_engine(
            responses=[json.dumps(plan()), json.dumps(plan(target='home'))],
            dispatcher=dispatcher,
            max_replans=1,
            belief_provider=lambda: state['belief'],
        )
        outcome = engine.submit('Go to dock_a.', 's1')
        self.assertEqual(outcome.exit_code, service_module.EXIT_REJECTED)
        self.assertEqual(outcome.outcome, 'rejected')
        self.assertEqual(outcome.replans_used, 1)
        self.assertEqual(len(dispatcher.calls), 1)
        self.assertEqual(len(backend.prompts), 2)
        self.assertIn('mode=fault', backend.prompts[1])
        self.assertIn('fault_code=302', backend.prompts[1])
        snapshot = metrics.snapshot()
        self.assertEqual(snapshot['replan_count'], 1)
        self.assertEqual(snapshot['reason_counts'], {'plan_rejected': 1})
        self.assertEqual(snapshot['task_failure_count'], 1)

    def test_replans_are_bounded_when_dispatch_keeps_failing(self):
        dispatcher = ScriptedDispatcher([
            DispatchOutcome(exit_code=4, completed=False, outcome=3,
                            error_code=302, message='device fault'),
            DispatchOutcome(exit_code=4, completed=False, outcome=3,
                            error_code=302, message='device fault again'),
        ])
        engine, backend, metrics, _ = make_engine(
            responses=[json.dumps(plan())],
            dispatcher=dispatcher,
            max_replans=1,
        )
        outcome = engine.submit('Go to dock_a.', 's1')
        self.assertEqual(outcome.exit_code, service_module.EXIT_FAILED)
        self.assertEqual(outcome.outcome, 'failed')
        self.assertEqual(outcome.replans_used, 1)
        self.assertEqual(len(backend.prompts), 2)
        self.assertEqual(len(dispatcher.calls), 2)
        self.assertEqual(metrics.snapshot()['replan_count'], 1)

    def test_non_retryable_dispatch_outcome_stops_without_a_replan(self):
        dispatcher = ScriptedDispatcher([
            DispatchOutcome(
                exit_code=EXIT_ACCEPTANCE_UNCONFIRMED,
                completed=False,
                message='acceptance unconfirmed',
                retryable=False,
            ),
        ])
        engine, backend, _, _ = make_engine(
            responses=[json.dumps(plan())],
            dispatcher=dispatcher,
            max_replans=2,
        )
        outcome = engine.submit('Go to dock_a.', 's1')
        self.assertEqual(outcome.exit_code, EXIT_ACCEPTANCE_UNCONFIRMED)
        self.assertEqual(outcome.replans_used, 0)
        self.assertEqual(len(backend.prompts), 1)
        self.assertEqual(len(dispatcher.calls), 1)

    def test_stale_plan_is_not_dispatched(self):
        clock = FakeClock()
        dispatcher = ScriptedDispatcher()
        engine, _, metrics, _ = make_engine(
            responses=[json.dumps(plan())],
            dispatcher=dispatcher,
            clock=clock,
            backend_kwargs={'clock': clock, 'advance_ns': 3_000_000_000},
        )
        outcome = engine.submit('Go to dock_a.', 's1')
        self.assertEqual(outcome.exit_code, service_module.EXIT_REJECTED)
        self.assertEqual(len(dispatcher.calls), 0)
        self.assertEqual(
            metrics.snapshot()['reason_counts'], {'model_output_expired': 1})


class DryRunEngineTest(unittest.TestCase):

    def test_dry_run_needs_no_dispatcher_and_records_no_dispatch(self):
        engine, backend, metrics, _ = make_engine(
            responses=[json.dumps(plan())], dry_run=True)
        first = engine.submit('Go to dock_a.', 's1')
        second = engine.submit('Again.', 's1')
        self.assertEqual(first.exit_code, 0)
        self.assertEqual(first.outcome, 'dry_run')
        self.assertEqual(second.outcome, 'dry_run')
        self.assertIn('dry run validated plan: single_task->dock_a (1000ms)',
                      backend.prompts[1])
        snapshot = metrics.snapshot()
        self.assertEqual(snapshot['task_success_count'], 0)
        self.assertEqual(snapshot['task_failure_count'], 0)


class RecordingAttributionTest(unittest.TestCase):

    def test_model_call_result_and_session_are_recorded(self):
        with tempfile.TemporaryDirectory() as directory:
            record_path = Path(directory) / 'records.jsonl'
            dispatcher = ScriptedDispatcher([
                DispatchOutcome(exit_code=4, completed=False, outcome=3,
                                error_code=302, message='device fault'),
                DispatchOutcome(exit_code=0, completed=True, outcome=0,
                                error_code=0, message='done'),
            ])
            engine, _, _, _ = make_engine(
                responses=[json.dumps(plan()), json.dumps(plan(target='home'))],
                dispatcher=dispatcher,
                record_path=str(record_path),
            )
            outcome = engine.submit('Go to dock_a.', 'session-a')
            rows = [
                json.loads(line)
                for line in record_path.read_text(encoding='utf-8').splitlines()
            ]
            raw = record_path.read_text(encoding='utf-8')
        self.assertEqual(outcome.exit_code, 0)
        self.assertEqual(
            [row['status'] for row in rows],
            ['accepted', 'result', 'accepted', 'result'],
        )
        for row in rows:
            self.assertEqual(row['request']['session_id'], 'session-a')
            self.assertTrue(row['request']['request_id'].startswith('session-a-'))
        self.assertEqual(rows[0]['request']['request_id'],
                         rows[1]['request']['request_id'])
        self.assertEqual(rows[2]['request']['request_id'],
                         rows[0]['request']['request_id'] + '-replan-1')
        self.assertEqual(rows[1]['outcome'], 'failed')
        self.assertEqual(rows[1]['detail']['error_code'], 302)
        self.assertEqual(rows[3]['outcome'], 'completed')
        self.assertNotIn('Go to dock_a.', raw)
        self.assertNotIn('Now go home.', raw)


if __name__ == '__main__':
    unittest.main()
