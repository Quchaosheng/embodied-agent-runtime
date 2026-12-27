# ADR 0001: The three gating decisions (wire protocol, exposure, safety)

- **Issue:** #120
- **Status:** Partially decided. Decision A is settled in practice by merged code;
  Decisions B and C remain owner decisions.
- **Recorded:** 2026-12-27 against `main` `c392ef0`
- **Related:** ADR-0002 (protocol), ADR-0004 (deadline), ADR-0006 (estop),
  ADR-0012 (admission)

## Context

#120 is the reading order for thirteen RFCs and asks for three choices that are
hard to reverse because they change what the project is:

- **A — may the wire protocol change?** A v2 frame format affects the virtual
  device, the bridge and any real firmware.
- **B — is the runtime exposed beyond loopback?** Today the gRPC server binds
  `127.0.0.1` with `InsecureServerCredentials`. If it ever listens elsewhere,
  source identity, mTLS and rate limits become mandatory and `Source` cannot be
  a client-supplied field.
- **C — is this a safety-related system?** Not "does it have safety features",
  but "does a failure require a defined response?".

## Decision A — wire protocol change: settled in practice (yes)

The tree contains a session-scoped v2 protocol and a heartbeat frame, landed by
`aa2cecb` (`feat(runtime_can): a session-scoped command identity, and a
heartbeat`, closes #84 and #99 on 2026-11-13). The concrete layout differs from
the one proposed in #121; see [ADR 0002](0002-session-scoped-wire-protocol.md) for the
implemented layout and the remaining clauses.

This answers the *direction* of Decision A (the frame format was allowed to
change) but not the RFC text: #121 should be closed as "implemented with a
different, smaller layout", not as "RFC adopted verbatim".

The Phase 1 exit criterion from #120 ("a bridge restart cannot replay a command")
is covered at the protocol/cache level: the bridge announces a session at startup
and the virtual device clears cached commands from other sessions. Two clauses of
the proposed device state machine are **not** implemented: a command is still
accepted without a session `BEGIN`, and there is no `device_event` frame. The
bridge also does not emit periodic heartbeats, so the device's heartbeat timeout
has no producer in the tree.

## Decision B — exposure beyond loopback: OPEN

Current posture, factually:

- `runtime_gateway/src/loopback_server.cpp:41` calls
  `AddListeningPort("127.0.0.1:" + port, grpc::InsecureServerCredentials(), ...)`.
- The proto has no token, principal or source field; every caller is anonymous.
- `README.md:61` describes the component as "Loopback gRPC API"; no document says
  whether loopback-only is a permanent product boundary or a current limitation.
- `SECURITY.md` talks about credential handling generally but does not state an
  exposure decision.

What is needed from the owner: either

1. **"Loopback forever"** — then write it down as a deployment boundary, and
   ADR-0012's source-authentication half can shrink to local allowlists / a
   trusted co-located caller; or
2. **"Exposed"** — then the prerequisites in #120 are mandatory before exposure:
   source derived from credentials, mTLS, rate limiting, and an explicit threat
   model for ROS/DDS and CAN participants (README already says the application
   boundary is not a substitute for DDS security).

Until this is written down, admission work (#131/#95) cannot choose a design:
the RFC's `Source` field is only meaningful if it cannot be spoofed.

## Decision C — safety-related system: OPEN (current documentation says "not certified")

Existing statements lean towards "not a certified functional-safety system":

- `SECURITY.md:30-38`: "Its validation, deadlines, cancellation handling,
  diagnostics, and software `vcan0` tests are not a certified functional-safety
  system and do not replace a hardware emergency stop, safety PLC, drive-level
  limits, guarded work area, or deployment-specific risk assessment."
- `README.md:17-18, 340-341`: actuator motion and a hardware emergency-stop
  circuit are outside demonstrated scope.
- `docs/cancel-stop-sequence.md` says a matching STOP ACK proves a protocol
  outcome, not physical stopping distance.
- No supervisor, estop service or persistent safety latch exists (see
  [ADR 0006](0006-emergency-stop.md)); the stop path runs through the executor
  and orchestrator.

What is needed from the owner is a positive statement, not an absence:

- **"No — monitoring/operational safety only"**: then the supervisor is
  monitoring with extra steps, #125 can be closed or narrowed, and the README /
  SECURITY wording should explicitly say the system is not safety-related, so no
  one reads "SAFE_STOP" as a safety guarantee.
- **"Yes — failures require a defined response"**: then #125's latency budget,
  out-of-band stop, latch and black box (#129) become requirements, and the
  software latency must be measured against declared numbers.

Answering "no" honestly is explicitly acceptable in #120; what is not acceptable
is leaving the question implicit while names like `SAFE_STOP` and `ESTOP_LATCHED`
are used.

## Reading order / sequence

The reading-order table in #120 maps to these records: RFC 1→0002, 4→0005, 5→0006,
11→0012, 2→0003, 3→0004, 8→0009, 7→0008, 10→0011, 12→0013, 9→0010, 6→0007,
13→0014.

Status of the phases, as observed:

| Phase | Content | Observed status |
| --- | --- | --- |
| 0 | unblock merge process | Done: branch stack landed (ADR-0014); transport seam and node tests landed (ADR-0005); CI gates landed (ADR-0007) |
| 1 | make the bus honest | Core done (`aa2cecb`, `7b5f865`); bridge heartbeats / `NO_SESSION` refusal / `device_event` missing |
| 2 | make stopping a guarantee | Not started as specified; gated on Decision C |
| 3 | one vocabulary and one state machine | Partial: error-code partition (#122 alt) and gateway state table (#128 partial); child-Action machine and reason/origin not built |
| 4 | capability surface | Manifest shipped (ADR-0008); skill model not (ADR-0011); clock seam not (ADR-0004) |
| 5 | AI layer | One-shot adapters and strict contract exist; resident service/validator/eval not (ADR-0013) |
| 6 | operational maturity | CI mostly; black box/metrics not (ADR-0010); multi-device/motion model untouched |

## Open questions for the owner

1. Confirm that the implemented v2 session layout supersedes RFC #121's layout
   and close #121 on that basis.
2. Decision B: loopback forever, or exposed? Write the answer into README/SECURITY
   and this record.
3. Decision C: safety-related or monitoring-only? Write the answer into
   README/SECURITY and either fund #125 or close it.
