# ResetFault Resynchronises With the Device Before Clearing

The `ResetFault` server added in `020` cleared a software latch and nothing
else. If the device was unreachable, mid-motion or reporting a fault, the next
call cleared the flag anyway and `/runtime/ready` became true while the world
was not known to be safe.

`~/reset_fault` on `device_bridge` now treats `clear_latched_fault=true` as a
resynchronisation:

1. Claim the bridge's single command slot for the whole reset, so an
   `ExecuteDeviceCommand` goal cannot race the STOP on the wire.
2. Send a STOP with a STOP-range command id.
3. Wait for the device's own response. Only `result_code == 0` **and**
   `device_mode == STOPPED` confirms the device is stopped; a NORMAL/BUSY/FAULT
   mode or a non-zero result is a refusal.
4. Clear the latch only after that confirmation. A timeout, bus-off, transport
   error or rejected STOP leaves the latch set (and the failed STOP is recorded
   as a stop failure, so the probe reports what happened).

Repeated resets are idempotent in effect: each one still sends STOP and waits
for confirmation, and on a healthy unlatched device answers
`accepted=true` with "no fault was latched".

The probe (`clear_latched_fault=false`) is unchanged in shape — `accepted=false`
— but now reports what was latched: the cause and the UTC time the latch was
set.

## Latch provenance

`DeviceDiagnosticState` records `latch_cause` (`ack_timeout`, `device_fault`,
`bus_off`, `stop_failure`, `transport_error`) and `latched_at_ns` when a failure
latches; both appear in the bridge diagnostics snapshot. A successful reset
reports what it cleared, e.g.
`device confirmed STOPPED; latched fault cleared (cause=device_fault at 2026-12-27T09:32:49Z)`.
The cause and timestamp survive a clear as the history of the last latch.

## Measured

Run on 2026-12-27 against `DeviceBridgeNode` with the injected
`InMemoryTransport` (no `vcan0`):

| step | result |
| --- | --- |
| device rejects a command (`result_code=7`) | `DEVICE_FAULT`, latch cause `device_fault` |
| probe | `accepted=false`, names `device_fault` and the latch time |
| device goes silent, reset | STOP sent, ACK times out, reset refused (`not confirmed`), latch stays set |
| device answers STOP with `STOPPED`, reset | `accepted=true`, reports `cause=...` and that it cleared |
| probe again | `accepted=false`, "no fault is latched" |
| reset again | `accepted=true`, "no fault was latched" (still stops and confirms) |

| test binary | result |
| --- | --- |
| `build/device_bridge/test_device_bridge_node` | 9 passed (new `ResetRefusesUntilTheDeviceConfirmsStop`) |
| `build/device_bridge/test_diagnostic_state` | 12 passed (new latch cause/time cases; snapshot key count 9→11) |
| `build/runtime_can/test_can_link` | 10 passed (existing reconnect coverage) |

## Still open from #101

- **Refusing to clear an emergency stop without operator confirmation** depends
  on an emergency-stop latch, which does not exist yet (#100). The reset has no
  "operator confirmation" field to check until that exists.
- **Device reconnection** is already implemented in `CanLink` (re-open on
  bus-off and receive error, `reconnects` counter) and was not changed here;
  this reset does not wait for heartbeat-based liveness, because no node sends
  heartbeats yet.
- **Idle-state query** is the STOP response's `device_mode`; the protocol has no
  separate state-query frame, so a device that will not answer STOP cannot be
  confirmed by any other means in this version.
- The executor's latch is still cleared by the executor's own service; it does
  not ask the bridge to confirm the device.
