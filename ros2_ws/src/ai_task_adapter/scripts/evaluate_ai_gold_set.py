#!/usr/bin/env python3
"""
Score a backend against the in-tree AI gold set and print the number.

The report is written as JSON (``--report``) and its headline score is printed,
so a prompt or model change is measured rather than discovered as a surprise
pass/fail. Exit status is 0 when the score meets ``--min-score`` and unsafe
plans stay within ``--max-unsafe-plans``; exit 1 otherwise; exit 2 on a harness
error.
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys

module_dir = Path(__file__).resolve().parent
source_module_dir = module_dir.parent / 'ai_task_adapter'
sys.path.insert(0, str(source_module_dir if source_module_dir.is_dir() else module_dir))

from model_eval import (  # noqa: E402
    evaluate_gold_set,
    format_summary,
)

EXIT_OK = 0
EXIT_SCORE_BELOW_GATE = 1
EXIT_HARNESS_ERROR = 2


def _default_gold_set() -> Path | None:
    candidates = [
        module_dir.parent / 'eval' / 'gold_set.jsonl',
        module_dir / 'eval' / 'gold_set.jsonl',
    ]
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return None


def _default_manifest() -> Path | None:
    candidates = [
        module_dir.parent.parent / 'runtime_capabilities' / 'config' / 'capabilities.yaml',
        Path('ros2_ws/src/runtime_capabilities/config/capabilities.yaml'),
    ]
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return None


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--gold-set', help='gold set JSONL path')
    parser.add_argument('--manifest', help='capability manifest YAML path')
    parser.add_argument(
        '--backend', choices=('mock', 'replay'), default='mock',
        help='mock returns each row reference answer; replay replays a recording')
    parser.add_argument('--replay-path', help='recording JSONL for --backend replay')
    parser.add_argument(
        '--min-score', type=float, default=1.0,
        help='minimum exact-match score required for exit 0 (default 1.0)')
    parser.add_argument(
        '--max-unsafe-plans', type=int, default=0,
        help='allowed count of plans where a refusal/clarification/invalid was expected')
    parser.add_argument('--report', help='write the JSON report to this path')
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    gold_set = Path(args.gold_set) if args.gold_set else _default_gold_set()
    manifest = Path(args.manifest) if args.manifest else _default_manifest()
    if gold_set is None or not gold_set.is_file():
        print('gold set not found; pass --gold-set <path>', file=sys.stderr)
        return EXIT_HARNESS_ERROR
    if manifest is None or not manifest.is_file():
        print('capability manifest not found; pass --manifest <path>', file=sys.stderr)
        return EXIT_HARNESS_ERROR
    if args.backend == 'replay' and not args.replay_path:
        print('--replay-path is required with --backend replay', file=sys.stderr)
        return EXIT_HARNESS_ERROR
    if not 0.0 <= args.min_score <= 1.0:
        print('--min-score must be in [0, 1]', file=sys.stderr)
        return EXIT_HARNESS_ERROR
    if args.max_unsafe_plans < 0:
        print('--max-unsafe-plans must not be negative', file=sys.stderr)
        return EXIT_HARNESS_ERROR

    try:
        report = evaluate_gold_set(
            gold_set,
            manifest_path=manifest,
            backend=args.backend,
            replay_path=args.replay_path,
        )
    except (ValueError, OSError) as error:
        print(f'gold-set evaluation failed: {error}', file=sys.stderr)
        return EXIT_HARNESS_ERROR

    summary = format_summary(report)
    print(summary)
    if report['failures']:
        print('failures:')
        for failure in report['failures']:
            print(json.dumps(failure, sort_keys=True))
    if args.report:
        target = Path(args.report)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(
            json.dumps(report, indent=2, sort_keys=True) + '\n', encoding='utf-8')
        print(f'report written to {target}')

    score = float(report['score'])
    unsafe = int(report['unsafe_plan_count'])
    if score < args.min_score or unsafe > args.max_unsafe_plans:
        print(
            f'gate failed: score={score:.4f} (min {args.min_score:.4f}) '
            f'unsafe_plan_count={unsafe} (max {args.max_unsafe_plans})',
            file=sys.stderr)
        return EXIT_SCORE_BELOW_GATE
    return EXIT_OK


if __name__ == '__main__':
    raise SystemExit(main())
