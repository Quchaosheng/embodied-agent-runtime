# ADR 0007: The CI this project actually needs — gates, budget and seeds

- **Issue:** #126 (relates to #89, #91)
- **Status:** **Mostly implemented.** Sanitizer matrix, mandatory vcan E2E,
  repeat runs and evidence upload are on `main`. The seed convention
  (`EAR_SEED`), nightly/random-seed runs, the fast/sanitize/integrated/platform
  split and `--gtest_repeat=20` are **not** implemented.
- **Recorded:** 2026-12-27 against `main` `c392ef0`
- **Related:** ADR-0005 (fault injection), ADR-0014 (branch landing)

## What landed (`eb71a3a`, PR #134, plus later CI fixes)

`.github/workflows/ros2-ci.yml` currently has three jobs, all on `push` and
`pull_request`:

1. **`sanitizers`** — matrix `[address, thread]`; builds the packages with
   `-fsanitize=<sanitizer>` (RelWithDebInfo) and runs four concurrency-sensitive
   suites (`runtime_can/test_can_link`, `device_bridge/test_device_bridge_node`,
   `task_executor/test_executor_safety`,
   `task_orchestrator/test_orchestrator_faults`) with `--gtest_repeat=2`.
   TSan runs under `setarch -R` because of the runner's ASLR layout; a single
   Fast DDS suppression lives in `scripts/tsan_suppressions.txt`.
2. **`windows-tools`** — PowerShell syntax and `scripts/test_windows_wsl.ps1`.
3. **`build-test`** — doc/boundary checks (`check_docs.py`), test-case count check
   (`count_test_cases.py --check`), shell syntax, ARM64 configuration test,
   thirteen-package build + `colcon test`, then the industrial `vcan0` E2E
   (now failing rather than skipping if `vcan` cannot be created), uploading
   `/tmp/runtime-industrial-evidence` as an artifact; then
   `--gtest_repeat=5` on three safety suites.

Also landed: APT source pinning (`a72762d`, `ceee8e9`) so setup-ros does not call
the rate-limited GitHub API; E2E failure diagnostics (`384543d`, `758f486`;
line-buffered logs, exec through `stdbuf`, evidence paths); sanitizer build
includes `runtime_capabilities` (`40818ff`).

The RFC's "platform" item is answered by **dropping the Humble CI claim**, not by
adding a nightly Humble job: README now states CI builds Jazzy/Ubuntu 24.04 only
and Humble is a board profile exercised by ARM64 smoke scripts on the target
image (`README.md:171-173`; commit `eb71a3a` message).

## Gaps against the RFC

| RFC #126 item | State |
| --- | --- |
| `fast` job (doc+count, build+colcon test, deterministic node tests) | Present inside `build-test`; not a separately named fast job |
| `sanitize` job (TSan + ASan+UBSan; PRs touching `ros2_ws/src`, nightly) | Matrix is `address` + `thread`; **ASan only, UBSan is not enabled**. Runs on every push/PR, not path-filtered or nightly |
| `integrated` job (merge queue + nightly; fail without vcan; repeat=20) | vcan E2E lives in `build-test`; repeat is `5` (3 suites), not `20`; no merge-queue/nightly triggers |
| `platform` nightly (Humble build + test or drop the claim) | Claim dropped and documented; no job |
| Deterministic node tests from fake + clock | Fake-based node tests exist (ADR-0005); clock seam (#123) does not, so timing tests still use real time |
| TSan only on node suites, not all cases | Matches: four suites only |
| vcan step must fail and say how to fix | Matches: `modprobe vcan`, `ip link add`, fail on error; evidence uploaded |
| Flake is a tracked artifact (seed + log) | E2E evidence artifact exists; repeat runs do not upload logs/seeds |
| `EAR_SEED` convention (fixed default in CI, 100 random seeds nightly, printed per test) | **Absent** — no `EAR_SEED` anywhere; no seeded fault injector yet (ADR-0005) |
| Late-acceptance test derived wait or clock seam | Partially: test was hardened/repeated, but still wall-clock based |

## Local verification note

The workflow itself was not executed here (no GitHub Actions runner). Running the
same `colcon test` locally exposed host limitations, not product failures:

- `colcon test` for the nine locally buildable packages produced 399 test records
  with 7 errors/7 failures; every failure traced to the sandbox: `ament_flake8`
  multiprocessing semaphores (`PermissionError`), `~/.ros/log` not writable, and
  a user-site `pytest` 9.x vs ROS `launch_testing` plugin mismatch.
- Re-running the affected gtest binaries with `ROS_LOG_DIR` inside the workspace
  gave `device_bridge/test_device_bridge_node` **8/8 passed** and
  `task_executor/test_executor_safety` **22/22 passed**.
- `ai_task_adapter` Python tests (system Python with ROS overlay sourced):
  **26 passed, 9 subtests passed**.
- `robot_task_interfaces/test_error_code` 5, `runtime_can/test_protocol` 10,
  `test_in_memory_transport` 6, `test_can_link` 10,
  `runtime_capabilities/test_manifest` 6, `virtual_can_device/test_command_cache`
  6, `test_device_modes` 3, `runtime_history/test_stage_event_log` 4,
  `test_recorder` 5, `test_store` 27, `task_executor/test_target_validator` 6,
  `test_diagnostic_state` 7, `device_bridge/test_command_policy` 11 and
  `test_diagnostic_state` 10 all passed.
- `runtime_gateway`, `task_orchestrator` and `runtime_bringup` were **not built**
  here: this host lacks `libgrpc++-dev`/`protoc` and BehaviorTree.CPP, so their
  tests (including `test_request_state`, `test_durable_idempotency`) were not run.
- `python3 scripts/check_docs.py` and `count_test_cases.py --check`
  (`gtest=257 pytest=70`) pass.

## Decision needed

1. Adopt `EAR_SEED` together with a seeded `InMemoryTransport` (ADR-0005), or drop
   the seed convention from #126. A seed with no consumer would be dead wiring.
2. Decide whether to add UBSan (one extra sanitizer flag or a third matrix entry),
   run sanitizers only on `ros2_ws/src` changes / nightly, and whether to split
   `build-test` into `fast` + `integrated` with a nightly trigger.
3. Decide whether `--gtest_repeat=20` is worth its wall-time cost; current value
   is 5 on three suites, 2 under sanitizers.
4. Should repeat-run logs/failure seeds be uploaded as artifacts like E2E
   evidence?
