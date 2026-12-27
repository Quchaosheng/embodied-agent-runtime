# ADR 0002: A session-scoped wire protocol (v2)

- **Issue:** #121 (closes #84, #99 in `aa2cecb`)
- **Status:** Implemented for the replay-cache collision; the liveness clauses are
  only partially implemented. The RFC's exact frame layout was **not** adopted.
- **Recorded:** 2026-12-27 against `main` `c392ef0`
- **Related:** ADR-0001 (Decision A), ADR-0005 (transport), ADR-0006 (estop)

## What was decided and why

The replay-cache collision (#84) had one root cause: a command identity was
`command_id` alone, while the device's replay cache outlived every process that
talked to it. `aa2cecb` changed the identity to `(session, command_id)` and made
each bridge process announce a session before its first command. A device that
sees a new session drops cached commands from other sessions, so a restarted
bridge cannot be answered from a previous process's cache. STOP never enters or
reads the cache, so replaying it cannot fabricate a stop.

The frame id carries both the session and the frame kind, which also gives the
protocol room for session-start, heartbeat and separate execution-status frames
without changing the 8-byte payload.

## Implemented layout (as on `main`)

From `ros2_ws/src/runtime_can/include/runtime_can/protocol.hpp:11-74`:

```
bits 10..8  session, 0-7       (the bridge picks one at startup)
bits  7..4  frame kind         0 command, 1 response, 2 status,
                               3 session-start, 4 heartbeat
bits  3..0  unused, zero
payload     up to 8 bytes      session is also data[0]; the decoder refuses
                               a frame whose two sessions disagree
```

Constants: `kProtocolVersion = 2`, `kPayloadSize = 8`, `kStopOpcode = 0xFF`,
`kApplicationCommandIdMax = 0x7FFF`, `kStopCommandIdMin = 0x8000`.

Session selection is in `device_bridge/include/device_bridge/device_bridge_node.hpp`:
the bridge uses a configured positive `session` or allocates one, opens filters for
its response/status ids, and sends `SessionStart` before serving commands. The
virtual device (`virtual_can_device/src/virtual_can_device_node.cpp`) filters by
frame kind, listens for session-start and heartbeat frames, keys its replay cache
by `CommandKey{session, command_id}`, answers in the command's session, and
clears other-session entries in `start_session`.

Follow-up fixes that are part of the implemented design:

- `8e06c68`: the session was moved below bit 11 because `SocketCan` ANDs ids with
  `CAN_SFF_MASK`; the first landing could silently truncate it.
- `75cb9f1`, `2e365db`: the virtual device matches by frame kind (a session-nibble
  id would otherwise be filtered out) and answers in the session the command
  arrived in.
- `e1de822`, `9033c3c`: E2E assertions read frame kinds and error codes from the
  tables rather than v1 literals.

## Deviations from RFC #121

| RFC #121 proposed | `main` implements | Why / consequence |
| --- | --- | --- |
| Session byte (8-bit) in a fixed 8-byte payload; new v2 layout with `version=0x02` in byte 0 | Session in bits 10..8 of the 11-bit id plus `data[0]`; no version byte in the payload | The standard-frame mask leaves 11 bits; 3 bits were what fit after reserving kind bits. Sessions wrap every 8 processes, which is safe because any session change clears the cache |
| Argument narrows from int32 to int24 | Argument stays int32 | No skill model/parameter envelope exists yet (ADR-0011); narrowing now would constrain a feature not designed |
| Frame types `0x100`–`0x105` incl. `device_event` | Kind nibble: 0–4; **no `device_event` frame** | Only the frames actually used were built; device-initiated events remain a gap |
| v1 and v2 fail closed with an explicit version error | No negotiation and no version check: bridge and virtual device speak v2 directly. Session 1 reproduces v1's ids (`0x100`–`0x102`) and its payload byte is also `1`, so a session-1 v2 frame is **wire-identical** to a v1 frame; other session ids fail as `kWrongFrameId`. `kUnsupportedVersion` remains declared but unused | A v1/v2 mixed population is not rejected loudly, contrary to #121 §1. No real firmware interoperates today, so migration was done in one step; the header comment now states this instead of claiming the two never collide |
| Device state machine: `NO_SESSION` refuses commands with `SESSION_REQUIRED`; `STOPPED_ON_TIMEOUT` latched until session `BEGIN` | Device starts on session 1 and accepts commands without a session `BEGIN`; on heartbeat loss it publishes `STOPPED` once with fault `0x7E01` but does **not** refuse subsequent commands | The virtual device is a test double, not a safety ECU; still, a command in "no session" is not refused as the RFC requires |

## Heartbeat: present on the wire, incomplete end to end

- Encoding/decoding exists (`encode_heartbeat`/`decode_heartbeat`, 3 bytes:
  session, counter, device mode) and is tested in `test_protocol` and
  `virtual_can_device/test/test_command_cache.cpp`.
- The virtual device's `check_heartbeat()` (driven by a 50 ms wall timer) stops on
  its own after `heartbeat_timeout_ms` without a beat and reports fault code
  `0x7E01`; `heartbeat_timeout_ms` defaults to `0` (guard disabled).
- **The bridge does not emit heartbeats.** A search for `encode_heartbeat` /
  `kHeartbeatFrameKind` outside `runtime_can` finds only the virtual device's
  receive/filter path. With a positive `heartbeat_timeout_ms`, the device would
  therefore stop because no producer exists.
- `heartbeat_latched_` in `virtual_can_device_node.cpp` is set on timeout and is
  never cleared (including by `start_session`), so the timeout can fire at most
  once per device process. The RFC's "latched until session BEGIN" is not
  implemented.

These are implementation gaps in a merged design, not a reason to revert the
session work. They should be tracked as follow-ups before claiming the heartbeat
half of #99/#121 is complete.

## What is proven, and by what

- `runtime_can/test/test_protocol.cpp` (10 cases): round-trips, session mismatch
  rejection, separate STOP namespace, unknown completion rejection, every
  session/frame-kind id fits the 11-bit mask.
- `virtual_can_device/test/test_command_cache.cpp` (6 cases): same id in two
  sessions is two identities, cache clear by session, STOP never cached, answers
  carry the command's session, every frame kind fits one 11-bit id.
- `virtual_can_device/test/test_device_modes.cpp` (3 cases): modes list.
- The industrial `vcan0` E2E was migrated to frame-kind assertions, but it has no
  restart/session scenario; the Phase 1 exit criterion from #120 ("kill and
  restart the bridge, first command executes, no cache entry survives") is not
  covered by an E2E or node test on this host.

## Decision still needed

1. Confirm the implemented layout (session in the id, int32 argument) is the
   accepted v2 design and close #121 as superseded-with-deviations.
2. Decide whether to finish the liveness half: bridge heartbeat producer, device
   `NO_SESSION` refusal, `STOPPED_ON_TIMEOUT` latch semantics, `device_event`
   frame, or explicitly scope them out for the virtual-device-only setup.
3. If a real device firmware is ever targeted, define v1/v2 compatibility and
   the error reason for an unsupported version.
