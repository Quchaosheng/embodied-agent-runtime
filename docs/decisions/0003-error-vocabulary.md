# ADR 0003: One error vocabulary — partitioned codes now, outcome/reason/origin later?

- **Issue:** #122 (relates to #83, #96)
- **Status:** **Alternative adopted** — the tree implements a layer-partitioned
  error-code table (`078e591`, closes #83). The RFC's `outcome` / `reason` /
  `origin` split is **not** implemented and remains open.
- **Recorded:** 2026-12-27 against `main` `c392ef0`
- **Related:** ADR-0009 (state machine), ADR-0010 (observability)

## What #122 argued

Partitioning the 16-bit space per layer stops #83's collisions but leaves codes
meaning different things depending on which component produced them. The RFC
proposes instead:

```
TaskResult {
  Outcome outcome;   // closed enum: COMPLETED, CANCELED, SAFE_STOP, DEVICE_FAULT
  Reason  reason;    // layer-agnostic cause: DEVICE_REJECTED, DEVICE_SILENT, ...
  Layer   origin;    // where it was decided: adapter|orchestrator|executor|bridge|device
  uint32  detail;    // logs only, never branched on
}
```

with `reason` derived from a declared state model, one JSON-source table shared
by C++ and Python, and a proto `Reason` enum.

## What `main` actually decided (`078e591`, 2026-11-13)

The merged fix chose the option the RFC called "the obvious fix":

- `robot_task_interfaces/include/robot_task_interfaces/error_code.hpp` is the one
  table, with non-overlapping ranges:
  `1xx` entry/executor, `2xx` orchestrator, `3xx` bridge-local, `4xx–5xx` gateway,
  `1000–1255` device rejection (`1000 + 8-bit result_code`).
- `layer_of(code)` and `to_string(Layer)` expose whose vocabulary a code belongs
  to; every constant has a `Layer`.
- The gateway replies gained `error_layer` (`SubmitWorkflowReply` field 8,
  `CancelWorkflowReply` field 6, `TaskRecord` field 14) so a client can identify
  the owning layer without decoding the number.
- Existing expectations were migrated to read shared constants instead of
  literals (`9033c3c`, `824541e`); tests enumerate every constant, check
  uniqueness and range placement, and walk all 256 device result codes
  (`test_error_code`, 5 cases).
- The old `error_code == ...` branching has largely disappeared from source: a
  search of `ros2_ws/src` for `error_code ==` finds only two lines, neither a
  vocabulary branch (`gateway_service.cpp:471` treats zero specially, and
  `store.cpp:107` compares records).

This is a real improvement over the pre-`078e591` state where three layers used
205/206 differently and a device code could masquerade as a gateway code. It is
also not what #122 asked for: a caller still reads `outcome` + a numeric
`error_code` and may need `error_layer` to interpret it, and there is no
layer-agnostic `Reason`, no state model, and no single JSON table consumed by
Python.

## Current contract (evidence)

- `TaskEvent.msg`: `outcome`, `error_code`, `message` (plus `action_status`,
  `request_id`, `workflow_id`, `goal_id`). No `reason` or `origin` field.
- `ExecuteDeviceCommand.action` / `ExecuteTask.action`: `outcome` + `error_code`
  + `message`. `completion` was added separately (#96 partial, `016`) to carry
  ACK-only vs device-confirmed completion.
- `robot_runtime.proto`: replies carry `state`, `outcome`, `error_code`,
  `error_layer`, `message`; no `Reason` enum.
- `reason_code` exists only as a free-form string in stage events (ADR-0010).

Two layers reporting the same *cause* can therefore still produce different
numeric codes (e.g. executor `113` vs orchestrator `207` for an unconfirmed
cancel — both are declared distinct constants in the table). `error_layer`
disambiguates, but the RFC's "same cause, same reason" property does not hold.

## Decision needed

Pick one explicitly, because both are defensible:

1. **Keep the partition** as the accepted design: close #122 with a note that
   `outcome + error_code + error_layer` is the vocabulary, and either rename or
   delete the unused version/proto-`Reason` parts of the RFC. Cost: future callers
   must know to branch on `error_layer` too, and Python has no shared source
   table.
2. **Adopt #122's reason/origin split**: additive fields on `TaskResult`/
   `TaskEvent`/`TaskRecord`, a single checked-in table consumed by C++ and Python,
   a proto `Reason` enum, and derivation from the state model (which also needs
   ADR-0009's shared machine). This is an interface-wide migration; `error_code`
   would stay populated for one release per RFC §5.

Neither choice is made by this record. The questions worth answering first are:

- Is "callers branch only on `outcome`/`reason`" required for multi-layer
  consumers, or is the current `error_code` table sufficient for the product?
- Should Python (AI/perception adapters) share the table, or is it acceptable for
  them to translate their own failure names into numeric codes?
- Which `(outcome, reason)` pairs are legal — i.e. is #128's state model accepted?
