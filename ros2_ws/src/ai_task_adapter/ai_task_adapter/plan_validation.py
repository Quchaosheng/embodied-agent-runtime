"""
Validate a model plan against the manifest and a belief about the device.

The parser in :mod:`model_contract` only checks the shape and the allowlists.
This module replays the plan forward over a small state model before anything is
dispatched, and reports *why* a plan was refused at a specific step. The same
replay is the dry-run: it returns the expected state transitions without moving
the device.

The vocabulary is deliberately limited to what the repository can observe
today. The capability manifest declares ``requires_ready`` per workflow, and the
state model knows the device mode, fault code and freshness of the last
``DeviceState`` observation. Richer skill preconditions (``holding_object``,
per-skill parameter envelopes and risk levels) belong to the skill library
(#102 / #130) and are not invented here.
"""

from __future__ import annotations

from dataclasses import dataclass
import json
from typing import Iterable, Mapping, Sequence

try:
    from .model_contract import ModelWorkflowPlan
except ImportError:
    from model_contract import ModelWorkflowPlan  # type: ignore

DEVICE_MODE_NORMAL = 0
DEVICE_MODE_BUSY = 1
DEVICE_MODE_FAULT = 2
DEVICE_MODE_STOPPED = 3
DEVICE_MODE_NAMES = {
    DEVICE_MODE_NORMAL: 'normal',
    DEVICE_MODE_BUSY: 'busy',
    DEVICE_MODE_FAULT: 'fault',
    DEVICE_MODE_STOPPED: 'stopped',
}

PRECONDITION_DEVICE_READY = 'device_ready'

MAX_PROMPT_CHARS = 4096


class PlanValidationError(ValueError):
    """A typed refusal: a plan that must not be dispatched, and why."""

    def __init__(
        self,
        code: str,
        message: str,
        *,
        step_index: int | None = None,
        predicate: str = '',
    ) -> None:
        super().__init__(message)
        self.code = code
        self.step_index = step_index
        self.predicate = predicate

    def public_dict(self) -> dict[str, object]:
        return {
            'code': self.code,
            'step_index': self.step_index,
            'predicate': self.predicate,
            'message': str(self),
        }


@dataclass(frozen=True)
class DeviceBelief:
    """
    The last observed device state plus when it was observed.

    ``observed_at_ns`` is a monotonic timestamp taken when the adapter received
    the message. ``None`` means no state has ever been observed; that is
    different from a stale observation, which is refused.
    """

    mode: int = DEVICE_MODE_NORMAL
    fault_code: int = 0
    last_command_id: int = 0
    device_id: str = ''
    observed_at_ns: int | None = None

    @property
    def mode_name(self) -> str:
        return DEVICE_MODE_NAMES.get(self.mode, f'unknown({self.mode})')

    @property
    def ready(self) -> bool:
        return self.mode == DEVICE_MODE_NORMAL and self.fault_code == 0


@dataclass(frozen=True)
class ValidatedPlan:
    steps: tuple[ModelWorkflowPlan, ...]
    transitions: tuple[dict[str, object], ...]
    total_duration_ms: int
    assumed_initial_state: bool


class PlanValidator:
    """Check a bounded plan in order against the manifest and a state model."""

    def __init__(
        self,
        *,
        workflows: Iterable[str],
        targets: Iterable[str],
        max_duration_ms: int,
        max_steps: int = 1,
        requires_ready: Mapping[str, bool] | None = None,
        target_arguments: Mapping[str, int] | None = None,
    ) -> None:
        workflow_list = list(workflows)
        target_list = list(targets)
        if not workflow_list or not target_list:
            raise ValueError('workflow and target allowlists must not be empty')
        if max_duration_ms <= 0 or max_steps <= 0:
            raise ValueError('max_duration_ms and max_steps must be positive')
        self._workflows = frozenset(workflow_list)
        self._targets = frozenset(target_list)
        self._max_duration_ms = int(max_duration_ms)
        self._max_steps = int(max_steps)
        ready = dict(requires_ready or {})
        self._requires_ready = {
            workflow_id: bool(ready.get(workflow_id, True))
            for workflow_id in workflow_list
        }
        self._target_arguments = dict(target_arguments or {})

    @property
    def max_steps(self) -> int:
        return self._max_steps

    @property
    def max_duration_ms(self) -> int:
        return self._max_duration_ms

    def validate(
        self,
        steps: Sequence[ModelWorkflowPlan],
        *,
        now_ns: int,
        belief: DeviceBelief | None = None,
        device_state_ttl_ms: int = 3000,
        require_device_state: bool = False,
        max_total_duration_ms: int | None = None,
    ) -> ValidatedPlan:
        step_list = list(steps)
        self._check_shape(step_list, max_total_duration_ms)
        initial_mode, initial_fault, assumed = self._initial_state(
            belief, now_ns, device_state_ttl_ms, require_device_state)

        mode = initial_mode
        fault_code = initial_fault
        transitions: list[dict[str, object]] = []
        for index, step in enumerate(step_list):
            if self._requires_ready[step.workflow_id]:
                reason = self._device_ready_failure(mode, fault_code, assumed)
                if reason:
                    raise PlanValidationError(
                        'precondition_unmet',
                        f'step {index} ({step.workflow_id}) requires '
                        f'{PRECONDITION_DEVICE_READY} but {reason}',
                        step_index=index,
                        predicate=PRECONDITION_DEVICE_READY,
                    )
            transitions.append({
                'step': index,
                'workflow_id': step.workflow_id,
                'target_id': step.target_id,
                'duration_ms': step.duration_ms,
                'from_mode': DEVICE_MODE_NAMES.get(mode, str(mode)),
                'to_mode': DEVICE_MODE_NAMES[DEVICE_MODE_NORMAL],
                'assumed_initial_state': assumed,
                'expected_outcome': 'COMPLETED',
            })
            mode = DEVICE_MODE_NORMAL
            fault_code = 0

        return ValidatedPlan(
            steps=tuple(step_list),
            transitions=tuple(transitions),
            total_duration_ms=sum(step.duration_ms for step in step_list),
            assumed_initial_state=assumed,
        )

    def _check_shape(
        self,
        steps: Sequence[ModelWorkflowPlan],
        max_total_duration_ms: int | None,
    ) -> None:
        if not steps:
            raise PlanValidationError('empty_plan', 'plan must contain at least one step')
        if len(steps) > self._max_steps:
            raise PlanValidationError(
                'too_many_steps',
                f'plan has {len(steps)} steps; the limit is {self._max_steps}',
            )
        total_ms = 0
        for index, step in enumerate(steps):
            if step.workflow_id not in self._workflows:
                raise PlanValidationError(
                    'workflow_not_allowlisted',
                    f'step {index} names workflow {step.workflow_id!r}, '
                    'which is not in the manifest',
                    step_index=index,
                )
            if step.target_id not in self._targets:
                raise PlanValidationError(
                    'target_not_allowlisted',
                    f'step {index} names target {step.target_id!r}, '
                    'which is not in the manifest',
                    step_index=index,
                )
            if self._target_arguments and step.target_id not in self._target_arguments:
                raise PlanValidationError(
                    'target_argument_missing',
                    f'step {index} target {step.target_id!r} has no argument in the manifest',
                    step_index=index,
                )
            if (
                isinstance(step.duration_ms, bool)
                or not isinstance(step.duration_ms, int)
                or step.duration_ms <= 0
                or step.duration_ms > self._max_duration_ms
            ):
                raise PlanValidationError(
                    'duration_out_of_range',
                    f'step {index} duration_ms={step.duration_ms!r} is outside '
                    f'1..{self._max_duration_ms}',
                    step_index=index,
                )
            total_ms += step.duration_ms
        if max_total_duration_ms is not None and total_ms > max_total_duration_ms:
            raise PlanValidationError(
                'duration_budget_exceeded',
                f'plan declares {total_ms} ms, which exceeds the '
                f'{max_total_duration_ms} ms budget',
            )

    def _initial_state(
        self,
        belief: DeviceBelief | None,
        now_ns: int,
        device_state_ttl_ms: int,
        require_device_state: bool,
    ) -> tuple[int, int, bool]:
        if belief is None or belief.observed_at_ns is None:
            if require_device_state:
                raise PlanValidationError(
                    'device_state_unavailable',
                    'no device state has been observed; cannot verify '
                    f'{PRECONDITION_DEVICE_READY}',
                    predicate=PRECONDITION_DEVICE_READY,
                )
            return DEVICE_MODE_NORMAL, 0, True
        if device_state_ttl_ms <= 0:
            raise PlanValidationError(
                'device_state_unavailable', 'device_state_ttl_ms must be positive')
        age_ns = now_ns - belief.observed_at_ns
        if age_ns > device_state_ttl_ms * 1_000_000:
            raise PlanValidationError(
                'stale_device_state',
                f'last device state is {age_ns // 1_000_000} ms old; '
                f'the limit is {device_state_ttl_ms} ms',
                predicate=PRECONDITION_DEVICE_READY,
            )
        return belief.mode, belief.fault_code, False

    @staticmethod
    def _device_ready_failure(mode: int, fault_code: int, assumed: bool) -> str:
        if assumed:
            return ''
        if mode != DEVICE_MODE_NORMAL:
            return (
                f'device mode is {DEVICE_MODE_NAMES.get(mode, str(mode))}'
                f' (fault_code={fault_code})'
            )
        if fault_code != 0:
            return f'device reports fault_code={fault_code}'
        return ''


def dry_run_report(validated: ValidatedPlan) -> dict[str, object]:
    """Return the validated plan and expected transitions as one serialisable dict."""
    return {
        'dry_run': True,
        'plan': [
            {
                'workflow_id': step.workflow_id,
                'target_id': step.target_id,
                'duration_ms': step.duration_ms,
            }
            for step in validated.steps
        ],
        'total_duration_ms': validated.total_duration_ms,
        'assumed_initial_state': validated.assumed_initial_state,
        'expected_transitions': list(validated.transitions),
        'dispatched': False,
    }


def belief_report(
    belief: DeviceBelief | None,
    *,
    now_ns: int,
    device_state_ttl_ms: int,
) -> dict[str, object]:
    if belief is None or belief.observed_at_ns is None:
        return {'available': False, 'reason': 'no device state observed'}
    age_ms = max(now_ns - belief.observed_at_ns, 0) // 1_000_000
    return {
        'available': age_ms <= device_state_ttl_ms,
        'device_id': belief.device_id,
        'mode': belief.mode_name,
        'fault_code': belief.fault_code,
        'last_command_id': belief.last_command_id,
        'age_ms': age_ms,
        'stale': age_ms > device_state_ttl_ms,
    }


def build_replan_request(
    instruction: str,
    *,
    failure: str,
    previous_result: Mapping[str, object] | None = None,
    device_state: Mapping[str, object] | None = None,
) -> str:
    """Prompt for a bounded re-plan, carrying the failure and observed state."""
    lines = [
        'Original instruction:',
        instruction.strip(),
        '',
        'The previous attempt did not complete. Re-plan the original instruction.',
        f'Failure: {failure.strip() or "unspecified"}',
    ]
    if previous_result:
        lines.append(
            'Previous result: '
            f'outcome={previous_result.get("outcome", "unknown")} '
            f'error_code={previous_result.get("error_code", "unknown")} '
            f'message={previous_result.get("message", "")}'
        )
    if device_state is not None:
        if device_state.get('available'):
            lines.append(
                'Device state: '
                f'mode={device_state.get("mode", "unknown")} '
                f'fault_code={device_state.get("fault_code", "unknown")} '
                f'age_ms={device_state.get("age_ms", "unknown")} '
                f'stale={device_state.get("stale", "unknown")}'
            )
        else:
            lines.append('Device state: unavailable (no fresh observation)')
    lines.append(
        'Do not repeat a step that already failed with the same arguments unless the '
        'information above justifies it. Respond with the same JSON schema.'
    )
    text = '\n'.join(lines)
    if len(text) > MAX_PROMPT_CHARS:
        text = text[: MAX_PROMPT_CHARS - 3] + '...'
    return text


def replan_request_json(value: Mapping[str, object]) -> str:
    """Stable one-line rendering for logs and tests."""
    return json.dumps(dict(value), sort_keys=True, separators=(',', ':'))


__all__ = [
    'DEVICE_MODE_BUSY',
    'DEVICE_MODE_FAULT',
    'DEVICE_MODE_NORMAL',
    'DEVICE_MODE_STOPPED',
    'DeviceBelief',
    'PlanValidationError',
    'PlanValidator',
    'ValidatedPlan',
    'belief_report',
    'build_replan_request',
    'dry_run_report',
    'replan_request_json',
]
