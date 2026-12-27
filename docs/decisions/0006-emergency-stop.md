# ADR 0006: An emergency stop that is a wire guarantee, with a latency budget

- **Issue:** #125 (design behind #100, #101)
- **Status:** **Open — not implemented.** Gated on Decision C in
  [ADR 0001](0001-gating-decisions.md). No `runtime_supervisor`, estop service,
  persistent safety latch or declared stop-latency budget exists.
- **Recorded:** 2026-12-27 against `main` `c392ef0`
- **Related:** ADR-0001 (Decision C), ADR-0002 (heartbeat/device events),
  ADR-0005 (transport timestamps), ADR-0010 (black box)

## Current stop behaviour

The only stop path goes through the goal chain (see
`docs/cancel-stop-sequence.md`):

```
Client cancel -> ExecuteWorkflow -> ExecuteTask -> DeviceBridge
             -> STOP(command_id >= 0x8000) -> device
```

Properties of that path, on `main`:

- It needs an active goal and a live executor/orchestrator/client. If no goal is
  running, there is no stop to send; if the executor or orchestrator is down, the
  path does not run.
- The bridge also stops an active command on `SIGINT`/`SIGTERM` (`9ba4fd4`,
  `fix(device_bridge): stop the device and report the result on SIGINT/SIGTERM`)
  and during clean shutdown (`635de60`); that covers process teardown with a
  command in flight, not an operator pressing "stop" while idle.
- `ResetFault` services on bridge and executor clear a component's latched
  error and refuse when a command/task is in flight (`020`, `a60415b`); this is
  per-component recovery, not a system estop latch.
- A matching STOP ACK is recorded as protocol evidence, not physical stopping
  (`docs/cancel-stop-sequence.md`).
- The virtual device stops on its own after `heartbeat_timeout_ms` without a
  heartbeat and reports fault `0x7E01`; however the bridge does not emit periodic
  heartbeats and the timeout defaults to `0`, so this cannot be relied on today
  (ADR-0002).
- `capabilities.yaml` has no declared `stop_latency_ms`; there is no measured
  estop latency and no `stop_latency_ms` metric (ADR-0010).

No code path provides: stop while idle, stop with the executor down, stop with
the bridge worker blocked, a latch that blocks every entry point and survives a
restart, or a two-fact clear (operator ack + observed device stopped).

## Why this is open

Two of the RFC's preconditions are not met:

1. **Decision C** (#120) is unresolved. If the project declares itself not a
   safety-related system, the supervisor is "monitoring with extra steps" and the
   honest action is to close or narrow #125. If it is safety-related, the latency
   budget, out-of-band stop path, latch and black box become requirements.
2. Several inputs the RFC assumes are missing or partial:
   - hardware timestamps on received frames for honest ACK/stop latency
     measurement (not in `Transport`, ADR-0005);
   - a bridge heartbeat producer and `device_event` frame for detection
     (`STOPPED_ON_TIMEOUT` etc., ADR-0002);
   - a persistent safety state store — the current latch lives only in
     `diagnostic_state` of each component.
3. Building a stop path that bypasses the goal chain is a safety design change.
   It needs an owner-declared latency number to meet, not a plausible default
   invented by an implementation batch.

## What the RFC proposes (for reference when decided)

- **Mechanism A (recommended):** a dedicated thread in the bridge owns a second
  socket / guarded writer and writes STOP on a condition variable, independent of
  the worker, goals, executor, orchestrator or gateway.
- **Fallback B:** an independent supervisor process emits STOP on the shared bus,
  identifiable via the existing `kStopCommandIdMin` range.
- Latency budget: detect ≤ 100 ms, decision ≤ 1 ms, enqueue+write ≤ 5 ms, device
  receive ≤ 1 ms at 1 Mbit/s, device act = declared `stop_latency_ms` in the
  manifest.
- Latching: `ESTOP_LATCHED` / `FAULT_LATCHED` block every entry point; clearing
  requires operator acknowledgement **and** an observed device-stopped state;
  the latch survives node restart and records who/why.
- `runtime_supervisor` subscribes to `DeviceState`/diagnostics/heartbeat events,
  owns the mode machine and latch, publishes `/runtime/mode` and its diagnostics;
  it must not import the task path.

## Tests the RFC requires (none exist on `main`)

Stop while idle; stop while a command is in flight (STOP interleaves, command
reports CANCELED, no ACK mismatch); stop with the executor absent; stop with the
bridge worker blocked in receive; clear without device confirmation refused;
restart while latched stays latched. These require the transport fake/scripted
faults (ADR-0005) and ideally the clock seam (ADR-0004) for deterministic timing.

## Decision needed

1. Answer Decision C in ADR-0001: safety-related or monitoring-only?
2. If safety-related: accept the latency budget numbers, choose A/B mechanism,
   define latch persistence and who may clear it, and add `stop_latency_ms` to
   the capability manifest.
3. If monitoring-only: close #125/#100 or restate them as "operator cancel with
   clearer naming", and make README/SECURITY say so explicitly.
4. In either case: define what physical safety chain the software assumes
   (`SECURITY.md`'s "hardware emergency stop, safety PLC..." remains the stated
   boundary — no software work here replaces it).
