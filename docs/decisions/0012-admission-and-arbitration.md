# ADR 0012: Admission with a source, a budget and an arbitration rule

- **Issue:** #131 (relates to #95, #105, #83/#97)
- **Status:** **Open — not implemented.** The durable request-identity ledger
  exists at the gateway (and entry checks are spread over four entry points);
  `Source`, principals, authorisation, a priority queue/preemption rule and
  backpressure metrics do **not** exist.
- **Recorded:** 2026-12-27 against `main` `c392ef0`
- **Related:** ADR-0001 (Decision B), ADR-0003 (vocabulary), ADR-0008 (manifest),
  ADR-0011 (risk levels)

## What exists

**Identity / deduplication at the gateway**

- `DurableIdempotency` (`runtime_gateway/include/runtime_gateway/durable_idempotency.hpp`,
  PRs #27/#28, `013`, `018`) claims `request_id` before dispatch, returns
  `PROCEED` / `REPLAY` / `CONFLICT` / `UNCERTAIN` / `UNAVAILABLE`, persists a
  payload fingerprint and terminal result, and survives restart and in-memory
  eviction. Retention runs on a timer; capacity counts the unexpired window.
- A crash between admission and dispatch leaves `UNCERTAIN`, resolved explicitly
  via `ResolveUncertain` rather than redispatched.
- `RequestState` / `RequestRegistry` (`fdb578d`, ADR-0009) is the in-memory fast
  path; `error_layer` distinguishes rejection sources (ADR-0003).

**Validation scattered across entry points**

- Gateway validates required fields, workflow allowlist, timeout bounds and
  ready state; `SubmitWorkflowRequest` has `request_id`, `workflow_id`,
  `task_id`, `target_id`, `timeout_ms` — no `source`, `principal` or absolute
  deadline.
- Orchestrator refuses reused `task_id` at `ExecuteWorkflow` when a database is
  configured (`021`, `test_entry_validation`); empty `database_path` skips the
  check with a warning.
- Executor validates target/opcode/duration against the manifest and readiness.
- Bridge validates opcode/argument/timeout when a manifest is loaded.
- The four paths converge at `ExecuteWorkflow` for allowlist/readiness/reused
  identity, but there is no single ordered admission function and no single audit
  row produced by one owner.

**Not present**

- No `Source` enum or `principal` anywhere in proto/Actions/code; every request
  is anonymous. No transport-derived identity (mTLS/token/ROS node allowlist).
- No priority classes (`ESTOP > OPERATOR > AI > PERCEPTION`), no queue, no
  preemption, no `PREEMPTED` reason, no queue-age timeout — requests are
  accepted or rejected; nothing waits.
- No backpressure metrics (queue depth, wait histogram, preemption count,
  `admission_rejected_total{reason}`); `RuntimeStats.rejected_count` counts
  rejected requests but there is no queue.
- No single-writer admission ledger owned by an admission component; the gateway
  writes the idempotency ledger into the shared SQLite store while
  `runtime_history` records `task_runs`. The RFC's "restart the gateway does not
  lose dedup" is already true for gRPC callers; cross-entry dedup (gRPC vs ROS
  request identity) is **not** unified: ROS adapters are checked at the
  orchestrator by `task_id`, not by a shared request ledger.
- The only thing called "admission" besides the gateway ledger is the AI model
  adapter's local `ModelAdmission` (duplicate/stale/future/failure-storm gating
  in `model_runtime.py`), which is unrelated to runtime admission.

## What the RFC asks for

```
admit(request) ->
  identity -> authorisation -> parameter -> deadline -> capacity -> arbitration
  -> ADMITTED(handle) | QUEUED(position) | REJECTED(reason)
```

with `Source` derived from transport credentials (never a client field),
priority classes and the rule: queue if active class ≥ own class; preempt only a
lower class with `preempt: true`; no same-class preemption; bounded queue age;
one writer for durable admission state; measured backpressure.

## Why it is blocked

- **Decision B (ADR-0001) decides whether this is mostly unnecessary.** If the
  runtime is loopback-only forever, "source identity" reduces to trusted local
  configuration and a token/mTLS design is overkill; if exposed, source
  authentication, mTLS and rate limits become mandatory. The RFC's `Source` field
  cannot be a client-supplied value, so the transport decision must come first.
- **Queue/arbitration only matters with multiple concurrent sources.** Today
  entries are one-shot adapters plus a gateway; there is no operator UI or
  perception stream sending concurrently. Priority classes without distinct
  principals would be cosmetic.
- **Risk-based authorisation depends on ADR-0011** (`restricted` refused for
  AI/perception) and on a confirmed manifest; **reason vocabulary** (`PREEMPTED`)
  depends on ADR-0003.
- **Single-writer durable state** would change who owns SQLite writes; that is an
  architectural change across gateway/history, not a small patch.

## Tests the RFC lists (none exist)

Same `request_id` through gRPC and ROS deduplicated; spoofed `SOURCE=OPERATOR`
without token ranks `UNKNOWN`; AI queues behind operator and is not preempted;
operator preempts AI and the AI history row says `PREEMPTED` with the preempting
id; queue-age timeout rejects rather than drops; restart preserves dedup (this
last one is true for the gateway ledger and tested in `test_durable_idempotency`,
11 cases — but not across entry points).

## Decision needed

1. Decision B, first. Loopback forever => write down the reduced scope for
   "source"; exposed => design credentials/mTLS/rate limiting before any `Source`
   field.
2. Is a priority queue wanted at all? If yes, define classes, preemption policy,
   queue bound and age timeout; if no, close #131/#105 as not applicable.
3. Should the identity ledger become the single admission authority across gRPC
   and ROS entries, or stay a gateway-specific optimisation plus per-entry checks?
4. If admission is built, where does the audit row live and who is the single
   writer?
