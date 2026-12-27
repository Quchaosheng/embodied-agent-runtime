# ADR 0011: A skill model small enough to survive the wire

- **Issue:** #130 (relates to #102, #103)
- **Status:** **Open — not implemented.** Only the capability manifest's closed
  argument sets and a `limits.max_steps` placeholder exist. There is no skill
  model, parameter envelope, state model/beliefs, risk levels, plan validator or
  `ExecutePlan`.
- **Recorded:** 2026-12-27 against `main` `c392ef0`
- **Related:** ADR-0002 (wire width), ADR-0008 (manifest), ADR-0013 (AI plan
  contract)

## What exists (precursor only)

`runtime_capabilities/include/runtime_capabilities/manifest.hpp` and
`config/capabilities.yaml` define:

- workflows → fixed steps (currently just `execute_task`; execution order is the
  fixed BehaviorTree.CPP XML, not the manifest);
- targets → int32 argument (`dock_a: 42`, `home: 0`);
- device commands → `opcode`, `name`, **closed** `arguments` list,
  `max_duration_ms`;
- limits → `max_duration_ms`, `max_steps: 1` ("ceiling on a future multi-step
  goal so the field exists before the feature does").

`task_executor` validates target and command against this manifest and supports
exactly one device command/opcode per executor. That gives the "target → integer"
narrowing and a closed allowlist, but none of the skill concepts from #130:

| #130 concept | Present? |
| --- | --- |
| `skills:` entries with opcode + parameters | no — `device_commands` has only a closed argument set |
| parameter kinds `enum`, `uint`, `int[min,max]` | no — only a list of allowed int32 values |
| preconditions (`device_idle`, `holding_object`, …) | no |
| state model / inferred beliefs with provenance/staleness | no |
| `timeout_ms`, `stop_latency_ms`, `risk` per skill | timeout only, as `max_duration_ms`; no stop latency; no risk |
| plan validation (manifest, bounds, dry-run simulation, confirmation) | no |
| multi-step `ExecutePlan` + `on_failure` policy | no — `max_steps: 1`, fixed trees |
| confirmation token for high-risk skills | no |
| source-dependent refusal for restricted skills | no (no source, ADR-0012) |

The RFC's own warning applies: the existing "target → integer" mapping is already
the boundary of what the wire and manifest express, and the RFC exists to keep it
from growing into a programming language.

## Why it is blocked

Accepting this model is a product/architecture decision with several forks the
RFC itself flags:

1. **Wire width.** The RFC constrains parameters to 24 bits because it assumes
   #121's int24 argument. The implemented v2 keeps int32 (ADR-0002). Does the
   skill model adopt the existing int32 argument, narrow later, or move richer
   parameters to new frame types/opcodes?
2. **Type budget.** Three parameter kinds and no strings/structs/lists is a
   deliberate restriction. That is a design commitment for every future skill.
3. **State model.** `holding_object` and `dock_reached` are inferred beliefs with
   provenance; there is no observed state store today (only `DeviceState.mode`,
   heartbeat/session and last command result). Deciding which beliefs exist and
   when they go stale is required before a dry-run validator means anything.
4. **Risk and confirmation.** `high` requires a confirmation token; `restricted`
   requires an operator session and is refused for AI/perception sources — both
   depend on admission/source identity (ADR-0012 and Decision B in ADR-0001).
5. **Execution shape.** A plan as one `ExecutePlan` leaf vs. generated behavior
   trees; who owns `on_failure`; `retry(n)` semantics on a device fault.
6. **Who generates the schema** from the manifest (ADR-0008) and how the Python
   adapter consumes it.

No small, uncontroversial code slice would actually implement a skill model;
adding types without the state model, validator and source policy would create
dead schema. It needs owner acceptance first.

## If accepted, the smallest coherent first slice

Suggested (not decided): add read-only `skills` metadata to the manifest
(`enum`/`uint`/`int[min,max]`, preconditions, risk) plus a pure function that
validates one skill call against the manifest, with tests and no execution
change; then a dry-run state simulator; then execution policies; then source/risk
enforcement once admission exists. The RFC's tests (§6) can be written against the
validator before any of it is wired to dispatch.

## Decision needed

Accept or reject the narrow skill model; if accepted, answer the wire-width,
belief-state, risk/source and execution-shape questions above.
