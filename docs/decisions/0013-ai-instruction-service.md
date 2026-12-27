# ADR 0013: The AI layer as a resident service with a measured plan contract

- **Issue:** #132 (relates to #107, #108, #109, #110)
- **Status:** **Open — not implemented.** One-shot adapters, a strict JSON plan
  contract, mock/replay/fault backends and a local model admission/metrics layer
  exist. The resident instruction service, manifest-derived structured output,
  dry-run plan validator, bounded re-planning and gold eval set do **not**.
- **Recorded:** 2026-12-27 against `main` `c392ef0`
- **Related:** ADR-0008 (manifest/schema), ADR-0011 (skill model),
  ADR-0012 (source/risk)

## What exists today

**Shape of the adapters**

- `ai_model_adapter_node.py` is a **one-shot process**: `run()` accepts CLI
  parameters (`--request`, `--request-id`, `--task-id`, mode/timeouts/allowlists...),
  calls the model once, validates, dispatches one `ExecuteWorkflow` goal and
  exits with a code. `ai_task_adapter_node.cpp` (rule adapter) follows the same
  one-shot pattern. That is the opposite of #107's "resident instruction service
  instead of one process per request".
- If the response deadline passes before acceptance, the adapter cancels a goal
  accepted later (`e5a4d59`); it does not retry or re-plan.

**Contract (strict but hand-written)**

- `ai_task_adapter/model_contract.py`: `parse_model_plan` accepts exactly
  `{workflow_id, target_id, duration_ms}`, rejects extra fields, non-allowlisted
  values, booleans/unbounded durations, non-JSON; transport requires HTTP(S),
  rejects credentials in URL, redirects and oversized bodies, enforces HTTPS for
  API keys. This is parser **and** validator in one function, as #132 criticises.
- The prompt is hand-written from allowlists (`build_messages`), not generated
  from `capabilities.yaml`.
- There is no `refuse` or `clarify` branch: a model that cannot or should not act
  produces an `INVALID_PLAN`/rejection, not a successful "I cannot do that" or a
  constrained question.

**Runtime protections**

- `ModelAdmission` (`model_runtime.py`): duplicate, stale/future observation,
  inference deadline, output allowed, failure-storm gating; persisted failure
  window optional.
- `ModelRecorder`: records normalized accepted plan / rejection with reason code,
  backend, latency, replay flag; malformed recordings fail closed.
- `MockBackend`, `ReplayBackend`, `FaultInjectingBackend` give CI-testable model
  behavior without a real endpoint; the model adapter is default-disabled and
  uses local fake endpoints in tests.
- Tests: 26 Python tests passed locally (`test_model_contract`,
  `test_model_runtime`, `test_model_dispatch_budget`), covering contract
  rejection, replay/fault behavior, admission, metrics and late-acceptance
  dispatch budget.

## Missing against the RFC

| RFC #132 element | Today |
| --- | --- |
| Resident `SubmitInstruction(text, session_id, deadline)` service | no — one-shot processes |
| Separate `PlanGenerator` / `PlanValidator` / `ExecuteWorkflow` pipeline | parser+validator in `parse_model_plan`; dispatch in the same node |
| JSON schema generated from `capabilities.yaml`; refusal/clarify variants | no schema generation; no refuse/clarify |
| Typed refusal so the model can be re-asked | rejects with error codes/logs; no re-prompt |
| Validator: manifest allowlist, bounds, dry-run state model, risk policy | contract checks allowlists/bounds only; no state model, no risk, no source |
| Bounded re-planning (configured attempts, recorded rejections, no same-argument retry after fault) | no attempt loop at all |
| Bounded session context (last N plans/outcomes/state/refusal, 32-message window) | no session; each process has no history |
| Gold + injection eval set scored separately for usefulness and safe refusal | no gold set; 26 unit/dispatch tests are not an instruction→plan eval set |
| Session context excluding raw frames/CAN logs/transcripts | trivially true today (no session persisted), but also no bounded context |

## Why it is blocked

- **Depends on the capability surface**: schema generation needs ADR-0008's
  manifest as source; dry-run validation needs ADR-0011's skill/state model;
  risk-based refusal needs ADR-0012's source identity and Decision B.
- **Product decisions**: whether the AI layer is a long-running service with
  session state, what memory/context bound is acceptable on the robot, how many
  re-plan attempts, and whether to run a real model in CI/nightly.
- **External integration**: a real model endpoint is deliberately not wired into
  CI; the RFC wants a mock/replay harness in CI and a nightly real run whose
  score is posted as an artifact. That needs credentials/scheduling decisions.

## What can be done incrementally (not done here)

The RFC's own structure suggests this order once accepted: generate the schema
from the manifest; make validator return typed refusals; add refusal/clarify to
the contract; then the resident service and attempt loop; then the eval set. A
gold set can be started from existing replay recordings, but scoring thresholds
are a product decision.

## Decision needed

1. Accept the resident-service design or keep one-shot adapters (which keeps the
   security story simple: no long-lived context in an untrusted model loop).
2. Accept the refusal/clarify contract and the `oneOf` schema derived from the
   manifest; decide max re-plan attempts and what may be kept across instructions.
3. Decide the dry-run state model prerequisites (ADR-0011) and risk enforcement
   (ADR-0012).
4. Define the eval set ownership/thresholds and where nightly real-model results
   are stored (no raw frames/CAN logs in long-term storage per RFC §5).
