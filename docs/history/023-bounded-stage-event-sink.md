# The Stage Event Sink Is Bounded and Off the Calling Thread

`StageEventLog::emit()` used to format a RuntimeEvent v2 line and call
`write(2)` on whatever thread called it. The bridge calls `emit()` from its
command path — including the ACK, retry and STOP steps that must keep the CAN
transaction moving — so a slow filesystem, a full disk or an NFS mount stalled
that path. A short write returned silently and the record was simply gone.

This is the event-sink half of #98. It does not yet unify `TaskEvent` and the
stage log into one stream; that part is still open and is described at the end.

## What changed

`runtime_history::StageEventLog` now has:

- **A bounded queue and one writer thread.** `emit()` formats the line and
  enqueues it; the file descriptor is owned by the writer. Formatting happens on
  the caller so `pid`/`tid` still describe the emitting thread.
- **Drop and write-error counters**, exposed through `stats()`: `enqueued`,
  `written`, `dropped`, `write_errors`, `last_error`. A full queue drops and
  counts instead of blocking the caller.
- **Opening failure is reported, not hidden.** Previously a non-empty path that
  could not be opened left `enabled() == false`, which looked identical to the
  feature being switched off. It now stays enabled, records the open error once
  and counts subsequent emits as dropped.
- **Drain on shutdown and `flush()`** for tests and callers that need the file
  complete while the process is alive.
- **Configurable bound** through `stage_event_queue_capacity` (default 1024) on
  `device_bridge`, `task_executor` and the gateway service.
- **Diagnostics surfacing**: `device_bridge`, `task_executor` and `runtime_gateway`
  append `stage_events_enqueued`, `stage_events_written`,
  `stage_events_dropped` and `stage_event_write_errors` to their
  `/diagnostics` status. Any drop or write error turns the status into `ERROR`
  with the message "stage event capture is losing records", so the monitor sees
  lost evidence as a degraded runtime rather than as silence.

The bridge's `emit_stage()` and the executor's `emit_stage()` now touch only
memory; the CAN command path performs no file I/O. The `CanLink` receive thread
never called `emit_stage()` directly, and still does not.

## Measured

Run on 2026-12-27, ROS 2 Jazzy, x86_64, in the worktree (no `vcan0`; the bridge
tests use the injected `InMemoryTransport`):

| test binary | result |
| --- | --- |
| `build/runtime_history/test_stage_event_log` | 8 passed |
| `build/device_bridge/test_device_bridge_node` | 9 passed |
| `build/device_bridge/test_diagnostic_state` | 12 passed |
| `build/task_executor/test_executor_safety` | 22 passed |
| `build/runtime_gateway/test_grpc_validation` | 14 passed |

`test_stage_event_log` gained four cases: ordered writes from the worker,
`emit()` returning while the writer is blocked and refusing the overflow with a
counted drop, a failing write being counted with its reason, and an unopenable
path being reported instead of silently disabling the log. The existing
parser-ready, escaping, sequence-id and disabled-log cases still pass; the
executor stage-order test now waits for the tail marker because the writer is
asynchronous.

`flake8`/`pytest` lint targets were not run to completion on this host: the
environment's multiprocessing semaphores are denied (`PermissionError`) and the
user-site `pytest` conflicts with `launch_testing`. This is an environment
limitation, not a test result; see the report for the exact commands and
workarounds.

## Still open from #98

- `TaskEvent` and the stage log are still two event paths; there is no single
  schema/identity, and `runtime_history` still subscribes to `TaskEvent` rather
  than to an event stream.
- No black-box capture has been built on the sink yet.
