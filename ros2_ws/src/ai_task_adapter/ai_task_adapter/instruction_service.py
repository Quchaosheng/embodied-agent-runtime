"""
Resident instruction handling: bounded sessions, model calls, validation, re-plan.

The one-shot ``ai_model_adapter_node.py`` starts with nothing and exits after one
dispatch. This module is the reusable engine behind the resident service:

* a session keeps a bounded number of completed turns, and each new instruction
  is handed to the model together with the most recent results;
* every model call, validation, dispatch result and failure carries the session
  id and a request id;
* the number of re-plans after a rejected plan or a failed dispatch is bounded
  and counted, and a plan that fails validation is never dispatched.

ROS wiring lives in ``scripts/ai_instruction_service_node.py``; keeping the
engine pure Python makes the session and re-plan behaviour testable without a
ROS graph.
"""

from __future__ import annotations

from collections import OrderedDict
from dataclasses import dataclass, field
import hashlib
import threading
import time
from typing import Callable, Mapping, Sequence
import uuid

try:
    from .exit_codes import (
        EXIT_CLARIFICATION,
        EXIT_FAILED,
        EXIT_OK,
        EXIT_REFUSED,
        EXIT_REJECTED,
    )
    from .model_contract import (
        ModelPlanError,
        ModelWorkflowPlan,
        OUTCOME_CLARIFICATION,
        OUTCOME_PLAN,
        OUTCOME_REFUSE,
        parse_model_response,
    )
    from .model_runtime import (
        BackendResult,
        ModelAdmission,
        ModelBackend,
        ModelRecorder,
        ModelRuntimeErrorCode,
        ModelRuntimeMetrics,
        make_request_context,
    )
    from .plan_validation import (
        DeviceBelief,
        PlanValidationError,
        PlanValidator,
        belief_report,
        build_replan_request,
        dry_run_report,
    )
except ImportError:
    from exit_codes import (  # type: ignore
        EXIT_CLARIFICATION,
        EXIT_FAILED,
        EXIT_OK,
        EXIT_REFUSED,
        EXIT_REJECTED,
    )
    from model_contract import (  # type: ignore
        ModelPlanError,
        ModelWorkflowPlan,
        OUTCOME_CLARIFICATION,
        OUTCOME_PLAN,
        OUTCOME_REFUSE,
        parse_model_response,
    )
    from model_runtime import (  # type: ignore
        BackendResult,
        ModelAdmission,
        ModelBackend,
        ModelRecorder,
        ModelRuntimeErrorCode,
        ModelRuntimeMetrics,
        make_request_context,
    )
    from plan_validation import (  # type: ignore
        DeviceBelief,
        PlanValidationError,
        PlanValidator,
        belief_report,
        build_replan_request,
        dry_run_report,
    )

MAX_INSTRUCTION_CHARS = 4096
MAX_SESSION_ID_CHARS = 128
MAX_PROMPT_CHARS = 4096


class InstructionInputError(ValueError):
    """Raised when the service is asked to do something it cannot attribute."""


@dataclass(frozen=True)
class SessionEntry:
    instruction: str
    outcome: str
    request_id: str
    recorded_at_ns: int


def summarize_plan(steps: Sequence[ModelWorkflowPlan]) -> str:
    return ', '.join(
        f'{step.workflow_id}->{step.target_id} ({step.duration_ms}ms)'
        for step in steps
    )


def build_session_prompt(
    instruction: str,
    entries: Sequence[SessionEntry],
    *,
    max_chars: int = MAX_PROMPT_CHARS,
) -> str:
    """
    Combine the new instruction with the bounded prior turns of a session.

    With no history the instruction is returned unchanged. When history exists,
    the oldest turns are dropped first if the prompt would exceed ``max_chars``;
    the current instruction is never truncated here (callers bound it to 4096
    characters before calling).
    """
    if not entries:
        return instruction

    def render(kept: Sequence[SessionEntry]) -> str:
        lines = ['Conversation so far in this session (oldest first):']
        for index, entry in enumerate(kept, 1):
            lines.append(f'{index}. user: {entry.instruction}')
            lines.append(f'   assistant result: {entry.outcome}')
        lines.append('')
        lines.append('Current instruction:')
        lines.append(instruction)
        return '\n'.join(lines)

    for start in range(len(entries)):
        prompt = render(entries[start:])
        if len(prompt) <= max_chars:
            return prompt
    return instruction


class SessionStore:
    """Bounded per-session turn history with an explicit reset."""

    def __init__(
        self,
        *,
        max_entries_per_session: int = 8,
        max_sessions: int = 32,
    ) -> None:
        if max_entries_per_session <= 0 or max_sessions <= 0:
            raise ValueError('session bounds must be positive')
        self._max_entries = int(max_entries_per_session)
        self._max_sessions = int(max_sessions)
        self._sessions: OrderedDict[str, list[SessionEntry]] = OrderedDict()

    def entries(self, session_id: str) -> tuple[SessionEntry, ...]:
        return tuple(self._sessions.get(session_id, ()))

    def prompt_for(self, session_id: str, instruction: str) -> str:
        self._touch(session_id)
        return build_session_prompt(instruction, self._sessions.get(session_id, ()))

    def record(self, session_id: str, entry: SessionEntry) -> None:
        self._touch(session_id)
        history = self._sessions.setdefault(session_id, [])
        history.append(entry)
        if len(history) > self._max_entries:
            del history[: len(history) - self._max_entries]

    def reset(self, session_id: str) -> bool:
        existed = session_id in self._sessions
        self._sessions.pop(session_id, None)
        return existed

    def session_ids(self) -> tuple[str, ...]:
        return tuple(self._sessions.keys())

    def _touch(self, session_id: str) -> None:
        if session_id in self._sessions:
            self._sessions.move_to_end(session_id)
            return
        while len(self._sessions) >= self._max_sessions:
            self._sessions.popitem(last=False)


@dataclass(frozen=True)
class ServiceSettings:
    workflows: tuple[str, ...]
    targets: tuple[str, ...]
    max_duration_ms: int
    max_plan_steps: int = 1
    output_version: str = 'workflow-plan/v1'
    observation_timestamp_ns: int = 0
    observation_ttl_ms: int = 3000
    inference_deadline_ms: int = 2500
    device_state_ttl_ms: int = 3000
    require_device_state: bool = True
    dry_run: bool = False
    max_replans: int = 1
    record_path: str = ''
    fault_mode: str = 'none'


@dataclass(frozen=True)
class DispatchOutcome:
    """What the Action layer reported for one dispatched plan."""

    exit_code: int
    completed: bool
    outcome: int = 0
    error_code: int = 0
    message: str = ''
    retryable: bool = True
    detail: Mapping[str, object] = field(default_factory=dict)


@dataclass(frozen=True)
class SubmitOutcome:
    accepted: bool
    request_id: str
    outcome: str
    exit_code: int
    message: str
    replans_used: int = 0


@dataclass(frozen=True)
class _AttemptResult:
    exit_code: int
    outcome: str
    message: str
    summary: str
    retry_prompt: str = ''


Transaction = Callable[[ModelWorkflowPlan, str, str], DispatchOutcome]


class InstructionService:
    """Run one instruction at a time through model, validator and dispatcher."""

    def __init__(
        self,
        *,
        settings: ServiceSettings,
        backend: ModelBackend,
        dispatcher: Transaction | None,
        validator: PlanValidator,
        admission: ModelAdmission,
        metrics: ModelRuntimeMetrics,
        device_state: Callable[[], DeviceBelief | None] | None = None,
        sessions: SessionStore | None = None,
        clock: Callable[[], int] = time.monotonic_ns,
    ) -> None:
        if settings.max_replans < 0:
            raise ValueError('max_replans must not be negative')
        if settings.max_plan_steps <= 0:
            raise ValueError('max_plan_steps must be positive')
        if not settings.workflows or not settings.targets:
            raise ValueError('workflow and target allowlists must not be empty')
        if not settings.dry_run and dispatcher is None:
            raise ValueError('a dispatcher is required unless dry_run is enabled')
        self._settings = settings
        self._backend = backend
        self._dispatcher = dispatcher
        self._validator = validator
        self._admission = admission
        self._metrics = metrics
        self._device_state = device_state or (lambda: None)
        self._sessions = sessions or SessionStore()
        self._clock = clock
        self._run_id = uuid.uuid4().hex[:8]
        self._sequence = 0
        self._lock = threading.Lock()

    @property
    def sessions(self) -> SessionStore:
        return self._sessions

    def reset_session(self, session_id: str) -> bool:
        with self._lock:
            return self._sessions.reset(session_id)

    def submit(self, text: str, session_id: str) -> SubmitOutcome:
        try:
            self._validate_input(text, session_id)
        except InstructionInputError as error:
            return SubmitOutcome(False, '', 'rejected', EXIT_REJECTED, str(error))
        with self._lock:
            prompt = self._sessions.prompt_for(session_id, text)
            self._sequence += 1
            base_request_id = f'{session_id}-{self._run_id}-{self._sequence:04d}'
            replans_used = 0
            attempt_prompt = prompt
            while True:
                attempt_request_id = base_request_id
                if replans_used:
                    attempt_request_id = f'{base_request_id}-replan-{replans_used}'
                attempt = self._attempt(
                    attempt_prompt, attempt_request_id, session_id, text, replans_used
                )
                if attempt.retry_prompt and replans_used < self._settings.max_replans:
                    replans_used += 1
                    self._metrics.note_replan()
                    attempt_prompt = attempt.retry_prompt
                    continue
                self._sessions.record(
                    session_id,
                    SessionEntry(
                        instruction=text,
                        outcome=attempt.summary,
                        request_id=base_request_id,
                        recorded_at_ns=self._clock(),
                    ),
                )
                return SubmitOutcome(
                    True,
                    base_request_id,
                    attempt.outcome,
                    attempt.exit_code,
                    attempt.message,
                    replans_used=replans_used,
                )

    @staticmethod
    def _validate_input(text: str, session_id: str) -> None:
        if not isinstance(text, str) or not text.strip():
            raise InstructionInputError('instruction text must not be empty')
        if len(text) > MAX_INSTRUCTION_CHARS:
            raise InstructionInputError(
                f'instruction text exceeds {MAX_INSTRUCTION_CHARS} characters')
        if not isinstance(session_id, str) or not session_id.strip():
            raise InstructionInputError('session_id must not be empty')
        if len(session_id) > MAX_SESSION_ID_CHARS:
            raise InstructionInputError(
                f'session_id exceeds {MAX_SESSION_ID_CHARS} characters')

    def _attempt(
        self,
        prompt: str,
        request_id: str,
        session_id: str,
        instruction: str,
        replan_attempt: int,
    ) -> _AttemptResult:
        settings = self._settings
        now_ns = self._clock()
        context = make_request_context(
            request_id=request_id,
            request=prompt,
            observation_timestamp_ns=settings.observation_timestamp_ns,
            observation_ttl_ms=settings.observation_ttl_ms,
            inference_deadline_ms=settings.inference_deadline_ms,
            output_version=settings.output_version,
            now_ns=now_ns,
            session_id=session_id,
        )
        self._metrics.begin_request()
        admission_error = self._admission.admit(context, now_ns)
        if admission_error:
            self._metrics.note_rejection(admission_error)
            return _AttemptResult(
                EXIT_REJECTED, 'rejected', admission_error,
                f'rejected: {admission_error}')
        started_ns = self._clock()
        result = self._backend.invoke(context, prompt)
        if not result.succeeded and result.latency_ns == 0:
            # Backends such as MockBackend return latency 0; check against the
            # clock only when the backend did not measure itself.
            result = BackendResult(
                result.backend,
                result.content,
                self._clock() - started_ns,
                result.error_code,
                result.replayed,
                result.provider_response_id,
            )
        self._metrics.note_backend(result)
        if not result.succeeded:
            reason_code = result.error_code or ModelRuntimeErrorCode.BACKEND_FAILURE
            if self._admission.note_backend_failure(self._clock()):
                reason_code = ModelRuntimeErrorCode.FALLBACK_STORM
            self._record(
                context, result, 'rejected', reason_code, None,
                outcome='invalid', detail={'reason': f'backend failure: {reason_code}'},
            )
            self._metrics.note_rejection(reason_code)
            return _AttemptResult(
                EXIT_REJECTED, 'rejected', reason_code,
                f'rejected: {reason_code}')
        output_error = self._admission.output_allowed(context, self._clock())
        if output_error:
            self._record(
                context, result, 'rejected', output_error, None,
                outcome='invalid', detail={'reason': output_error},
            )
            self._metrics.note_rejection(output_error)
            return _AttemptResult(
                EXIT_REJECTED, 'rejected', output_error,
                f'rejected: {output_error}')

        try:
            outcome = parse_model_response(
                result.content,
                settings.workflows,
                settings.targets,
                settings.max_duration_ms,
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
                context, invalid_result, 'rejected',
                ModelRuntimeErrorCode.INVALID_PLAN, None,
                outcome='invalid', detail={'reason': str(error)},
            )
            self._metrics.note_rejection(ModelRuntimeErrorCode.INVALID_PLAN)
            return _AttemptResult(
                EXIT_REJECTED, 'rejected', str(error), f'rejected: {error}')

        if outcome.kind == OUTCOME_REFUSE:
            self._record(
                context, result, 'refused', '', None,
                outcome=OUTCOME_REFUSE, detail={'reason': outcome.reason},
            )
            self._metrics.note_refusal(outcome.reason)
            return _AttemptResult(
                EXIT_REFUSED, 'refused', outcome.reason,
                f'refused: {outcome.reason}')
        if outcome.kind == OUTCOME_CLARIFICATION:
            detail = {'question': outcome.question, 'options': list(outcome.options)}
            self._record(
                context, result, 'clarification', '', None,
                outcome=OUTCOME_CLARIFICATION, detail=detail,
            )
            self._metrics.note_clarification()
            message = f'{outcome.question} options={list(outcome.options)}'
            return _AttemptResult(
                EXIT_CLARIFICATION, 'needs_clarification', message,
                f'asked for clarification: {message}')

        belief = self._device_state()
        try:
            validated = self._validator.validate(
                outcome.steps,
                now_ns=self._clock(),
                belief=belief,
                device_state_ttl_ms=settings.device_state_ttl_ms,
                require_device_state=settings.require_device_state,
            )
        except PlanValidationError as error:
            self._record_sequence(
                context, result, 'rejected', ModelRuntimeErrorCode.PLAN_REJECTED,
                None,
                outcome=OUTCOME_PLAN,
                detail={'reason': str(error), **error.public_dict()},
                steps=outcome.steps,
            )
            self._metrics.note_rejection(ModelRuntimeErrorCode.PLAN_REJECTED)
            return _AttemptResult(
                EXIT_REJECTED, 'rejected', str(error),
                f'rejected: {error}',
                retry_prompt=self._retry_prompt(
                    instruction, f'plan validation failed: {error}', belief, None,
                    replan_attempt))

        if settings.dry_run:
            report = dry_run_report(validated)
            self._record_sequence(
                context, result, 'accepted', '', outcome.plan,
                outcome=OUTCOME_PLAN, detail=report, steps=outcome.steps,
            )
            self._metrics.note_acceptance()
            summary = f'dry run validated plan: {summarize_plan(validated.steps)}'
            return _AttemptResult(
                EXIT_OK, 'dry_run', summary, summary)

        if len(outcome.steps) != 1:
            message = (
                'validated multi-step plan cannot be dispatched: ExecuteWorkflow '
                'accepts one workflow per goal (#103)'
            )
            self._record_sequence(
                context, result, 'rejected', ModelRuntimeErrorCode.PLAN_REJECTED,
                None,
                outcome=OUTCOME_PLAN, detail={'reason': message}, steps=outcome.steps,
            )
            self._metrics.note_rejection(ModelRuntimeErrorCode.PLAN_REJECTED)
            return _AttemptResult(
                EXIT_REJECTED, 'rejected', message, f'rejected: {message}')

        if context.expired(self._clock()):
            self._record(
                context, result, 'rejected', ModelRuntimeErrorCode.STALE_OUTPUT,
                outcome.plan, outcome=OUTCOME_PLAN,
                detail={'reason': 'plan expired before dispatch'},
            )
            self._metrics.note_rejection(ModelRuntimeErrorCode.STALE_OUTPUT)
            return _AttemptResult(
                EXIT_REJECTED, 'rejected', 'model_output_expired',
                'rejected: plan expired before dispatch')

        plan = outcome.plan
        self._record(
            context, result, 'accepted', '', plan,
            outcome=OUTCOME_PLAN,
            detail={'expected_transitions': list(validated.transitions)},
        )
        self._metrics.note_acceptance()
        try:
            dispatched = self._dispatcher(plan, request_id, request_id)
        except Exception as error:  # keep the resident node alive on a bug
            self._metrics.note_task(False)
            return _AttemptResult(
                EXIT_FAILED, 'failed', f'dispatch error: {error}',
                f'failed: dispatch error: {error}')
        previous_result = {
            'outcome': dispatched.outcome,
            'error_code': dispatched.error_code,
            'message': dispatched.message,
        }
        self._record(
            context, result, 'result', '', plan,
            outcome='completed' if dispatched.completed else 'failed',
            detail={'completed': dispatched.completed, **previous_result,
                    **dict(dispatched.detail)},
        )
        self._metrics.note_task(dispatched.completed)
        if dispatched.completed:
            summary = f'dispatched and completed: {summarize_plan([plan])}'
            return _AttemptResult(EXIT_OK, 'plan', summary, summary)
        message = (
            f'ExecuteWorkflow did not complete: outcome={dispatched.outcome} '
            f'error_code={dispatched.error_code} message={dispatched.message}'
        )
        retry_prompt = ''
        if dispatched.retryable:
            # Read the belief again: the device state topic may have reported
            # the fault while the action was running.
            retry_prompt = self._retry_prompt(
                instruction, message, self._device_state(), previous_result,
                replan_attempt)
        return _AttemptResult(
            dispatched.exit_code, 'failed', message,
            f'failed: {message}',
            retry_prompt=retry_prompt)

    def _retry_prompt(
        self,
        instruction: str,
        failure: str,
        belief: DeviceBelief | None,
        previous_result: Mapping[str, object] | None,
        replan_attempt: int,
    ) -> str:
        if replan_attempt >= self._settings.max_replans:
            return ''
        return build_replan_request(
            instruction,
            failure=failure,
            previous_result=previous_result,
            device_state=belief_report(
                belief,
                now_ns=self._clock(),
                device_state_ttl_ms=self._settings.device_state_ttl_ms,
            ),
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
        steps=(),
    ) -> None:
        if not self._settings.record_path:
            return
        step_list = list(steps)
        ModelRecorder(self._settings.record_path).record(
            context,
            result,
            status=status,
            reason_code=reason_code,
            plan=plan,
            outcome=outcome,
            detail=detail,
            steps=step_list if len(step_list) > 1 else None,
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
        self._record(
            context, result, status, reason_code, plan,
            outcome=outcome, detail=detail, steps=steps,
        )


def prompt_fingerprint(prompt: str) -> str:
    """Return the recording fingerprint for a prompt; useful in tests and clients."""
    return hashlib.sha256(prompt.encode('utf-8')).hexdigest()


__all__ = [
    'DispatchOutcome',
    'InstructionInputError',
    'InstructionService',
    'MAX_INSTRUCTION_CHARS',
    'MAX_SESSION_ID_CHARS',
    'ServiceSettings',
    'SessionEntry',
    'SessionStore',
    'SubmitOutcome',
    'build_session_prompt',
    'prompt_fingerprint',
    'summarize_plan',
]
