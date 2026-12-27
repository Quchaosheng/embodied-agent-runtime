# ADR 0008: The capability manifest as the only source of truth

- **Issue:** #127 (first half is `feat/capability-manifest`, merged as PR #119)
- **Status:** **Partially implemented.** One YAML manifest is read by four nodes
  (`0deb0aa`, `a319389`, history `022`). The "loud fallback then invert the
  default", effective-allowlist hash, `GetCapabilities`/`ListCapabilities` RPC and
  generated JSON schema are **not** implemented.
- **Recorded:** 2026-12-27 against `main` `c392ef0`
- **Related:** ADR-0011 (skill model), ADR-0013 (AI plan contract), ADR-0012 (admission)

## What landed

- `runtime_capabilities` reads one YAML (`config/capabilities.yaml`) with
  workflows, targets → int32 argument, `device_commands` (opcode, closed argument
  set, `max_duration_ms`) and global `limits`.
- The loader rejects missing/inconsistent manifests (`Manifest::load`,
  `test_manifest` 6 cases).
- `runtime_gateway`, `task_orchestrator`, `task_executor` and `device_bridge` take
  `capabilities_file`; `runtime_bringup` passes the installed path to all four
  (`runtime.launch.py:32-43, 96, 111, 148, 163`). The bridge validates opcode,
  argument and timeout against the manifest; the executor validates targets and
  rejects a manifest with more than one command.
- `docs/history/022` records the measured narrow-manifest run (`e13`): declared
  commands accepted, undeclared opcode/argument/timeout rejected at the bridge,
  and the same stack without `capabilities_file` accepting (built-in fallback).

## The default that the RFC warns about is still the default

The fallback is deliberate and documented in `022`: empty `capabilities_file`
means "use built-in lists", so existing launch lines keep working. What the RFC
predicted has therefore not been addressed:

- **Two possible answers to "what is allowed".** With no manifest, the gateway
  keeps its built-in workflow list (`gateway_service.cpp:44, 174-180`), the
  orchestrator uses its built-in workflow comparison, the executor uses `targets`
  / `device_opcode` parameters, and the bridge skips manifest checks. Nothing
  compares the effective allowlists across processes.
- **The fallback is mostly silent, not loud.** Only `task_orchestrator` logs
  "Workflow allowlist from ..." when it loads a manifest
  (`task_orchestrator_node.cpp:368-374`). Bridge, executor and gateway do not log
  on fallback in the paths inspected. `docs/history/022` says a node "says so";
  the code does not consistently do that. The `capabilities.yaml` header comment
  has been corrected here to say so explicitly.
- **Effective allowlist hash** — no hash is published as a diagnostic;
  `runtime_monitor` cannot detect that two nodes loaded different allowlists.
- **Inversion** ("no manifest is a startup error") — not done; not scheduled.

## Second half not built

- **No `GetCapabilities` / `ListCapabilities`.** The proto has only
  Submit/Cancel/GetTask/GetStats/ResolveUncertain; a caller/model still needs the
  YAML or hand-written prompt to know the allowlist. `022` lists this as the next
  step.
- **No generated JSON schema** for model structured output, and no checked-in
  schema-equality test. `model_contract.py` hand-writes the prompt/constraints
  from its own allowlists (ADR-0013); adapters are not fed by the manifest.
- **No skill metadata** (description, preconditions, risk level, declared
  `stop_latency_ms`); that is ADR-0011's model, not in the manifest.
- **Adapters still carry their own input lists.** `ai_task_adapter` and
  `perception_task_adapter` have separate workflow/target parameters; they are
  inputs to planners, not enforcement points (`022` "Not done yet"). The
  `capabilities.yaml` header previously claimed "the three adapters" read it; it
  is corrected in this batch.
- **Manifest hygiene / security boundary:** nothing enforces that the manifest
  file is read-only to the runtime user or reviewed like code; the RFC flags this
  as a risk.

## Current consumers vs. proposed surface

| Consumer | Reads `capabilities.yaml` today |
| --- | --- |
| `runtime_gateway` | yes (optional) |
| `task_orchestrator` | yes (optional; logs load) |
| `task_executor` | yes (optional; exactly one device command) |
| `device_bridge` | yes (optional; validates opcode/argument/timeout) |
| `runtime_bringup` | passes the default installed path to the four above |
| `ai_task_adapter` (C++ rule + Python model) | no — own parameters |
| `perception_task_adapter` | no — own parameters |

## Decision needed

1. When is the fallback inverted (no manifest = startup error)? #127 recommends
   one release of loud fallback first; the quiet fallback has already lasted a
   release. Decide whether to implement the hash + monitor readiness check before
   inversion, or go straight to required manifest.
2. Adopt the `ListCapabilities`/`GetCapabilities` RPC and its proto/message shape
   (the RFC sketches `Skill`/`Parameter`/`Limits`, which depends on ADR-0011).
3. Where does the JSON schema live, who generates it, and does CI diff it against
   `capabilities.yaml`?
4. Should the adapters read the manifest for their input lists (RFC says yes;
   `022` says cosmetic until `GetCapabilities` exists)?
