# Embodied Agent Runtime

**English** | [简体中文](README.zh-CN.md)

[![ROS 2 CI](https://github.com/Quchaosheng/embodied-agent-runtime/actions/workflows/ros2-ci.yml/badge.svg)](https://github.com/Quchaosheng/embodied-agent-runtime/actions/workflows/ros2-ci.yml)
[![ROS 2](https://img.shields.io/badge/ROS%202-Jazzy%20(CI)%20%7C%20Humble%20(X5)-22314E?logo=ros)](https://docs.ros.org/)
[![Platforms](https://img.shields.io/badge/platform-x86__64%20%7C%20ARM64-4C8BF5)](#platform-status)
[![License](https://img.shields.io/badge/license-Apache--2.0-2EA44F)](LICENSE)

A ROS 2 task runtime with a fixed, reviewable execution path. It routes
controlled workflow requests through BehaviorTree.CPP orchestration, nested
ROS 2 Actions, SocketCAN device control, runtime diagnostics, and SQLite task
history.

The software path is implemented and tested. Native X5/ARM64 execution, a
physical USB camera, ArUco detection, and bidirectional SocketCAN bench traffic
have also been verified. Actuator motion and a hardware emergency-stop circuit
remain outside the demonstrated scope.

## Runtime Architecture

```mermaid
flowchart LR
    G["gRPC Gateway"] --> W["ExecuteWorkflow"]
    A["Rule or model text adapter"] --> W
    P["ArUco image / camera adapter"] --> W
    W --> B["Fixed BehaviorTree.CPP"]
    B --> T["ExecuteTask"]
    T --> V["Target validation + deadline"]
    V --> D["ExecuteDeviceCommand"]
    D --> R["Device Bridge"]
    R --> C["SocketCAN"]
    C --> E["Device or virtual device"]
    T --> X["TaskEvent"]
    X --> H["SQLite history"]
    R -. diagnostics .-> M["Runtime Monitor"]
    T -. diagnostics .-> M
```

Models and perception adapters cannot directly control a device. They can only
submit allowlisted workflows through `ExecuteWorkflow`; the executable control
flow remains fixed and reviewable.

This is an application-level boundary, not a substitute for ROS 2/DDS access
control or CAN bus authentication. Production deployment must isolate the ROS
domain, enable DDS Security where applicable, and treat a matching CAN ACK as a
protocol response rather than proof of physical actuator motion.

## Implemented Components

| Package | Responsibility |
| --- | --- |
| `robot_task_interfaces` | ROS 2 Actions, messages, and service contracts |
| `runtime_can` | Fixed classic-CAN protocol encoding, decoding, and validation |
| `virtual_can_device` | Software ECU used for normal, fault, delay, and dropped-ACK tests |
| `device_bridge` | SocketCAN command transport, ACK retry, STOP, cancellation, and diagnostics |
| `task_executor` | Target allowlist, deadline budgeting, `ExecuteDeviceCommand` child Action execution, and terminal `TaskEvent` publication |
| `runtime_monitor` | Aggregated readiness and degraded/error diagnostics |
| `runtime_history` | SQLite task persistence, lookup, and percentile statistics |
| `task_orchestrator` | Fixed BehaviorTree.CPP workflows and bounded `ExecuteTask` child cancellation |
| `runtime_gateway` | Loopback gRPC API, request identity, duplicate suppression, and `ExecuteWorkflow` Action bridge |
| `ai_task_adapter` | Rule-based text adapter plus an optional, default-disabled OpenAI-compatible model adapter, state-model plan validation with bounded re-planning, a resident instruction service with sessions, and an in-tree gold set |
| `perception_task_adapter` | Optional ArUco image, USB-camera or ROS `sensor_msgs/Image` trigger with calibrated marker pose, reachability gating, stale-frame refusal, and a gold-set-scored CI job |
| `runtime_bringup` | One launch description for the whole stack, with the shared database and stage-log paths |
| `runtime_capabilities` | One manifest of the workflows, targets and device commands the runtime may use |

### Action Layers and Task Events

The runtime uses three ROS 2 Action layers with separate responsibilities:

1. `ExecuteWorkflow` accepts an allowlisted workflow request and runs the fixed
   BehaviorTree.CPP orchestration.
2. `ExecuteTask` validates the target, applies the task-level deadline budget,
   and coordinates the device-command child Action.
3. `ExecuteDeviceCommand` owns SocketCAN command transport, ACK handling,
   retry, cancellation, and protocol STOP behavior.

`TaskEvent` is a terminal task-result message published by `task_executor`. It
records the task ID, target, Action terminal status, runtime outcome, error
code, message, event timestamp, and duration for history and statistics. It also
carries the correlation identity of the task: `request_id`, `workflow_id`, and
the ROS 2 `goal_id` of the accepted `ExecuteTask` goal, all empty when the caller
supplied none. Those fields are identifiers, not execution evidence, and the
event is not another command channel: it does not prove that a physical actuator
moved or stopped.

The cancellation and STOP evidence path is shown in
[`docs/cancel-stop-sequence.md`](docs/cancel-stop-sequence.md). A software
cancel is an intent; the runtime only records the device-side STOP response
after matching the STOP command ID. That protocol evidence still does not
prove physical motion or stopping distance.

## Verified Software Evidence

On 2026-07-29, this Windows host completed the isolated WSL2 build and test
flow in Ubuntu 24.04 with ROS 2 Jazzy for 11 packages. The checked-in test
sources currently define **283 GoogleTest cases and 134 pytest cases** (the
tree recorded on 2026-07-29 defined 119 and 18). These are functional
test-case counts, not a pass-count or a `colcon test-result` record
count. `scripts/count_test_cases.py` is the source of truth: it counts the
declarations and `--check` fails when this paragraph drifts from the tree. `colcon test-result` also includes test-runner and `ament_lint` records,
so its aggregate total must not be presented as the number of functional test
cases.

GitHub Actions also passed the Windows tooling checks and the Ubuntu
24.04/Jazzy build, test, ARM64-configuration, and conditional `vcan0` workflow.

The current 11-package tree also built natively on an X5 running Ubuntu
22.04/Humble. Its sequential ARM smoke completed without reported test
failures; this README does not treat the smoke run's aggregate records as a
functional test-case count. Humble smoke excludes only its distro
`uncrustify` 0.72 check, whose output differs from the canonical Jazzy
formatter enforced by CI. The X5 also rejected the model adapter in its
default-disabled mode, then validated a local fake endpoint plan as
`single_task/dock_a/1000 ms` and stopped at the deliberately offline
`ExecuteWorkflow` server without touching CAN.

On 2026-07-28, `/dev/video0` detected a physical `DICT_4X4_50` ID 10 marker in
30/30 sampled frames. Two CANable2 adapters also appeared as `can1` and `can2`;
`cansend`/`candump` captured one classic-CAN frame in each direction with zero
interface errors. This is a transceiver bench-link result, not actuator or
closed-loop robot evidence.

The industrial `vcan0` E2E script verifies these seven scenarios:

| Scenario | Verified result |
| --- | --- |
| `normal` | `COMPLETED/0` |
| `fault302` | `DEVICE_FAULT/302` |
| `cancel` | `CANCELED/0`, protocol STOP acknowledged |
| `drop_stop_ack` | `SAFE_STOP/204`, no STOP response received |
| `ack_timeout` | `SAFE_STOP/201`, protocol STOP acknowledged |
| `duplicate` | One Gateway dispatch, one workflow Goal, one task Goal, one history record |
| `stats` | Six samples, outcome counts `[2,1,2,1]`, matching gRPC/SQLite percentiles |

Run the same software E2E after building:

```bash
WORKSPACE="$PWD/ros2_ws" SETUP_VCAN=0 bash scripts/run_industrial_e2e.sh
```

`vcan0`, the virtual device, generated images, and Fake Action servers are test
substitutes. They are not physical-hardware evidence.

## Quick Start

### Windows With WSL2

From the repository root in Windows PowerShell:

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass `
  -File .\scripts\windows_wsl.ps1 -Mode Check

powershell.exe -NoProfile -ExecutionPolicy Bypass `
  -File .\scripts\windows_wsl.ps1 -Mode BuildTest
```

The default distribution is `Ubuntu-24.04`. The script checks an existing WSL2
environment, never invokes `sudo`, and keeps build artifacts in the WSL-native
`$HOME/.cache/embodied-agent-runtime-wsl` tree. Use `-DryRun` to inspect the
selected behavior without invoking WSL.

### Ubuntu 24.04 / ROS 2 Jazzy

Ubuntu 24.04 with ROS 2 Jazzy is the primary x86_64, WSL2, CI, and Docker
baseline. The X5 evidence below was collected separately on Ubuntu 22.04 with
ROS 2 Humble; it is not a claim that the X5 was validated on Jazzy, and the
two distributions must not be mixed in one environment.

CI builds and tests **Jazzy on Ubuntu 24.04 only**. Humble is a supported
*board* profile, exercised by the ARM64 smoke scripts on the target image, not a
CI job: nothing in this repository's CI compiles against Humble, so a Humble
regression would not be caught here.

This path assumes a working Ubuntu 24.04 installation with ROS 2 Jazzy and the
standard ROS development tools already installed. A fresh machine must first
install ROS 2 Jazzy, `colcon`, `rosdep`, a C/C++ toolchain, Python 3, Git,
SQLite development headers, OpenCV/ArUco dependencies, gRPC/Protobuf tooling,
BehaviorTree.CPP, and SocketCAN user-space tools as required by the package
manifests. Initialize `rosdep` once on a new system before resolving workspace
dependencies. Package names can differ between Jazzy and Humble; use the ROS 2
documentation for the selected distribution rather than mixing distributions.

The commands below are therefore a workspace build flow, not a complete
zero-to-running bootstrap for a blank Linux installation:

```bash
set +u
source /opt/ros/jazzy/setup.bash
set -u
cd ros2_ws
rosdep install --from-paths src --ignore-src --rosdistro jazzy -y
colcon build --cmake-args -DBUILD_TESTING=ON
colcon test --return-code-on-test-failure
colcon test-result --test-result-base build --verbose
```

### Docker software E2E

From a Linux host with Docker Engine and GNU Make, build and run the software
E2E from the repository root:

```bash
git clone https://github.com/Quchaosheng/embodied-agent-runtime.git
cd embodied-agent-runtime
make docker-build
make demo
```

`make image` is an alias for `make docker-build`. The image is based on
`ros:jazzy-ros-base`, resolves the checked-in package manifests with `rosdep`,
and builds `ros2_ws` with `colcon`. `make demo` runs the existing
`scripts/run_industrial_e2e.sh` inside Docker with host networking and
`--privileged`; these Linux-only permissions allow the script to create and use
`vcan0` (`SETUP_VCAN=1`). `make demo-local` is the container-side entry point
and should not be used as a substitute for the Docker wrapper.

This is a software/virtual-CAN E2E using `vcan0` and the repository's virtual
CAN device. A passing run is not evidence of an X5 real-device run, a camera,
physical CAN adapters, a real actuator, or hardware emergency-stop behavior.
Docker Desktop on Windows or macOS is not a supported host for this vcan demo;
use a Linux Docker host.

### Native ARM64

Do not reuse x86_64 build, install, or log directories on an ARM board.
The generic ARM64 example below is the Jazzy/Ubuntu 24.04 profile. The RK3568
example is the Humble/Ubuntu 22.04 profile; the X5 evidence below was also
collected separately with Humble. These are separate distribution/OS pairs.

```bash
RUNTIME_PLATFORM_PROFILE=generic-arm64 ROS_DISTRO=jazzy \
  bash scripts/check_arm64_environment.sh
bash scripts/build_on_arm64.sh
bash scripts/run_arm64_smoke.sh
```

For an RK3568 image based on Ubuntu 22.04, use the supported Humble pair:

```bash
RUNTIME_PLATFORM_PROFILE=rk3568 ROS_DISTRO=humble \
  bash scripts/check_arm64_environment.sh
RUNTIME_PLATFORM_PROFILE=rk3568 ROS_DISTRO=humble \
  bash scripts/build_on_arm64.sh
RUNTIME_PLATFORM_PROFILE=rk3568 ROS_DISTRO=humble \
  bash scripts/run_arm64_smoke.sh
```

The ARM scripts accept only Jazzy/Ubuntu 24.04 and Humble/Ubuntu 22.04 pairs.
ARM smoke runs package tests sequentially to avoid ROS discovery and resource
contention on small boards.

## Optional Workflow Inputs

### Text Input

`ai_task_adapter` maps controlled text patterns to allowlisted workflow goals.
The existing C++ node is a rule-based offline adapter. The optional
`ai_model_adapter_node.py` calls an OpenAI-compatible Chat Completions or
Responses endpoint and asks for one of three structured outcomes, generated
from the shared capability manifest when `capabilities_file` is configured:
a `plan` (one allowed `workflow_id`/`target_id`/`duration_ms`, or a bounded
`steps` sequence), a `refuse(reason)`, or a `needs_clarification(question,
options)`. Refusals and clarifications are first-class answers: they are
recorded with the model's stated reason, have their own exit codes (7 and 8),
and are not counted as plan failures in the metrics. Malformed or non-allowlisted
output remains a rejection. Plans are replayed over a small state model before
dispatch (`dry_run:=true` prints the validated plan and expected transitions
without dispatching). After a failed dispatch or a typed validation refusal, a
bounded number of re-plans (`max_replans`, default 1) is attempted with the
previous result, the fault code and the observed `DeviceState` in the prompt.
It is disabled by default and cannot emit a CAN frame or device command directly.

The resident alternative is `ai_instruction_service_node.py`, which serves
`submit_instruction` (`text`, `session_id` -> accepted, handle, outcome, exit
code) and `reset_instruction_session`. Each session keeps a bounded history of
completed turns that is passed to the model with the next instruction, and
every model call, validation, result and failure is recorded with both session
id and request id. `submit_instruction_client.py` is the thin CLI client for
scripts; the one-shot `ai_model_adapter_node.py` entry point remains available.
Model calls are still bounded to one instruction at a time and go through the
same parser, validator and `ExecuteWorkflow` boundary.

```bash
ros2 run ai_task_adapter ai_instruction_service_node.py --ros-args \
  --params-file "$(ros2 pkg prefix ai_task_adapter)/share/ai_task_adapter/config/ai_instruction_service.yaml" \
  -p mode:=openai_compatible
# from another shell; the resident node keeps the session context:
ros2 run ai_task_adapter submit_instruction_client.py --session-id kitchen 'Go to dock_a.'
ros2 run ai_task_adapter submit_instruction_client.py --session-id kitchen --reset
```

A plan that validates as a sequence with more than one step is still refused at
dispatch: `ExecuteWorkflow` accepts one workflow per goal, so multi-step
execution is tracked separately (#103). The validator and dry run cover the
sequence bound and state replay already.

For a keyed endpoint, set the key only in the environment and use the installed
configuration. Keyed requests require HTTPS:

```bash
export OPENAI_API_KEY='replace-me'
ros2 run ai_task_adapter ai_model_adapter_node.py --ros-args \
  --params-file "$(ros2 pkg prefix ai_task_adapter)/share/ai_task_adapter/config/ai_model_adapter.yaml" \
  -p mode:=openai_compatible \
  -p request:='Go to dock_a.'
```

For a local Ollama-compatible `/v1/chat/completions` endpoint, set
`model_endpoint` to `http://127.0.0.1:11434/v1/chat/completions`, select an
installed local model, and set `api_key_env` to an empty string. The endpoint
has a timeout, redirects are rejected, responses are capped at one MiB, and any
request is limited to 4096 characters and 256 output tokens. Any extra field or
non-allowlisted value fails closed before ROS Action submission. Goal responses
and Action results also have bounded waits; a result timeout requests
cancellation and exits as a failure.

For `/v1/responses`, set `api_style:=responses` and a matching
`model_endpoint`; its request uses `instructions` and `input`, while the same
allowlist and timeout checks apply. CI uses local fake endpoints for both API
styles. A configured live Responses-compatible provider was exercised on X5;
that proves integration of this bounded path, not model quality, availability,
or actuator motion.

CI exercises the HTTP protocol and contract cases with local fake endpoints.
The installed configuration keeps the model path in `disabled` mode by default;
when explicitly enabled, the documented runtime backend is
`openai_compatible`. With `require_device_state:=true` (the default) a plan is
refused until a fresh `DeviceState` arrives on `device_state`, because the
preconditions cannot be verified without one; setting it false is an explicit
offline opt-out and the dry run reports `assumed_initial_state`.

The in-tree gold set (`eval/gold_set.jsonl`) pairs instructions with reference
plans, refusals, clarifications and rejections, with the reason for each label,
and includes required prompt-injection cases. `evaluate_ai_gold_set.py` scores a
backend against it and prints `exact_match`, the overall score and per-category
scores. CI runs it in the `ai-gold-set` job against the mock backend (fixture
answers), so the parser, validator and scorer cannot rot without a live model;
this measures the harness, not model quality. The replay backend can also score
recorded answers, but malformed outputs are never stored as raw text and remain
mock-only. Automated runs under the default test runner cover a recorded X5
image and generated marker images; no live camera or model was exercised in
this change.

The model boundary is fail-closed only at workflow admission: malformed,
timed-out, extra-field, or non-allowlisted model output is rejected before a new
`ExecuteWorkflow` goal is submitted. This does not cancel a previously accepted
goal, enforce ROS 2/DDS authorization, authenticate CAN traffic, or guarantee a
physical stop. Those remain responsibilities of the Action cancellation path,
deployment security, device protocol, and hardware safety system.

### ArUco Input

`perception_task_adapter` detects `DICT_4X4_50` markers from a ROS
`sensor_msgs/Image` topic, a single image file, or a USB camera and submits
through `ExecuteWorkflow`. In topic mode (`input_mode:=topic`) it also
subscribes to `sensor_msgs/CameraInfo` (`camera_info_topic`) to estimate each
marker's pose: distance, yaw and tilt from the marker face. A visible marker
outside the configured reachability envelope (`min_marker_distance_m`,
`max_marker_distance_m`, `max_marker_tilt_deg`) is logged and ignored, so
"detected" no longer implies "acted on"; the pose is attached to the trigger
event, logged, and exposed through `last_trigger_pose()`. Frames use the image
header timestamp for both freshness and request identity: an image whose stamp
is missing, older than `max_image_age_ms`, or in the future is refused instead
of advancing the confirmation streak. Set `require_calibration:=true` in topic
mode to refuse frames until CameraInfo has supplied a valid pinhole calibration;
the image-file and V4L2 sources remain calibration-less fallbacks behind the same
frame-processing path. `ExecuteWorkflow` still carries a target and duration,
not a pose: carrying the pose into a richer plan needs the plan/interface work
tracked separately.

This is a marker-based image adapter, not a vision-language model (VLM)
integration. No VLM capability is claimed.

| Marker ID | Workflow | Target |
| --- | --- | --- |
| `10` | `single_task` | `dock_a` |
| `20` | `ready_then_task` | `home` |

Camera and topic modes require three consecutive matching frames, suppress
duplicate submissions, rearm after five empty frames, and reject frames
containing multiple mapped markers. CI perception tests use generated images
and the checked-in X5 recorded still; the physical
X5/UVC evidence is documented below.

## Platform Status

| Environment | Current status | Evidence |
| --- | --- | --- |
| Windows + WSL2, x86_64 | Software verified | Isolated Ubuntu 24.04/Jazzy build; 283 GoogleTest cases plus 134 pytest cases defined in the checked-in test sources |
| Ubuntu 24.04 + Jazzy, x86_64 | CI verified | Build, tests, configuration checks, conditional `vcan0` E2E |
| Generic ARM64 Linux | Profile and scripts prepared; board-specific execution not claimed | `generic-arm64` Jazzy/Ubuntu 24.04 configuration |
| RK3568 | CPU-only ARM64 profile, native run pending | No vendor NPU/GPIO/camera claims |
| X5 | Native runtime and physical I/O bench verified | Ubuntu 22.04/Humble build, sequential ARM smoke with no reported test failures, bounded fake-model check, UVC ArUco, and dual-CANable traffic |
| 32-bit ARM | Unsupported | The runtime targets 64-bit Linux |

Board-specific BPU/NPU runtimes, cameras, GPIO, and physical CAN adapters stay
behind the existing input and device boundaries.

## Hardware Demo

> **Status:** X5 native runtime, physical UVC/ArUco input, and a two-adapter
> SocketCAN bench link are verified. No actuator or hardware emergency-stop is
> claimed.

[![X5 UVC camera detecting a physical ArUco ID 10 marker](docs/assets/x5-aruco-live-demo.jpg)](docs/assets/x5-aruco-live-demo.mp4)

The [six-second cropped X5 demo](docs/assets/x5-aruco-live-demo.mp4) contains
only the printed marker and status panel. It shows three-frame confirmation and
the `single_task`/`dock_a` mapping. The workflow Action server was deliberately
offline during recording, so the clip also proves that no workflow CAN frame or
motion command was emitted.

The separate dual-CANable bench check used `cansend` and `candump` on physical
`can1`/`can2` interfaces in both directions. It validates Linux SocketCAN and
wiring, but not motor behavior.

## Evidence Boundary

| Demonstrated | Not yet demonstrated |
| --- | --- |
| Fixed workflow orchestration and nested ROS 2 Actions | Dynamic model-generated control flow |
| Strict OpenAI-compatible contract and one bounded live-provider integration | Live-provider quality, availability, or prompt accuracy |
| Physical X5 UVC capture and stable ArUco ID 10 detection | Camera calibration, adverse-lighting coverage, or model accuracy |
| Gold-set exact-match scoring of the parser/validator harness on fixture answers | Real-model score, refusal calibration, or prompt-injection robustness of a live model |
| Marker pose estimation on synthetic known poses and an X5 recorded still with assumed intrinsics | Calibrated hardware pose accuracy or pose-driven plan selection |
| Physical two-adapter SocketCAN traffic plus `vcan0` protocol tests | Actuator behavior or robot closed-loop control |
| Software `SAFE_STOP` outcomes and persisted task evidence | Hardware emergency stop or measured stopping distance |
| Separate x86_64 Jazzy and native X5/Humble software runs | Native RK3568 execution and vendor accelerators |

The loopback Gateway also does not yet provide TLS, authentication, high
availability, or measured production-throughput evidence.

## License

Licensed under the [Apache License 2.0](LICENSE). Third-party attribution is in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
