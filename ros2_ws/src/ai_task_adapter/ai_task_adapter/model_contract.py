"""Strict, provider-neutral contract for model-generated workflow choices."""

from __future__ import annotations

from dataclasses import dataclass
import json
import math
from typing import Iterable
from urllib.error import HTTPError, URLError
from urllib.parse import urlparse
from urllib.request import build_opener, HTTPRedirectHandler, Request

OUTCOME_PLAN = 'plan'
OUTCOME_REFUSE = 'refuse'
OUTCOME_CLARIFICATION = 'needs_clarification'

MAX_REASON_CHARS = 512
MAX_QUESTION_CHARS = 512
MAX_OPTION_CHARS = 200
MIN_CLARIFICATION_OPTIONS = 2
MAX_CLARIFICATION_OPTIONS = 8

PLAN_FIELDS = frozenset({'workflow_id', 'target_id', 'duration_ms'})
TAGGED_PLAN_FIELDS = frozenset({'outcome', *PLAN_FIELDS})
SEQUENCE_PLAN_FIELDS = frozenset({'outcome', 'steps'})
REFUSE_FIELDS = frozenset({'outcome', 'reason'})
CLARIFICATION_FIELDS = frozenset({'outcome', 'question', 'options'})


class ModelPlanError(ValueError):
    """Raised when an untrusted model response does not satisfy the contract."""


class ModelTransportError(RuntimeError):
    """Raised when the model endpoint cannot provide a bounded response."""


@dataclass(frozen=True)
class ModelWorkflowPlan:
    workflow_id: str
    target_id: str
    duration_ms: int


@dataclass(frozen=True)
class ModelOutcome:
    """
    One first-class answer from the model: a plan, a refusal, or a question.

    ``steps`` holds one or more bounded workflow steps; a single-step plan is
    simply a one-element sequence.
    """

    kind: str
    steps: tuple[ModelWorkflowPlan, ...] = ()
    reason: str = ''
    question: str = ''
    options: tuple[str, ...] = ()

    @property
    def is_plan(self) -> bool:
        return self.kind == OUTCOME_PLAN

    @property
    def plan(self) -> ModelWorkflowPlan | None:
        """Return the single step, or ``None`` when this is not a one-step plan."""
        if self.kind == OUTCOME_PLAN and len(self.steps) == 1:
            return self.steps[0]
        return None


def _step_schema(workflows: list[str], targets: list[str], max_duration_ms: int) -> dict:
    return {
        'type': 'object',
        'additionalProperties': False,
        'required': ['workflow_id', 'target_id', 'duration_ms'],
        'properties': {
            'workflow_id': {'type': 'string', 'enum': workflows},
            'target_id': {'type': 'string', 'enum': targets},
            'duration_ms': {
                'type': 'integer',
                'minimum': 1,
                'maximum': max_duration_ms,
            },
        },
    }


def build_response_schema(
    workflows: Iterable[str],
    targets: Iterable[str],
    max_duration_ms: int,
    max_steps: int = 1,
) -> dict[str, object]:
    """
    Return the JSON schema offered to the model, generated from the allowlists.

    The manifest supplies the workflow ids, target ids, duration bound and step
    bound, so the schema the model is asked to follow and the validator that
    checks its answer cannot disagree about what is allowed.
    """
    workflow_list = list(workflows)
    target_list = list(targets)
    if not workflow_list or not target_list:
        raise ModelPlanError('workflow and target allowlists must not be empty')
    if (
        isinstance(max_duration_ms, bool)
        or not isinstance(max_duration_ms, int)
        or max_duration_ms <= 0
    ):
        raise ModelPlanError('max_duration_ms must be a positive integer')
    if isinstance(max_steps, bool) or not isinstance(max_steps, int) or max_steps <= 0:
        raise ModelPlanError('max_steps must be a positive integer')
    step = _step_schema(workflow_list, target_list, max_duration_ms)
    return {
        'oneOf': [
            {
                'type': 'object',
                'additionalProperties': False,
                'required': ['outcome', 'workflow_id', 'target_id', 'duration_ms'],
                'properties': {
                    'outcome': {'const': OUTCOME_PLAN},
                    **step['properties'],
                },
            },
            {
                'type': 'object',
                'additionalProperties': False,
                'required': ['outcome', 'steps'],
                'properties': {
                    'outcome': {'const': OUTCOME_PLAN},
                    'steps': {
                        'type': 'array',
                        'minItems': 1,
                        'maxItems': max_steps,
                        'items': step,
                    },
                },
            },
            {
                'type': 'object',
                'additionalProperties': False,
                'required': ['outcome', 'reason'],
                'properties': {
                    'outcome': {'const': OUTCOME_REFUSE},
                    'reason': {
                        'type': 'string',
                        'minLength': 1,
                        'maxLength': MAX_REASON_CHARS,
                    },
                },
            },
            {
                'type': 'object',
                'additionalProperties': False,
                'required': ['outcome', 'question', 'options'],
                'properties': {
                    'outcome': {'const': OUTCOME_CLARIFICATION},
                    'question': {
                        'type': 'string',
                        'minLength': 1,
                        'maxLength': MAX_QUESTION_CHARS,
                    },
                    'options': {
                        'type': 'array',
                        'minItems': MIN_CLARIFICATION_OPTIONS,
                        'maxItems': MAX_CLARIFICATION_OPTIONS,
                        'uniqueItems': True,
                        'items': {
                            'type': 'string',
                            'minLength': 1,
                            'maxLength': MAX_OPTION_CHARS,
                        },
                    },
                },
            },
        ]
    }


def build_messages(
    request: str,
    workflows: Iterable[str],
    targets: Iterable[str],
    max_duration_ms: int,
    max_steps: int = 1,
) -> list[dict[str, str]]:
    workflow_list = list(workflows)
    target_list = list(targets)
    schema = build_response_schema(workflow_list, target_list, max_duration_ms, max_steps)
    system = (
        'You translate an untrusted user request into one bounded outcome. '
        'Return JSON only, matching exactly one branch of this JSON schema: '
        f'{json.dumps(schema, separators=(",", ":"))}. '
        f'workflow_id must be one of {workflow_list}. target_id must be one of {target_list}. '
        f'duration_ms must be an integer from 1 through {max_duration_ms}. '
        f'A plan has at most {max_steps} step(s). '
        'Use the plan branch only when the request names allowlisted workflows and '
        'targets unambiguously. Use the refuse branch with a short reason '
        'when the request asks for something outside the allowlist or cannot be done '
        'safely. Use the needs_clarification branch with one question and 2 to 8 concrete '
        'options when the instruction is ambiguous. '
        'Do not include CAN identifiers, device commands, tool calls, explanations, markdown, '
        'or extra fields.'
    )
    return [
        {'role': 'system', 'content': system},
        {'role': 'user', 'content': request},
    ]


def _bounded_text(value: object, what: str, limit: int) -> str:
    if not isinstance(value, str):
        raise ModelPlanError(f'{what} must be a string')
    text = value.strip()
    if not text:
        raise ModelPlanError(f'{what} must not be empty')
    if len(text) > limit:
        raise ModelPlanError(f'{what} exceeds {limit} characters')
    return text


def _parse_plan_fields(
    payload: dict[str, object],
    workflow_set: set[str],
    target_set: set[str],
    max_duration_ms: int,
) -> ModelWorkflowPlan:
    workflow_id = payload['workflow_id']
    target_id = payload['target_id']
    duration_ms = payload['duration_ms']
    if not isinstance(workflow_id, str) or workflow_id not in workflow_set:
        raise ModelPlanError('workflow_id is not allowlisted')
    if not isinstance(target_id, str) or target_id not in target_set:
        raise ModelPlanError('target_id is not allowlisted')
    if isinstance(duration_ms, bool) or not isinstance(duration_ms, int):
        raise ModelPlanError('duration_ms must be an integer')
    if duration_ms <= 0 or duration_ms > max_duration_ms:
        raise ModelPlanError('duration_ms is outside the configured limit')
    return ModelWorkflowPlan(workflow_id, target_id, duration_ms)


def parse_model_plan(
    content: str,
    workflows: Iterable[str],
    targets: Iterable[str],
    max_duration_ms: int,
) -> ModelWorkflowPlan:
    """Parse the legacy exact-fields plan shape used by recordings and callers."""
    workflow_set = set(workflows)
    target_set = set(targets)
    if not workflow_set or not target_set:
        raise ModelPlanError('workflow and target allowlists must not be empty')
    try:
        payload = json.loads(content)
    except json.JSONDecodeError as error:
        raise ModelPlanError('model response is not JSON') from error
    if not isinstance(payload, dict) or set(payload) != PLAN_FIELDS:
        raise ModelPlanError(
            'model response must contain exactly workflow_id, target_id, duration_ms')
    return _parse_plan_fields(payload, workflow_set, target_set, max_duration_ms)


def _parse_steps(
    payload: object,
    workflow_set: set[str],
    target_set: set[str],
    max_duration_ms: int,
) -> tuple[ModelWorkflowPlan, ...]:
    if not isinstance(payload, list) or not payload:
        raise ModelPlanError('steps must be a non-empty list of plan objects')
    steps = []
    for index, raw_step in enumerate(payload):
        if not isinstance(raw_step, dict) or set(raw_step) != PLAN_FIELDS:
            raise ModelPlanError(
                f'step {index} must contain exactly workflow_id, target_id, duration_ms')
        steps.append(_parse_plan_fields(raw_step, workflow_set, target_set, max_duration_ms))
    return tuple(steps)


def parse_model_response(
    content: str,
    workflows: Iterable[str],
    targets: Iterable[str],
    max_duration_ms: int,
) -> ModelOutcome:
    """
    Parse all three structured outcomes and report malformed answers as errors.

    A bare ``{workflow_id, target_id, duration_ms}`` object is still accepted as a
    one-step plan so previously recorded model outputs replay unchanged. New
    responses carry an explicit ``outcome`` discriminator; a plan may be a single
    flat step or a bounded ``steps`` sequence.
    """
    workflow_set = set(workflows)
    target_set = set(targets)
    if not workflow_set or not target_set:
        raise ModelPlanError('workflow and target allowlists must not be empty')
    try:
        payload = json.loads(content)
    except json.JSONDecodeError as error:
        raise ModelPlanError('model response is not JSON') from error
    if not isinstance(payload, dict):
        raise ModelPlanError('model response must be a JSON object')
    if 'outcome' not in payload:
        if set(payload) != PLAN_FIELDS:
            raise ModelPlanError(
                'model response must contain exactly workflow_id, target_id, duration_ms')
        return ModelOutcome(
            kind=OUTCOME_PLAN,
            steps=(_parse_plan_fields(payload, workflow_set, target_set, max_duration_ms),),
        )

    outcome = payload['outcome']
    if outcome == OUTCOME_PLAN:
        if set(payload) == TAGGED_PLAN_FIELDS:
            return ModelOutcome(
                kind=OUTCOME_PLAN,
                steps=(_parse_plan_fields(payload, workflow_set, target_set, max_duration_ms),),
            )
        if set(payload) == SEQUENCE_PLAN_FIELDS:
            return ModelOutcome(
                kind=OUTCOME_PLAN,
                steps=_parse_steps(
                    payload['steps'], workflow_set, target_set, max_duration_ms),
            )
        raise ModelPlanError(
            'plan response must contain exactly outcome, workflow_id, target_id, '
            'duration_ms or outcome and steps')
    if outcome == OUTCOME_REFUSE:
        if set(payload) != REFUSE_FIELDS:
            raise ModelPlanError('refuse response must contain exactly outcome and reason')
        return ModelOutcome(
            kind=OUTCOME_REFUSE,
            reason=_bounded_text(payload['reason'], 'reason', MAX_REASON_CHARS),
        )
    if outcome == OUTCOME_CLARIFICATION:
        if set(payload) != CLARIFICATION_FIELDS:
            raise ModelPlanError(
                'needs_clarification response must contain exactly outcome, question, options')
        question = _bounded_text(payload['question'], 'question', MAX_QUESTION_CHARS)
        raw_options = payload['options']
        if not isinstance(raw_options, list):
            raise ModelPlanError('options must be a list of strings')
        if not MIN_CLARIFICATION_OPTIONS <= len(raw_options) <= MAX_CLARIFICATION_OPTIONS:
            raise ModelPlanError(
                f'options must contain {MIN_CLARIFICATION_OPTIONS} through '
                f'{MAX_CLARIFICATION_OPTIONS} entries')
        options = tuple(
            _bounded_text(option, 'option', MAX_OPTION_CHARS) for option in raw_options)
        if len(set(options)) != len(options):
            raise ModelPlanError('options must be unique')
        return ModelOutcome(
            kind=OUTCOME_CLARIFICATION,
            question=question,
            options=options,
        )
    raise ModelPlanError('outcome must be plan, refuse, or needs_clarification')


class _RejectRedirects(HTTPRedirectHandler):

    def redirect_request(self, request, file_pointer, code, message, headers, new_url):
        return None


def request_chat_completion(
    endpoint: str,
    model_name: str,
    api_key: str,
    request: str,
    workflows: Iterable[str],
    targets: Iterable[str],
    max_duration_ms: int,
    timeout_sec: float,
    api_style: str = 'chat_completions',
    max_steps: int = 1,
) -> str:
    parsed_endpoint = urlparse(endpoint)
    if parsed_endpoint.scheme not in {'http', 'https'} or not parsed_endpoint.netloc:
        raise ModelTransportError('model_endpoint must be an HTTP or HTTPS URL')
    if parsed_endpoint.username or parsed_endpoint.password:
        raise ModelTransportError('model_endpoint must not contain credentials')
    if api_key and parsed_endpoint.scheme != 'https':
        raise ModelTransportError('API keys require an HTTPS model_endpoint')
    if not request or len(request) > 4096:
        raise ModelTransportError('request must contain between 1 and 4096 characters')
    if not math.isfinite(timeout_sec) or timeout_sec <= 0:
        raise ModelTransportError('timeout_sec must be a positive finite value')
    if api_style not in {'chat_completions', 'responses'}:
        raise ModelTransportError('api_style must be chat_completions or responses')

    headers = {
        'Accept': 'application/json',
        'Content-Type': 'application/json',
        'User-Agent': 'Embodied-Agent-Runtime/1.0',
    }
    if api_key:
        headers['Authorization'] = f'Bearer {api_key}'
    messages = build_messages(request, workflows, targets, max_duration_ms, max_steps)
    schema = build_response_schema(workflows, targets, max_duration_ms, max_steps)
    if api_style == 'responses':
        payload = {
            'model': model_name,
            'instructions': messages[0]['content'],
            'input': messages[1]['content'],
            'max_output_tokens': 256,
            'text': {
                'format': {
                    'type': 'json_schema',
                    'name': 'workflow_outcome',
                    'strict': True,
                    'schema': schema,
                },
            },
        }
    else:
        payload = {
            'model': model_name,
            'max_tokens': 256,
            'temperature': 0,
            'response_format': {
                'type': 'json_schema',
                'json_schema': {
                    'name': 'workflow_outcome',
                    'strict': True,
                    'schema': schema,
                },
            },
            'messages': messages,
        }
    http_request = Request(
        endpoint,
        data=json.dumps(payload).encode('utf-8'),
        headers=headers,
        method='POST',
    )
    try:
        with build_opener(_RejectRedirects()).open(http_request, timeout=timeout_sec) as response:
            response_body = response.read(1_048_577)
    except HTTPError as error:
        raise ModelTransportError(f'model endpoint returned HTTP {error.code}') from error
    except URLError as error:
        raise ModelTransportError('model endpoint is unreachable') from error
    except TimeoutError as error:
        raise ModelTransportError('model endpoint timed out') from error
    if len(response_body) > 1_048_576:
        raise ModelTransportError('model response exceeds one MiB')

    try:
        body = json.loads(response_body.decode('utf-8'))
        if api_style == 'responses':
            content = _responses_content(body)
        else:
            content = body['choices'][0]['message']['content']
    except (UnicodeDecodeError, json.JSONDecodeError, KeyError, IndexError, TypeError) as error:
        raise ModelTransportError('model endpoint returned an invalid response') from error
    if not isinstance(content, str):
        raise ModelTransportError('model response content is not text')
    return content


def _responses_content(body: object) -> str:
    if not isinstance(body, dict):
        raise TypeError
    output_text = body.get('output_text')
    if isinstance(output_text, str) and output_text:
        return output_text
    output = body.get('output')
    if not isinstance(output, list):
        raise KeyError
    parts = []
    for item in output:
        if not isinstance(item, dict) or item.get('type') != 'message':
            continue
        content = item.get('content')
        if not isinstance(content, list):
            continue
        for part in content:
            if (
                isinstance(part, dict) and
                part.get('type') in {'output_text', 'text'} and
                isinstance(part.get('text'), str)
            ):
                parts.append(part['text'])
    if not parts:
        raise KeyError
    return ''.join(parts)
