# Decision Records for the 2026-11 RFC Set (#120–#133)

These records give each design RFC in the `embodied-agent-runtime` backlog a
disposition: what `main` actually does today, which decision (if any) the merged
code embodies, and what is still an owner decision rather than a task.

They were written on 2026-12-27 against `main` at `c392ef0`. They are a
retrospective inventory, not new approval: where a record says "implemented",
that means the behaviour is on `main` and is pinned by tests or history notes;
where it says "open", the proposal has not been accepted and no code should be
written against it merely because this document exists.

## Status vocabulary

| Status | Meaning |
| --- | --- |
| **Implemented** | The decision is visible in merged code/tests/docs. The record was reconstructed from those changes. |
| **Partially implemented** | A useful slice is on `main`; the remaining clauses of the RFC are not accepted or not built. |
| **Alternative adopted** | A different design than the RFC was merged; the RFC itself remains open. |
| **Open — decision required** | No accepted decision; either nothing is built or only unrelated precursors exist. |
| **Executed** | The plan was carried out; only forward-looking hygiene items may remain. |

An ADR number is the issue number offset by 119: ADR 0001 answers #120, ADR 0014
answers #133. That keeps the register stable if issues are reordered.

## Register

| ADR | Issue | Topic | Status on `main` | Main evidence |
| --- | --- | --- | --- | --- |
| [0001](0001-gating-decisions.md) | #120 | Sequence and the three gating decisions | A settled in practice; B and C open | `aa2cecb`, `loopback_server.cpp:41`, `SECURITY.md` |
| [0002](0002-session-scoped-wire-protocol.md) | #121 | Session-scoped wire protocol v2 | Implemented with deviations; liveness half incomplete | `aa2cecb`, `8e06c68`, `protocol.hpp` |
| [0003](0003-error-vocabulary.md) | #122 | Outcome / reason / origin fields | Alternative adopted (layer-partitioned codes); RFC open | `078e591`, `error_code.hpp` |
| [0004](0004-deadline-and-clock-seam.md) | #123 | Absolute deadline and replaceable clock | Open — not implemented | no `runtime_clock`; 77 `steady_clock::now()` sites |
| [0005](0005-transport-interface.md) | #124 | Transport interface and conformance suite | Partially implemented — interface + fake; conformance/fault injection open | `7b5f865`, `transport.hpp`, `in_memory_transport.hpp` |
| [0006](0006-emergency-stop.md) | #125 | Emergency stop as a wire guarantee | Open — gated on Decision C | no supervisor/estop; `docs/cancel-stop-sequence.md` |
| [0007](0007-ci-budget-and-seeds.md) | #126 | CI budget, gates and seeds | Mostly implemented; seeds/nightly/split open | `.github/workflows/ros2-ci.yml`, `eb71a3a` |
| [0008](0008-capability-manifest.md) | #127 | Capability manifest as only source | Partially implemented — manifest shipped; fallback and second half open | `0deb0aa`, `history/022`, `capabilities.yaml` |
| [0009](0009-child-action-state-machine.md) | #128 | One bounded child-Action state machine | Partially implemented — gateway table only | `fdb578d`, `request_state.hpp` |
| [0010](0010-observability-and-black-box.md) | #129 | Observability and black box | Early precursor only; open | `stage_event_log.hpp`, `Recorder` |
| [0011](0011-skill-model.md) | #130 | Skill model that survives the wire | Open — not implemented | `capabilities.yaml` closed argument sets only |
| [0012](0012-admission-and-arbitration.md) | #131 | Admission with source, budget, arbitration | Open — identity ledger exists; source/queue missing | `durable_idempotency.hpp`, `gateway_service.cpp` |
| [0013](0013-ai-instruction-service.md) | #132 | Resident AI instruction service and plan contract | Open — one-shot adapters and strict contract exist | `model_contract.py`, `ai_model_adapter_node.py` |
| [0014](0014-branch-stack-landing.md) | #133 | Landing the eight-branch stack | Executed; hygiene follow-ups remain | merge commits `7060229`…`a319389` |

## What changed in this batch

- Added these records under `docs/decisions/`; no runtime behaviour changed.
- Added `.github/pull_request_template.md` to carry the "tests run on the merged
  tree" line that #133 §5 asks for.
- Corrected the `capabilities.yaml` header comment: the three adapters do **not**
  read the manifest yet, and a node without `capabilities_file` does not log a
  fallback on every component (see ADR 0008).

## Reading rule

`docs/history/` records *what changed and how it was measured* at the time.
`docs/decisions/` records *which design choice the tree now embodies and which
remain undecided*. When they disagree, the code and tests win; update the
decision record rather than the history note.

## The three questions from #120

If only one thing is read first, read [ADR 0001](0001-gating-decisions.md): the
wire protocol, gRPC exposure and safety classification are the three decisions
that change the shape of everything else, and only the first has effectively
been answered so far.
