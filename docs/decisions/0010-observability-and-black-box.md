# ADR 0010: Observability that answers "why did this stop?"

- **Issue:** #129 (relates to #98)
- **Status:** **Open — early precursor only.** A structured stage-event log and
  the bounded TaskEvent recorder exist; the request-scoped sequence, bounded
  non-blocking event writer, raw-CAN black box and metrics endpoint do **not**.
- **Recorded:** 2026-12-27 against `main` `c392ef0`
- **Related:** ADR-0003 (reason vocabulary), ADR-0004 (clock seam),
  ADR-0006 (black box gated on Decision C)

## What exists today

**Stage event log** — `runtime_history/include/runtime_history/stage_event_log.hpp`

- One JSONL line per stage with `trace_id`, `sequence_id`, `source_node`,
  `stage`, `timestamp_ns`, `event_name`, `event_type`, `pid`, `tid`, `host_id`,
  `clock_id: monotonic`, `duration_ns`, `status`, `reason_code`, `extra_json`.
- `sequence_id` is a stable hash of `trace_id` (`stage_sequence_id`) so stages of
  one trace group together across processes; it is **not** a per-request
  monotonic sequence number.
- Writing is synchronous: `emit()` formats a line and writes it under a mutex
  (`stage_event_log.hpp:145-158`). It returns early when the path is empty or the
  descriptor failed; there is no queue, no drop counter and no writer thread.
- `trace_id` is effectively optional: the gateway and bridge skip events when it
  is empty; the executor sets it to `task_id` for child commands; the
  `ExecuteDeviceCommand.action` comment still calls it "empty when caller has no
  trace". `request_id` is carried separately on TaskEvent/TaskRecord.
- Consumers: `scripts/stage_latency_report.py`, `scripts/performance_regression.py`
  and `test_performance_regression.py` / `test_stage_latency_report.py`.

**Task events and history**

- `TaskEvent` is terminal-only, published once per task; `Recorder` is a bounded
  queue (capacity 256) with a writer thread; duplicates/conflicts counted as
  errors.
- `RuntimeStats` now reports success vs failure percentiles separately and a
  `rejected_count` for requests rejected before an Action started
  (`7126058`, `018`).
- `ResetFault` and diagnostics counters exist per component.

**What does not exist**

- No mandatory request-scoped id derived at the entry point when a client omits
  one.
- No per-request monotonic `seq` field to reconstruct order without trusting wall
  clocks; the hash only groups.
- No typed `cause` (ADR-0003's `reason`); `reason_code` is a free-form string.
- No bounded async writer / drop counter for stage events; a slow disk blocks the
  emitting thread under the mutex.
- No black-box ring buffer of raw CAN frames + events, no flush-before-exit on
  latched fault/estop, no `frames.bin`/`events.jsonl`/`meta.json` dump.
- No Prometheus/text metrics endpoint; no histograms for `ack_latency_ms`,
  `stop_latency_ms`, `cancel_to_terminal_ms`, `outcome_total`, `queue_drops_total`,
  `session_changes_total`, `device_silent_seconds`. The metrics in the RFC are
  either absent or approximated by `RuntimeStats` aggregates.
- No retention policy change beyond existing history cleanup; raw frames are not
  kept anywhere (so nothing leaks, but nothing can be replayed for diagnosis).

The RFC's definition of done — "from a single failing request id, one command
produces the ordered event list, the CAN frames around the failure, the effective
capability hash, and declared-vs-measured stop latency, with no source reading" —
is not reachable today:

| Artifact | Today |
| --- | --- |
| ordered event list | yes, if `trace_id` was populated; ordered by timestamps, not a per-request `seq` |
| CAN frames around failure | only in E2E evidence captures, not from a running system |
| effective capability hash | no such field (ADR-0008) |
| declared-vs-measured stop latency | neither declared nor measured (ADR-0006) |

## Dependencies and why it was not built here

- The black box on latched fault/estop is tied to Decision C (#120) and the
  estop/latch design (ADR-0006). If the project declares itself not safety-related,
  the black box is a debugging feature with lower priority; if safety-related, it
  is mandatory.
- Metrics with `reason`/`origin` labels depend on ADR-0003; `stop_latency_ms`
  depends on ADR-0006; accurate ACK/stop latency needs hardware timestamps or at
  least the transport timestamp field (ADR-0005).
- Converting the stage log to an async bounded queue touches every emitting node
  and the offline parsers' expectations; it needs a decision on drop accounting
  and line ordering.

## Decision needed

1. Is the black box required (Decision C), and if so, who consumes the dump and
   what retention/memory budget applies (RFC estimates ~4 MB for 60 s at 1 Mbit/s)?
2. Should `trace_id` become mandatory and derived from `request_id`, and should a
   monotonic `seq` be added to the event schema? This changes the JSONL contract
   consumed by offline scripts.
3. Should stage-event emission become asynchronous with a drop counter; what is
   the acceptable loss policy under load?
4. Which metrics are actually wanted first (Prometheus endpoint vs. widening
   `GetStats`), and is loopback-only opt-in acceptable (depends on Decision B)?
