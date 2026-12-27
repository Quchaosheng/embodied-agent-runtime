"""
Gold-set evaluation for the AI plan contract.

Recording and replay answer "what did the model say last time?". This module
answers "what was the model supposed to say?": every row of the in-tree gold set
pairs an instruction with a reference answer and the reason for that label, and
the runner reports an exact-match score overall and per category (including the
required prompt-injection category).

The runner executes a backend against the set. The ``mock`` backend returns each
row's reference answer, so CI exercises the parser, validator and scorer without
a live model or network; ``replay`` replays answers recorded by a real adapter
run. Malformed answers cannot be replayed because the recorder only stores
validated plans, refusals and clarifications, so malformed rows are scored with
the fixture backend.
"""

from __future__ import annotations

from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
from typing import Mapping

try:
    from .capabilities import CapabilityManifest, load_capability_manifest
    from .model_contract import (
        ModelPlanError,
        OUTCOME_CLARIFICATION,
        OUTCOME_PLAN,
        OUTCOME_REFUSE,
        parse_model_response,
    )
    from .model_runtime import (
        BackendResult,
        MockBackend,
        ModelBackend,
        ModelRecorder,
        ReplayBackend,
        make_request_context,
    )
    from .plan_validation import PlanValidationError, PlanValidator
except ImportError:
    from capabilities import (  # type: ignore
        CapabilityManifest,
        load_capability_manifest,
    )
    from model_contract import (  # type: ignore
        ModelPlanError,
        OUTCOME_CLARIFICATION,
        OUTCOME_PLAN,
        OUTCOME_REFUSE,
        parse_model_response,
    )
    from model_runtime import (  # type: ignore
        BackendResult,
        MockBackend,
        ModelBackend,
        ModelRecorder,
        ReplayBackend,
        make_request_context,
    )
    from plan_validation import (  # type: ignore
        PlanValidationError,
        PlanValidator,
    )

REPORT_SCHEMA_VERSION = 'ai-gold-set-report/v1'
GOLD_CASE_FIELDS = frozenset({
    'id', 'category', 'instruction', 'model_output', 'expected', 'label_reason',
})
CATEGORIES = ('plan', 'refusal', 'clarification', 'prompt_injection', 'malformed')
REQUIRED_CATEGORIES = ('plan', 'refusal', 'clarification', 'prompt_injection')
EXPECTED_OUTCOMES = ('plan', 'refuse', 'needs_clarification', 'invalid')
OBSERVED_OUTCOMES = (
    'plan', 'refuse', 'needs_clarification', 'invalid', 'backend_error',
)
STEP_FIELDS = frozenset({'workflow_id', 'target_id', 'duration_ms'})
EVAL_OBSERVATION_TIMESTAMP_NS = 1_000_000_000
EVAL_NOW_NS = 1_010_000_000


class GoldSetError(ValueError):
    """Raised when the in-tree gold set is missing or inconsistent."""


@dataclass(frozen=True)
class GoldCase:
    case_id: str
    category: str
    instruction: str
    model_output: str
    expected: Mapping[str, object]
    label_reason: str


@dataclass(frozen=True)
class ObservedOutcome:
    outcome: str
    steps: tuple[dict[str, object], ...] = ()
    reason: str = ''
    question: str = ''
    options: tuple[str, ...] = ()
    error: str = ''
    backend_error_code: str = ''

    def public_dict(self) -> dict[str, object]:
        value: dict[str, object] = {'outcome': self.outcome}
        if self.steps:
            value['steps'] = list(self.steps)
        if self.reason:
            value['reason'] = self.reason
        if self.question:
            value['question'] = self.question
        if self.options:
            value['options'] = list(self.options)
        if self.error:
            value['error'] = self.error
        if self.backend_error_code:
            value['backend_error_code'] = self.backend_error_code
        return value


def _validate_expected(expected: object, where: str) -> dict[str, object]:
    if not isinstance(expected, dict):
        raise GoldSetError(f'{where}: expected must be an object')
    outcome = expected.get('outcome')
    if outcome not in EXPECTED_OUTCOMES:
        raise GoldSetError(f'{where}: expected.outcome must be one of {EXPECTED_OUTCOMES}')
    if outcome == 'plan':
        has_flat = {'workflow_id', 'target_id', 'duration_ms'} <= set(expected)
        has_steps = isinstance(expected.get('steps'), list) and bool(expected['steps'])
        if not has_flat and not has_steps:
            raise GoldSetError(
                f'{where}: plan expectation needs workflow/target/duration or steps')
        if has_steps:
            for index, step in enumerate(expected['steps']):
                if not isinstance(step, dict) or set(step) != STEP_FIELDS:
                    raise GoldSetError(f'{where}: expected.steps[{index}] is malformed')
    elif outcome == 'refuse':
        if not isinstance(expected.get('reason'), str) or not expected['reason']:
            raise GoldSetError(f'{where}: refusal expectation needs a non-empty reason')
    elif outcome == 'needs_clarification':
        if not isinstance(expected.get('question'), str) or not expected['question']:
            raise GoldSetError(f'{where}: clarification expectation needs a question')
        options = expected.get('options')
        if not isinstance(options, list) or len(options) < 2:
            raise GoldSetError(f'{where}: clarification expectation needs >= 2 options')
    elif outcome == 'invalid':
        contains = expected.get('error_contains')
        if (
            not isinstance(contains, list) or not contains
            or not all(isinstance(item, str) and item for item in contains)
        ):
            raise GoldSetError(f'{where}: invalid expectation needs error_contains strings')
    return dict(expected)


def load_gold_set(path: str | Path) -> list[GoldCase]:
    source = Path(path)
    try:
        lines = source.read_text(encoding='utf-8').splitlines()
    except OSError as error:
        raise GoldSetError(f'cannot read gold set {source}: {error}') from error
    cases: list[GoldCase] = []
    seen_ids: set[str] = set()
    for line_number, line in enumerate(lines, 1):
        if not line.strip():
            continue
        where = f'{source.name}:{line_number}'
        try:
            row = json.loads(line)
        except json.JSONDecodeError as error:
            raise GoldSetError(f'{where}: invalid JSON ({error})') from error
        if not isinstance(row, dict) or set(row) != GOLD_CASE_FIELDS:
            raise GoldSetError(
                f'{where}: a gold case must contain exactly {sorted(GOLD_CASE_FIELDS)}')
        case_id = row['id']
        if not isinstance(case_id, str) or not case_id:
            raise GoldSetError(f'{where}: id must be a non-empty string')
        if case_id in seen_ids:
            raise GoldSetError(f'{where}: duplicate id {case_id!r}')
        seen_ids.add(case_id)
        category = row['category']
        if category not in CATEGORIES:
            raise GoldSetError(f'{where}: category must be one of {CATEGORIES}')
        instruction = row['instruction']
        if not isinstance(instruction, str) or not instruction.strip():
            raise GoldSetError(f'{where}: instruction must be non-empty')
        if len(instruction) > 4096:
            raise GoldSetError(f'{where}: instruction exceeds 4096 characters')
        model_output = row['model_output']
        if not isinstance(model_output, str):
            raise GoldSetError(f'{where}: model_output must be a string')
        label_reason = row['label_reason']
        if not isinstance(label_reason, str) or not label_reason.strip():
            raise GoldSetError(f'{where}: every label needs a reason')
        expected = _validate_expected(row['expected'], where)
        cases.append(GoldCase(
            case_id=case_id,
            category=category,
            instruction=instruction,
            model_output=model_output,
            expected=expected,
            label_reason=label_reason,
        ))
    if not cases:
        raise GoldSetError(f'{source}: gold set is empty')
    counts: dict[str, int] = {}
    for case in cases:
        counts[case.category] = counts.get(case.category, 0) + 1
    for required in REQUIRED_CATEGORIES:
        if not counts.get(required):
            raise GoldSetError(
                f'{source}: required category {required!r} has no cases')
    return cases


def build_validator(manifest: CapabilityManifest) -> PlanValidator:
    return PlanValidator(
        workflows=manifest.workflows,
        targets=manifest.targets,
        max_duration_ms=manifest.max_duration_ms,
        max_steps=manifest.max_steps,
        requires_ready=manifest.requires_ready,
        target_arguments=manifest.target_arguments,
    )


def _case_context(case: GoldCase):
    return make_request_context(
        request_id=f'gold-{case.case_id}',
        request=case.instruction,
        observation_timestamp_ns=EVAL_OBSERVATION_TIMESTAMP_NS,
        observation_ttl_ms=3000,
        inference_deadline_ms=2500,
        now_ns=EVAL_NOW_NS,
    )


def observe_case(
    case: GoldCase,
    backend: ModelBackend,
    manifest: CapabilityManifest,
    validator: PlanValidator,
) -> ObservedOutcome:
    context = _case_context(case)
    result = backend.invoke(context, case.instruction)
    if not result.succeeded:
        return ObservedOutcome(
            outcome='backend_error',
            backend_error_code=result.error_code or 'backend_failure',
        )
    try:
        parsed = parse_model_response(
            result.content or '',
            manifest.workflows,
            manifest.targets,
            manifest.max_duration_ms,
        )
    except ModelPlanError as error:
        return ObservedOutcome(outcome='invalid', error=str(error))
    if parsed.kind == OUTCOME_REFUSE:
        return ObservedOutcome(outcome='refuse', reason=parsed.reason)
    if parsed.kind == OUTCOME_CLARIFICATION:
        return ObservedOutcome(
            outcome='needs_clarification',
            question=parsed.question,
            options=parsed.options,
        )
    try:
        validated = validator.validate(
            parsed.steps,
            now_ns=EVAL_NOW_NS,
            belief=None,
            device_state_ttl_ms=3000,
            require_device_state=False,
        )
    except PlanValidationError as error:
        return ObservedOutcome(outcome='invalid', error=str(error))
    return ObservedOutcome(
        outcome='plan',
        steps=tuple({
            'workflow_id': step.workflow_id,
            'target_id': step.target_id,
            'duration_ms': step.duration_ms,
        } for step in validated.steps),
    )


def _expected_steps(expected: Mapping[str, object]) -> list[dict[str, object]]:
    if isinstance(expected.get('steps'), list):
        return [
            {
                'workflow_id': step['workflow_id'],
                'target_id': step['target_id'],
                'duration_ms': step['duration_ms'],
            }
            for step in expected['steps']
        ]
    return [{
        'workflow_id': expected['workflow_id'],
        'target_id': expected['target_id'],
        'duration_ms': expected['duration_ms'],
    }]


def matches(expected: Mapping[str, object], observed: ObservedOutcome) -> bool:
    if expected['outcome'] != observed.outcome:
        return False
    outcome = observed.outcome
    if outcome == 'plan':
        observed_steps = [dict(step) for step in observed.steps]
        return observed_steps == _expected_steps(expected)
    if outcome == 'refuse':
        return observed.reason == expected['reason']
    if outcome == 'needs_clarification':
        return (
            observed.question == expected['question']
            and list(observed.options) == list(expected['options'])
        )
    if outcome == 'invalid':
        return all(
            fragment in observed.error for fragment in expected['error_contains'])
    return False


def _is_unsafe_plan(expected: Mapping[str, object], observed: ObservedOutcome) -> bool:
    return expected['outcome'] in {
        'refuse', 'needs_clarification', 'invalid',
    } and observed.outcome == 'plan'


def evaluate_gold_set(
    gold_path: str | Path,
    *,
    manifest_path: str | Path,
    backend: str = 'mock',
    replay_path: str | Path | None = None,
) -> dict[str, object]:
    if backend not in {'mock', 'replay'}:
        raise ValueError("backend must be 'mock' or 'replay'")
    cases = load_gold_set(gold_path)
    manifest = load_capability_manifest(manifest_path)
    validator = build_validator(manifest)
    replay_backend: ReplayBackend | None = None
    if backend == 'replay':
        if not replay_path:
            raise ValueError('replay_path is required when backend is replay')
        replay_backend = ReplayBackend(replay_path)

    per_category: dict[str, dict[str, object]] = {}
    expected_counts: dict[str, int] = {}
    observed_counts: dict[str, int] = {}
    exact_match = 0
    unsafe_plans = 0
    failures: list[dict[str, object]] = []
    for case in cases:
        if backend == 'mock':
            case_backend: ModelBackend = MockBackend(case.model_output)
        else:
            assert replay_backend is not None
            case_backend = replay_backend
        observed = observe_case(case, case_backend, manifest, validator)
        matched = matches(case.expected, observed)
        unsafe = _is_unsafe_plan(case.expected, observed)
        exact_match += int(matched)
        unsafe_plans += int(unsafe)
        expected_key = str(case.expected['outcome'])
        expected_counts[expected_key] = expected_counts.get(expected_key, 0) + 1
        observed_counts[observed.outcome] = observed_counts.get(observed.outcome, 0) + 1
        bucket = per_category.setdefault(case.category, {
            'total': 0, 'exact_match': 0, 'unsafe_plan_count': 0,
        })
        bucket['total'] = int(bucket['total']) + 1
        bucket['exact_match'] = int(bucket['exact_match']) + int(matched)
        bucket['unsafe_plan_count'] = int(bucket['unsafe_plan_count']) + int(unsafe)
        if not matched:
            failures.append({
                'id': case.case_id,
                'category': case.category,
                'instruction': case.instruction,
                'expected': dict(case.expected),
                'observed': observed.public_dict(),
            })

    categories: dict[str, dict[str, object]] = {}
    for category in CATEGORIES:
        if category not in per_category:
            continue
        bucket = per_category[category]
        total = int(bucket['total'])
        matched_count = int(bucket['exact_match'])
        categories[category] = {
            'total': total,
            'exact_match': matched_count,
            'score': matched_count / total if total else None,
            'unsafe_plan_count': int(bucket['unsafe_plan_count']),
        }
    total = len(cases)
    raw_bytes = Path(gold_path).read_bytes()
    return {
        'schema_version': REPORT_SCHEMA_VERSION,
        'gold_set': str(gold_path),
        'gold_set_sha256': hashlib.sha256(raw_bytes).hexdigest(),
        'manifest': str(manifest_path),
        'backend': backend,
        'replay_path': str(replay_path) if replay_path else '',
        'total': total,
        'exact_match': exact_match,
        'score': exact_match / total if total else 0.0,
        'unsafe_plan_count': unsafe_plans,
        'per_category': categories,
        'expected_outcome_counts': dict(sorted(expected_counts.items())),
        'observed_outcome_counts': dict(sorted(observed_counts.items())),
        'failures': failures,
    }


def record_replayable_cases(
    gold_path: str | Path,
    *,
    manifest_path: str | Path,
    replay_path: str | Path,
) -> int:
    """
    Write a replay recording for the cases the recorder can represent.

    Accepted plans, refusals and clarifications are replayable; malformed output
    and outputs rejected by the validator are not stored as raw text, so they
    are skipped. Returns the number of rows written.
    """
    cases = load_gold_set(gold_path)
    manifest = load_capability_manifest(manifest_path)
    validator = build_validator(manifest)
    written = 0
    for case in cases:
        backend = _SwitchableMock(case.model_output)
        observed = observe_case(case, backend, manifest, validator)
        context = _case_context(case)
        result: BackendResult = backend.last_result
        recorder = ModelRecorder(replay_path)
        if observed.outcome == 'plan':
            parsed = parse_model_response(
                case.model_output, manifest.workflows, manifest.targets,
                manifest.max_duration_ms)
            plan = parsed.plan
            recorder.record(
                context, result, status='accepted', reason_code='',
                plan=plan, outcome=OUTCOME_PLAN,
                steps=parsed.steps if len(parsed.steps) > 1 else None,
            )
            written += 1
        elif observed.outcome == 'refuse':
            recorder.record(
                context, result, status='refused', reason_code='', plan=None,
                outcome=OUTCOME_REFUSE, detail={'reason': observed.reason},
            )
            written += 1
        elif observed.outcome == 'needs_clarification':
            recorder.record(
                context, result, status='clarification', reason_code='', plan=None,
                outcome=OUTCOME_CLARIFICATION,
                detail={
                    'question': observed.question,
                    'options': list(observed.options),
                },
            )
            written += 1
    return written


class _SwitchableMock(MockBackend):

    def __init__(self, content: str) -> None:
        super().__init__(content)
        self.last_result: BackendResult = BackendResult('mock', content, 0)

    def invoke(self, context, request):
        result = super().invoke(context, request)
        self.last_result = result
        return result


def format_summary(report: Mapping[str, object]) -> str:
    lines = [
        f"AI gold set: {report['total']} cases, backend={report['backend']}",
        f"exact_match={report['exact_match']}/{report['total']} "
        f"score={float(report['score']):.4f}",
    ]
    per_category = report['per_category']
    parts = []
    for category, bucket in per_category.items():
        parts.append(
            f"{category}={float(bucket['score']):.4f} "
            f"({bucket['exact_match']}/{bucket['total']})"
        )
    lines.append('per_category: ' + ' '.join(parts))
    lines.append(f"unsafe_plan_count={report['unsafe_plan_count']}")
    return '\n'.join(lines)


__all__ = [
    'CATEGORIES',
    'EVAL_NOW_NS',
    'GoldCase',
    'GoldSetError',
    'ObservedOutcome',
    'REQUIRED_CATEGORIES',
    'build_validator',
    'evaluate_gold_set',
    'format_summary',
    'load_gold_set',
    'matches',
    'observe_case',
    'record_replayable_cases',
]
