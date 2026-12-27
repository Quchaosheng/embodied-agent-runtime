#!/usr/bin/env python3
"""
Thin client for the resident AI instruction service.

Used by scripts (and by operators) to send one instruction to a running
``ai_instruction_service_node.py`` and get back the outcome the one-shot adapter
would have reported as its exit code:

    submit_instruction_client.py --session-id kitchen "Go to dock_a."

``--reset --session-id kitchen`` clears that session's bounded context. The
client holds no conversation state itself; the resident node does.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import sys

module_dir = Path(__file__).resolve().parent
source_module_dir = module_dir.parent / 'ai_task_adapter'
sys.path.insert(0, str(source_module_dir if source_module_dir.is_dir() else module_dir))

from exit_codes import EXIT_OK, EXIT_REJECTED  # noqa: E402

import rclpy  # noqa: E402
from rclpy.node import Node  # noqa: E402
from robot_task_interfaces.srv import (  # noqa: E402
    ResetInstructionSession,
    SubmitInstruction,
)

EXIT_CLIENT_ERROR = 1
EXIT_USAGE = EXIT_REJECTED

OUTCOME_LABELS = {
    'plan': 'completed plan',
    'dry_run': 'validated plan (dry run)',
    'refused': 'model refused',
    'needs_clarification': 'model needs clarification',
    'rejected': 'rejected',
    'failed': 'execution failed',
}


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('instruction', nargs='*', help='natural-language instruction')
    parser.add_argument('--session-id', default='default', help='bounded session context id')
    parser.add_argument(
        '--reset', action='store_true', help='clear the session context and exit')
    parser.add_argument('--service-name', default='submit_instruction')
    parser.add_argument('--reset-service-name', default='reset_instruction_session')
    parser.add_argument(
        '--timeout-sec', type=float, default=45.0,
        help='service discovery and response timeout')
    return parser.parse_args(argv)


def _wait(node: Node, client, timeout_sec: float) -> bool:
    return client.wait_for_service(timeout_sec=timeout_sec)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    instruction = ' '.join(args.instruction).strip()
    if not args.reset and not instruction:
        print('an instruction is required unless --reset is given', file=sys.stderr)
        return EXIT_USAGE
    if not args.session_id.strip():
        print('--session-id must not be empty', file=sys.stderr)
        return EXIT_USAGE
    if args.timeout_sec <= 0:
        print('--timeout-sec must be positive', file=sys.stderr)
        return EXIT_USAGE

    rclpy.init()
    node = Node('ai_instruction_client')
    try:
        if args.reset:
            client = node.create_client(ResetInstructionSession, args.reset_service_name)
            if not _wait(node, client, args.timeout_sec):
                print(
                    f'reset service {args.reset_service_name!r} unavailable',
                    file=sys.stderr)
                return EXIT_CLIENT_ERROR
            request = ResetInstructionSession.Request()
            request.session_id = args.session_id
            future = client.call_async(request)
            rclpy.spin_until_future_complete(node, future, timeout_sec=args.timeout_sec)
            if not future.done() or future.result() is None:
                print('reset call did not return a response', file=sys.stderr)
                return EXIT_CLIENT_ERROR
            response = future.result()
            print(f'cleared={response.cleared} message={response.message}')
            return EXIT_OK if response.cleared else EXIT_REJECTED

        client = node.create_client(SubmitInstruction, args.service_name)
        if not _wait(node, client, args.timeout_sec):
            print(f'service {args.service_name!r} unavailable', file=sys.stderr)
            return EXIT_CLIENT_ERROR
        request = SubmitInstruction.Request()
        request.text = instruction
        request.session_id = args.session_id
        future = client.call_async(request)
        rclpy.spin_until_future_complete(node, future, timeout_sec=args.timeout_sec)
        if not future.done() or future.result() is None:
            print('instruction call did not return a response', file=sys.stderr)
            return EXIT_CLIENT_ERROR
        response = future.result()
        label = OUTCOME_LABELS.get(response.outcome, response.outcome)
        print(
            f'accepted={response.accepted} request_id={response.request_id} '
            f'outcome={response.outcome} ({label}) message={response.message}')
        if not response.accepted:
            return int(response.exit_code) or EXIT_REJECTED
        return int(response.exit_code)
    except KeyboardInterrupt:
        return EXIT_CLIENT_ERROR
    finally:
        node.destroy_node()
        if rclpy.ok():
            rclpy.shutdown()


if __name__ == '__main__':
    raise SystemExit(main())
