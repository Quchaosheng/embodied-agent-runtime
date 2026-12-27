# ADR 0005: A transport interface, and the conformance suite every implementation must pass

- **Issue:** #124 (relates to #94, #85, #88)
- **Status:** **Partially implemented.** `runtime_can::Transport`,
  `SocketCan`, `InMemoryTransport` and the resident receive thread (`CanLink`)
  are merged (`7b5f865`). The shared conformance suite and seeded fault-injection
  fake are **not** implemented.
- **Recorded:** 2026-12-27 against `main` `c392ef0`
- **Related:** ADR-0002 (protocol), ADR-0007 (CI), ADR-0010 (observability)

## What shipped (`7b5f865`, 2026-11-13, closes #94/#85/#88)

- `runtime_can/include/runtime_can/transport.hpp` defines `Transport`:
  `open`, `set_filter` (one id or two ids), `set_kind_filter(frame_kinds, mask)`,
  `send`, `receive(frame, timeout, error, BusState*)`, `close`, `is_open`.
- `SocketCan` implements it with its pre-interface behaviour and error strings
  preserved (the E2E greps some of them).
- `InMemoryTransport` is an in-tree test double: scripted responder, bounded
  inbound queue with drop counter, `inject_bus_state`, `fail_send`/`fail_receive`
  + `clear_errors`, recorded `sent_frames()`.
- `CanLink` owns the socket for the life of a node on a resident receive thread,
  routes frames by type, decodes `CAN_ERR_FLAG` into `BusState` (bus-off,
  error-passive, RX overflow), re-opens on bus-off/down and exposes unmatched /
  overflow / reconnect counters as diagnostics.
- Both nodes take a `std::shared_ptr<Transport>` (bridge via constructor
  argument, default `SocketCan`), which lets `test_device_bridge_node` drive a
  real Action client without vcan.

## Differences from the RFC's proposed interface

| RFC #124 | Implemented |
| --- | --- |
| `SendStatus { kOk, kQueueFull, kClosed, kError }` | `send` returns `bool`; no distinct queue-full status |
| `ReceivedFrame { RawFrame, hw_timestamp }` | No timestamp is returned; `receive` fills `RawFrame` only (no `SO_TIMESTAMPNS`) |
| `set_filter(const std::vector<uint32_t>& ids)` | Overloads for one or two ids, plus `set_kind_filter(vector kinds, mask)` so a session-agnostic device filter can match any session |
| `ScriptedTransport` with seeded drop/delay/duplicate/corrupt/bus-off/wedge | `InMemoryTransport` with manual injection/failure switches; no seed, no scheduled corruption/delay/duplication |
| Shared conformance suite run against every implementation | Per-implementation tests only |

The two-id overload and kind filter were shaped by what the bridge and virtual
device actually needed (`CanLink::start` filters response+status ids; the virtual
device matches kinds across sessions). Those are reasonable choices; they are
recorded here because the RFC text and the interface now differ.

## Test coverage that exists

- `runtime_can/test/test_in_memory_transport.cpp` (6 cases): in-order delivery,
  responder, receive timeout, bounded inbound + drop count, bus-state delivery,
  injected send/receive errors.
- `runtime_can/test/test_can_link.cpp` (10 cases): resident receive routing,
  response/status matching, bus state/reopen, counters, etc.
- `device_bridge/test/test_device_bridge_node.cpp` (8 cases): ACK, ACK timeout +
  STOP, device rejection, completion status, cancel + STOP, transport error,
  rejected STOP, shutdown with command in flight — all with no vcan.
  Verified locally with `ROS_LOG_DIR` inside a writable tree: **8/8 passed**;
  `task_executor/test_executor_safety` **22/22 passed** under the same setup.

## Conformance cases from the RFC not yet covered

Against the current interface, none of these is a shared suite yet; some are not
even exercised against the fake:

- open on a missing interface (`InMemoryTransport::open` always succeeds; its
  `interface_name` is not validated);
- open twice and send-before-open / send-after-close as a common contract;
- `receive(timeout=0)` and negative timeout;
- filter excludes an id — `InMemoryTransport` deliberately ignores filters
  ("Filtering is the socket's job; a fake delivers what a test injects"), so the
  fake would **pass** while the real socket filtered, which is exactly the
  "passes on the fake, fails on hardware" failure mode the RFC warns about;
- close while a receive is blocked (`InMemoryTransport::receive` waits on a
  condition variable that `close()` does not notify; it wakes on timeout);
- concurrent send while receiving;
- seeded fault injection (`drop N`, delay, duplicate, corrupt, bus-off after N,
  stop delivering).

`virtual_can_device` still talks to `SocketCan` directly and was not converted to
the transport seam (RFC migration step 4). It remains the reference for a device
that misbehaves on demand, so it cannot currently be driven by
`InMemoryTransport`.

## Decision needed

1. Confirm the shipped `Transport` shape is the final interface, or schedule the
   RFC additions (`SendStatus`, hardware timestamps, vector filter).
2. Is a shared conformance suite required before new implementations land? If
   yes, the next step is a table-driven suite instantiated for both
   `InMemoryTransport` and `SocketCan` (the latter skipping only when no `vcan0`
   exists), plus fixing `InMemoryTransport` to honour filters and close wakeups.
3. Is seeded fault injection wanted (it is also the prerequisite for #126's
   `EAR_SEED` convention, ADR-0007)?
4. Convert `virtual_can_device` to `Transport`? This would also make heartbeat and
   session behavior testable without vcan.
