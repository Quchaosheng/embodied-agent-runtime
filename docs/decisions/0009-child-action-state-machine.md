# ADR 0009: One bounded child-Action state machine, with the transition table written down

- **Issue:** #128 (relates to #93, #96, #97)
- **Status:** **Partially implemented.** The gateway's outer request state is now
  an enum with a declared transition table (`fdb578d`, closes #97). The shared
  child-Action state machine (`ChildGoal`, `Boundaries`, `AWAITING_LATE`,
  `pump_until`) has **not** been extracted; each component still owns its own
  wait loop and booleans.
- **Recorded:** 2026-12-27 against `main` `c392ef0`
- **Related:** ADR-0003 (vocabulary), ADR-0004 (clock seam), ADR-0010 (stage log)

## What landed (`fdb578d`, 2026-11-13)

`runtime_gateway/include/runtime_gateway/request_state.hpp`:

- `RequestState` is a closed enum: `kSubmitting`, `kRunning`, `kCanceling`, plus
  nine terminal states (`kCompleted`, `kCanceled`, `kSafeStop`, `kDeviceFault`,
  `kRejected`, `kTimedOut`, `kCancelFailed`, `kUncertain`, `kAborted`).
- `to_string` / `parse_state` round-trip every declared state; unknown strings are
  rejected instead of becoming a new state.
- `is_terminal` declares the closed terminal set (previously three literals
  missed `TIMED_OUT`, `CANCEL_FAILED`, `UNCERTAIN`).
- `is_legal_transition` declares `SUBMITTING → RUNNING → CANCELING → …`; terminal
  states are final and self-transitions are refused.
- `outcome_for` ties each terminal state to its outcome, so a caller cannot
  settle `COMPLETED` with a `CANCELED` outcome.
- `RequestRegistry::update_terminal` was split into `transition(...)` and
  `settle(...)`; a second terminal move is refused rather than overwriting the
  first; all ten call sites in `gateway_service.cpp` were migrated.

Tests: `runtime_gateway/test/test_request_state.cpp` (4 cases) enumerates all
12×12 pairs and asserts only the declared transitions are legal, nothing leaves a
terminal state, no state self-transitions, string round-trips reject typos, and
the registry refuses illegal moves/second terminal writes.

This is the same *kind* of change #128 asks for, but at the gateway request level,
not the child-Action protocol level.

## What #128 proposed and what is missing

The RFC defines seven child-Action states for the four hand-rolled call sites
(executor, orchestrator, two adapters):

```
IDLE -> AWAITING_ACCEPT -> ACCEPTED -> SETTLED(cause)
                        -> AWAITING_LATE -> CANCELING -> SETTLED
```

and three decisions:

1. **Timeouts as inputs**: a `Boundaries { accept_window, late_grace,
   cancel_confirm, drain_bound }` with `validate()` invariants.
2. **Injected clock** (ADR-0004): every transition driven by
   `clock->steady_now()` / `wait_until()`.
3. **Exactly one cancel / Settled is terminal**, enforced by the machine and
   checked by random-interleaving tests over the transition table.

None of these exists as a shared component. On `main`:

- `task_executor_node.cpp` still owns `ChildExecutionState` flags
  (`goal_response_received`, `cancel_requested`, `cancel_dispatched`), a local
  `kLateGoalResponseGrace = 2000 ms` (line 280), and a late-response wait using
  `steady_clock::now()` (lines 570-604, 650-704). "Late" is a branch with a
  boolean, not a state.
- `task_orchestrator_node.cpp` has its own cancel-accepted flag, cancellation
  wait loops and `SteadyTime` deadline arithmetic (~lines 279-312, 519-547,
  628-678, 828).
- `ai_model_adapter_node.py` has `_awaiting_acceptance`,
  `_late_acceptance_handled`, `_cancel_on_late_acceptance` and its own grace
  period; `ai_task_adapter_node.cpp` has its own goal callbacks.
- There is no `ChildGoal`, `Boundaries`, `pump_until`, `test/legal_transitions.json`
  or shared C++/Python test vectors.
- `AWAITING_LATE` is not a state anywhere; #96's unconfirmed outcome is represented
  per call site (e.g. executor `SAFE_STOP` + `kExecutorCancelUnconfirmed`), not by
  a shared machine.

## Why this was not extracted in this batch

Extracting a shared state machine is a refactor of four components' cancellation
paths — exactly the concurrency-sensitive code the project has spent many
commits hardening. Doing it without the clock seam (#123) would still leave tests
wall-clock dependent, and the RFC's own migration order starts with the machine
plus `ManualClock`. That is a multi-week refactor with an architecture decision
(accept the seven-state machine and its API) that is not recorded.

## Decision needed

1. Accept the RFC's machine, or keep per-component logic? The gateway table showed
   the benefit for request state; the remaining risk is concentrated in the child
   Action paths.
2. If accepted, decide the API (`ChildGoal` owner, `GoalSender` abstraction,
   `Result` carrying outcome/reason/origin — which depends on ADR-0003), and
   whether Python adapters port the same table or stay independent.
3. Ordering: does the clock seam (#123) land first, as the RFC assumes?
4. How should `AWAITING_LATE` interact with the protocol's session/late-acceptance
   behaviour (ADR-0002)? #128 §5 notes this dependency.

Until then, the gateway state table is the only declared transition table in the
tree; the rest of #128 stays open.
