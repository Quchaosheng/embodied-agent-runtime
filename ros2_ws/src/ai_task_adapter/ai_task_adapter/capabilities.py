"""
Read the shared capability manifest for the model adapter.

The manifest is the one place the runtime declares which workflows and targets
exist and what the duration and step bounds are. The model adapter used to take
its own copies of those lists as ROS parameters, so the JSON schema offered to
the model and the allowlist the runtime enforces could drift apart. When a
manifest path is configured this module is the source of both.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from pathlib import Path


class CapabilityManifestError(ValueError):
    """Raised when the capability manifest cannot be trusted as an allowlist."""


@dataclass(frozen=True)
class CapabilityManifest:
    workflows: tuple[str, ...]
    targets: tuple[str, ...]
    max_duration_ms: int
    max_steps: int
    requires_ready: dict[str, bool] = field(default_factory=dict)
    target_arguments: dict[str, int] = field(default_factory=dict)


def _positive_int(value: object, what: str) -> int:
    if isinstance(value, bool) or not isinstance(value, int) or value <= 0:
        raise CapabilityManifestError(f'{what} must be a positive integer')
    return value


def load_capability_manifest(path: str | Path) -> CapabilityManifest:
    """Load and validate the subset of ``capabilities.yaml`` the AI layer needs."""
    source = Path(path)
    try:
        import yaml
    except ImportError as error:  # pragma: no cover - PyYAML is a declared dependency
        raise CapabilityManifestError(
            'PyYAML is required to read the capability manifest') from error
    try:
        root = yaml.safe_load(source.read_text(encoding='utf-8'))
    except (OSError, yaml.YAMLError) as error:
        raise CapabilityManifestError(
            f'cannot read capability manifest {source}: {error}') from error
    if not isinstance(root, dict):
        raise CapabilityManifestError('capability manifest must be a mapping')
    if root.get('version') != 1:
        raise CapabilityManifestError('unsupported or missing manifest version (expected 1)')

    workflows_node = root.get('workflows')
    if not isinstance(workflows_node, dict) or not workflows_node:
        raise CapabilityManifestError('manifest workflows must be a non-empty mapping')
    workflows = tuple(str(name) for name in workflows_node)
    if any(not name for name in workflows):
        raise CapabilityManifestError('manifest contains an empty workflow id')
    requires_ready: dict[str, bool] = {}
    for name, body in workflows_node.items():
        entry = body if isinstance(body, dict) else {}
        value = entry.get('requires_ready', True)
        if not isinstance(value, bool):
            raise CapabilityManifestError(f'workflow {name} requires_ready must be a boolean')
        requires_ready[str(name)] = value

    targets_node = root.get('targets')
    if not isinstance(targets_node, dict) or not targets_node:
        raise CapabilityManifestError('manifest targets must be a non-empty mapping')
    targets = tuple(str(name) for name in targets_node)
    if any(not name for name in targets):
        raise CapabilityManifestError('manifest contains an empty target id')
    target_arguments: dict[str, int] = {}
    for name, body in targets_node.items():
        argument = body.get('argument') if isinstance(body, dict) else None
        if isinstance(argument, bool) or not isinstance(argument, int):
            raise CapabilityManifestError(f'target {name} must declare an integer argument')
        target_arguments[str(name)] = argument

    limits = root.get('limits')
    if not isinstance(limits, dict):
        raise CapabilityManifestError('manifest limits must be a mapping')
    max_duration_ms = _positive_int(limits.get('max_duration_ms'), 'limits.max_duration_ms')
    max_steps = _positive_int(limits.get('max_steps'), 'limits.max_steps')
    return CapabilityManifest(
        workflows,
        targets,
        max_duration_ms,
        max_steps,
        requires_ready=requires_ready,
        target_arguments=target_arguments,
    )
