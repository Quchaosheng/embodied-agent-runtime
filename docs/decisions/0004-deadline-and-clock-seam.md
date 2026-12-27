# ADR 0004: A deadline that is an instant, and a clock you can replace

- **Issue:** #123
- **Status:** **Open — not implemented.** Neither part (absolute `expires_at`,
  injectable `Clock`) exists on `main`.
- **Recorded:** 2026-12-27 against `main` `c392ef0`
- **Related:** #82 (closed by PR #134), ADR-0009 (state machine), ADR-0012 (admission)

## What exists instead

Deadlines are still relative durations converted locally at every layer against
`std::chrono::steady_clock::now()`:

- gRPC `SubmitWorkflowRequest.timeout_ms` → `ExecuteWorkflow` goal
  `allowed_duration` (`gateway_service.cpp:514-515`); the gateway waits a fixed
  500 ms for the goal response (`gateway_service.cpp:643-663`) and turns a slow
  accept into `DEADLINE_EXCEEDED` / an unconfirmed cancel.
- `task_orchestrator_node.cpp:206-217` turns the remaining duration into the
  child goal's `allowed_duration`; its own deadline is a `SteadyTime`.
- `task_executor_node.cpp:280` defines `kLateGoalResponseGrace = 2000 ms`; the
  late-acceptance branch waits on `steady_clock::now() + max(grace, cancel_timeout)`
  (`task_executor_node.cpp:662-667`).
- Python adapters use `time.monotonic_ns()` and recompute expiry; the model
  adapter checks a "model plan expired" condition against its own monotonic
  clock (`ai_model_adapter_node.py`).

A search of `ros2_ws/src` finds:

- no `expires_at`, `deadline_unix_ns` or `budget_ms` field anywhere;
- no `runtime_clock` package and no `Clock`/`ManualClock` type;
- 77 direct `steady_clock::now()` call sites in C++ (the RFC counted 24 at the
  time it was written; later work added more).

## What was fixed without this RFC

Two defects the RFC cites were addressed locally:

- **#82 late acceptance** — the executor has an explicit late-response grace
  and cancels a goal accepted after the parent's deadline; the gateway cancels a
  late handle after the 500 ms response timeout; the AI adapter cancels a goal
  accepted after its response timeout (`e5a4d59`, PR #134). These are per-call-site
  logic branches, not a shared instant.
- **Timing tests** — event-driven waits replaced some fixed polling sleeps
  (`014`), and the safety suites survived load tests (`c063d06`, `ed11a0a`). But
  there is still no deterministic clock seam; tests still use real sleeps and
  generous margins.

## What the RFC would require

1. **One absolute instant** carried end to end: `deadline_unix_ns` on the gRPC
   request, `expires_at` on ROS goals, each layer budgeting against
   `expires_at − now`, already-expired goals refused at acceptance, and a typed
   refusal distinguishable from a run that timed out.
2. **A clock seam**: a `runtime_clock` package with `Clock`, `SystemClock`,
   `ManualClock`, injected via node options; waits become
   `clock_->wait_until(deadline)`; `rclcpp::sleep_for` banned from node code.
3. Migration order from the RFC: clock seam + executor first, then `expires_at`
   end to end, then orchestrator and bridge, then remove duration-only paths.

None of these steps has started.

## Why this was not done in this batch

This is not a small patch:

- `expires_at` changes `robot_task_interfaces` Actions and
  `robot_gateway/proto/robot_runtime.proto` — interface contracts consumed by
  every adapter and by external clients.
- The clock seam touches all three C++ nodes, the bridge poll path, Python
  adapters, and their timing-sensitive tests; the RFC itself budgets multiple
  phases for it.
- Clock-domain semantics (realtime vs monotonic across hosts; clock jumps) is a
  product/architecture decision, not an implementation detail.

Writing a dangling `runtime_clock` package with no callers would be scaffolding,
not completion, so this record deliberately does not add one.

## Decision needed

1. Accept or defer the absolute-deadline contract. If accepted, define clock
   domain: is `expires_at` CLOCK_REALTIME and converted once to monotonic at the
   entry point? What happens on a wall-clock step on the robot?
2. Decide whether `budget_ms` (diagnostics only, never branched on) is worth
   carrying in the proto.
3. Decide whether to introduce `runtime_clock` as a public dependency and inject
   `std::shared_ptr<Clock>` into node constructors/options.
4. If accepted, start with the RFC's step 1 (clock seam + executor) and keep
   `allowed_duration` populated for one release.

Until then, #123 stays open; the local late-acceptance branches remain the
honest state of the tree.
