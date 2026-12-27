from pathlib import Path
import tempfile
import unittest

from ai_task_adapter.capabilities import (
    CapabilityManifestError,
    load_capability_manifest,
)
from ai_task_adapter.model_contract import ModelWorkflowPlan
from ai_task_adapter.plan_validation import (
    belief_report,
    build_replan_request,
    DeviceBelief,
    dry_run_report,
    PlanValidationError,
    PlanValidator,
)

MANIFEST_PATH = (
    Path(__file__).resolve().parents[2]
    / 'runtime_capabilities'
    / 'config'
    / 'capabilities.yaml'
)


def step(workflow='single_task', target='dock_a', duration=1000):
    return ModelWorkflowPlan(workflow, target, duration)


def validator(max_steps=1, requires_ready=None):
    return PlanValidator(
        workflows=['single_task', 'ready_then_task'],
        targets=['dock_a', 'home'],
        max_duration_ms=5000,
        max_steps=max_steps,
        requires_ready=requires_ready,
        target_arguments={'dock_a': 42, 'home': 0},
    )


def fresh_belief(mode=0, fault_code=0, observed_at_ns=1_000_000_000):
    return DeviceBelief(
        mode=mode,
        fault_code=fault_code,
        last_command_id=0,
        device_id='virtual_ecu_1',
        observed_at_ns=observed_at_ns,
    )


class PlanValidationTest(unittest.TestCase):

    def test_too_many_steps_is_rejected(self):
        with self.assertRaises(PlanValidationError) as caught:
            validator(max_steps=2).validate(
                [step(), step(target='home'), step(target='dock_a')],
                now_ns=1_100_000_000,
                belief=fresh_belief(),
            )
        self.assertEqual(caught.exception.code, 'too_many_steps')
        self.assertIn('limit is 2', str(caught.exception))

    def test_empty_plan_and_non_allowlisted_values_are_rejected(self):
        with self.assertRaises(PlanValidationError) as caught:
            validator().validate([], now_ns=1_100_000_000, belief=fresh_belief())
        self.assertEqual(caught.exception.code, 'empty_plan')

        with self.assertRaises(PlanValidationError) as caught:
            validator().validate(
                [step(workflow='teleport')], now_ns=1_100_000_000,
                belief=fresh_belief())
        self.assertEqual(caught.exception.code, 'workflow_not_allowlisted')

        with self.assertRaises(PlanValidationError) as caught:
            validator().validate(
                [step(target='charger')], now_ns=1_100_000_000,
                belief=fresh_belief())
        self.assertEqual(caught.exception.code, 'target_not_allowlisted')

        with self.assertRaises(PlanValidationError) as caught:
            validator().validate(
                [step(duration=6000)], now_ns=1_100_000_000,
                belief=fresh_belief())
        self.assertEqual(caught.exception.code, 'duration_out_of_range')

    def test_total_duration_must_fit_the_budget(self):
        with self.assertRaises(PlanValidationError) as caught:
            validator(max_steps=2).validate(
                [step(duration=1000), step(target='home', duration=1000)],
                now_ns=1_100_000_000,
                belief=fresh_belief(),
                max_total_duration_ms=1500,
            )
        self.assertEqual(caught.exception.code, 'duration_budget_exceeded')

    def test_precondition_failure_names_the_step_and_predicate(self):
        for mode, fault_code in ((2, 302), (1, 0), (0, 302)):
            with self.subTest(mode=mode, fault_code=fault_code):
                with self.assertRaises(PlanValidationError) as caught:
                    validator(max_steps=2).validate(
                        [step(), step(target='home')],
                        now_ns=1_100_000_000,
                        belief=fresh_belief(mode=mode, fault_code=fault_code),
                    )
                error = caught.exception
                self.assertEqual(error.code, 'precondition_unmet')
                self.assertEqual(error.step_index, 0)
                self.assertEqual(error.predicate, 'device_ready')
                self.assertIn(f'fault_code={fault_code}', str(error))

    def test_stale_observation_and_missing_state_policies(self):
        belief = fresh_belief(observed_at_ns=1_000_000_000)
        with self.assertRaises(PlanValidationError) as caught:
            validator().validate(
                [step()], now_ns=1_000_000_000 + 3_001_000_000,
                belief=belief, device_state_ttl_ms=3000)
        self.assertEqual(caught.exception.code, 'stale_device_state')
        self.assertEqual(caught.exception.predicate, 'device_ready')

        with self.assertRaises(PlanValidationError) as caught:
            validator().validate(
                [step()], now_ns=1_100_000_000, belief=None,
                require_device_state=True)
        self.assertEqual(caught.exception.code, 'device_state_unavailable')

        validated = validator().validate(
            [step()], now_ns=1_100_000_000, belief=None,
            require_device_state=False)
        self.assertTrue(validated.assumed_initial_state)
        self.assertEqual(validated.transitions[0]['assumed_initial_state'], True)

    def test_dry_run_reports_expected_transitions_for_a_sequence(self):
        validated = validator(max_steps=2).validate(
            [step(target='dock_a', duration=700), step(target='home', duration=800)],
            now_ns=1_100_000_000,
            belief=fresh_belief(),
        )
        report = dry_run_report(validated)
        self.assertTrue(report['dry_run'])
        self.assertFalse(report['dispatched'])
        self.assertEqual(report['total_duration_ms'], 1500)
        self.assertEqual(len(report['expected_transitions']), 2)
        first, second = report['expected_transitions']
        self.assertEqual(first['step'], 0)
        self.assertEqual(first['target_id'], 'dock_a')
        self.assertEqual(first['from_mode'], 'normal')
        self.assertEqual(first['to_mode'], 'normal')
        self.assertEqual(first['expected_outcome'], 'COMPLETED')
        self.assertEqual(second['step'], 1)
        self.assertEqual(second['target_id'], 'home')
        self.assertFalse(validated.assumed_initial_state)

    def test_workflow_without_ready_precondition_can_run_on_faulted_state(self):
        relaxed = validator(requires_ready={'single_task': False, 'ready_then_task': True})
        validated = relaxed.validate(
            [step()], now_ns=1_100_000_000,
            belief=fresh_belief(mode=2, fault_code=302))
        self.assertEqual(validated.transitions[0]['from_mode'], 'fault')

    def test_belief_report_marks_unavailable_and_stale(self):
        unavailable = belief_report(None, now_ns=0, device_state_ttl_ms=3000)
        self.assertFalse(unavailable['available'])
        self.assertIn('no device state', unavailable['reason'])

        stale = belief_report(
            fresh_belief(mode=2, fault_code=302, observed_at_ns=1_000_000_000),
            now_ns=1_000_000_000 + 4_000_000_000,
            device_state_ttl_ms=3000,
        )
        self.assertTrue(stale['stale'])
        self.assertFalse(stale['available'])
        self.assertEqual(stale['mode'], 'fault')
        self.assertEqual(stale['fault_code'], 302)
        self.assertEqual(stale['age_ms'], 4000)

        fresh = belief_report(
            fresh_belief(observed_at_ns=1_000_000_000),
            now_ns=1_000_000_000 + 100_000_000,
            device_state_ttl_ms=3000,
        )
        self.assertTrue(fresh['available'])
        self.assertFalse(fresh['stale'])
        self.assertEqual(fresh['age_ms'], 100)


class CapabilityManifestTest(unittest.TestCase):

    def test_repository_manifest_supplies_lists_bounds_and_preconditions(self):
        manifest = load_capability_manifest(MANIFEST_PATH)
        self.assertEqual(
            manifest.workflows, ('single_task', 'ready_then_task'))
        self.assertEqual(manifest.targets, ('dock_a', 'home'))
        self.assertEqual(manifest.max_duration_ms, 30000)
        self.assertEqual(manifest.max_steps, 1)
        self.assertEqual(
            manifest.requires_ready,
            {'single_task': True, 'ready_then_task': True},
        )
        self.assertEqual(manifest.target_arguments, {'dock_a': 42, 'home': 0})

        plan_validator = PlanValidator(
            workflows=manifest.workflows,
            targets=manifest.targets,
            max_duration_ms=manifest.max_duration_ms,
            max_steps=manifest.max_steps,
            requires_ready=manifest.requires_ready,
            target_arguments=manifest.target_arguments,
        )
        validated = plan_validator.validate(
            [step(duration=25000)], now_ns=1_100_000_000,
            belief=fresh_belief())
        self.assertEqual(validated.total_duration_ms, 25000)
        with self.assertRaises(PlanValidationError) as caught:
            plan_validator.validate(
                [step(), step(target='home')], now_ns=1_100_000_000,
                belief=fresh_belief())
        self.assertEqual(caught.exception.code, 'too_many_steps')

    def test_malformed_manifests_fail_closed(self):
        cases = {
            'bad version': 'version: 2\nworkflows: {a: {}}\ntargets: {t: {argument: 1}}\n'
                           'limits: {max_duration_ms: 10, max_steps: 1}\n',
            'empty workflows': 'version: 1\nworkflows: {}\n'
                               'targets: {t: {argument: 1}}\n'
                               'limits: {max_duration_ms: 10, max_steps: 1}\n',
            'missing limits': 'version: 1\nworkflows: {a: {}}\n'
                              'targets: {t: {argument: 1}}\n',
            'non-integer argument': 'version: 1\nworkflows: {a: {}}\n'
                                    'targets: {t: {argument: x}}\n'
                                    'limits: {max_duration_ms: 10, max_steps: 1}\n',
            'zero max_steps': 'version: 1\nworkflows: {a: {}}\n'
                              'targets: {t: {argument: 1}}\n'
                              'limits: {max_duration_ms: 10, max_steps: 0}\n',
        }
        for name, text in cases.items():
            with self.subTest(name=name):
                with tempfile.TemporaryDirectory() as directory:
                    path = Path(directory) / 'capabilities.yaml'
                    path.write_text(text, encoding='utf-8')
                    with self.assertRaises(CapabilityManifestError):
                        load_capability_manifest(path)
        with self.assertRaises(CapabilityManifestError):
            load_capability_manifest('/definitely/missing/capabilities.yaml')


class ReplanPromptTest(unittest.TestCase):

    def test_replan_prompt_carries_result_fault_and_device_state(self):
        prompt = build_replan_request(
            'Go to dock_a.',
            failure='ExecuteWorkflow did not complete: outcome=3 error_code=302 '
                    'message=device fault',
            previous_result={'outcome': 3, 'error_code': 302, 'message': 'device fault'},
            device_state={
                'available': True,
                'mode': 'fault',
                'fault_code': 302,
                'age_ms': 120,
                'stale': False,
            },
        )
        self.assertIn('Go to dock_a.', prompt)
        self.assertIn('outcome=3', prompt)
        self.assertIn('error_code=302', prompt)
        self.assertIn('mode=fault', prompt)
        self.assertIn('fault_code=302', prompt)
        self.assertIn('age_ms=120', prompt)
        self.assertIn('Do not repeat a step', prompt)

    def test_replan_prompt_states_when_device_state_is_unavailable(self):
        prompt = build_replan_request(
            'Go to dock_a.',
            failure='plan validation failed: precondition_unmet',
            device_state={'available': False, 'reason': 'no device state observed'},
        )
        self.assertIn('Device state: unavailable', prompt)
        self.assertNotIn('Previous result:', prompt)

    def test_replan_prompt_is_bounded(self):
        prompt = build_replan_request(
            'x' * 5000,
            failure='device fault',
            previous_result={'outcome': 3, 'error_code': 302, 'message': 'y' * 500},
        )
        self.assertLessEqual(len(prompt), 4096)
        self.assertTrue(prompt.endswith('...'))


if __name__ == '__main__':
    unittest.main()
