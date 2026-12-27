# ListCapabilities: The Manifest Is Readable by Clients

`022` put workflows, targets and device commands in one
`runtime_capabilities` manifest read by the gateway, orchestrator, executor and
bridge, but a client still could not ask what the runtime was enforcing. A
planner had to copy the YAML into a prompt by hand.

This adds the read-only view of that manifest; it does not change the manifest
schema.

## What was added

- **ROS 2 service** `~/list_capabilities` on `task_orchestrator` (so
  `/task_orchestrator/list_capabilities`), defined by the new
  `robot_task_interfaces/srv/ListCapabilities.srv`. It returns the workflow ids
  and `requires_ready`, target ids with their int32 arguments, command opcodes,
  names, closed argument sets (flattened with per-command counts), per-command
  and global duration bounds, and `max_steps`.
- **gRPC RPC** `RobotRuntime.ListCapabilities` in
  `runtime_gateway/proto/robot_runtime.proto`, with structured
  `CapabilityWorkflow`, `CapabilityTarget`, `CapabilityCommand` and
  `CapabilityLimits` messages. The gateway serves it from the same
  `capabilities_file` it already loads for admission.
- **CLI** `runtime_gateway_client list-capabilities`, printing one JSON line.

When no manifest was configured the entries return `available=false`, keep the
old built-in allowlist behaviour, and still list the built-in workflows
(`single_task`, `ready_then_task`) so a caller sees the effective set rather than
an empty one that would look like "nothing may run". When a file was configured,
a missing or empty manifest is still a startup error through
`Manifest::load()`.

## Measured

Run on 2026-12-27, ROS 2 Jazzy, x86_64:

| test binary | result |
| --- | --- |
| `build/runtime_gateway/test_grpc_validation` | 14 passed (2 new) |
| `build/task_orchestrator/test_list_capabilities` | 2 passed |
| `build/task_orchestrator/test_entry_validation` | 3 passed |
| `build/task_orchestrator/test_orchestrator_faults` | 6 passed |

The two new gateway cases pin the no-manifest reply and compare every field of
the RPC reply against `Manifest::load()` of the shipped
`runtime_capabilities/config/capabilities.yaml` — workflows and steps, targets
and arguments, commands and closed arguments, limits. The orchestrator cases do
the same over the ROS service and also pin the built-in fallback report. The
service is served from the node's loaded manifest, so a drift between the YAML
and either API fails these tests.

## Still open from #92

- **Adapters reading the manifest / generated prompt and schema** are being
  implemented on the separate `agent/ear-ai` branch (`capabilities.py` and the
  model adapter); that work is not in this branch and is not claimed here.
- The perception adapter's `workflow_ids`/`target_ids` parameters and the
  rule adapter's target list are unchanged here.
- There is no single test that starts gateway and orchestrator together and
  compares both live replies; each is compared to the loader from the same
  file. The manifest-less fallback remains deliberate (existing launch lines
  without `capabilities_file` keep working), so "missing manifest is always a
  startup error" is only true when a file is configured.
