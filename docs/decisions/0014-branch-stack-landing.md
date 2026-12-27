# ADR 0014: Landing the eight-branch stack, and the duplicates to drop

- **Issue:** #133 (relates to #91, #94)
- **Status:** **Executed.** The eight branches landed on `main`; the duplicate
  branch is gone; old remote branches are deleted. Branch-hygiene follow-ups: a
  PR template was added in this batch; the combined-merge CI check for stacked
  PRs is not implemented.
- **Recorded:** 2026-12-27 against `main` `c392ef0`
- **Related:** ADR-0005 (transport prerequisite), ADR-0007 (CI)

## What was planned

#133 proposed an order for eight PRs (history-late-join → bridge clean shutdown →
bridge stop-id → cancel-poll default → reset-fault → workflow-entry-validation →
capability-manifest → bringup-launch), the rule "merge only after the previous
step's tests run on the merged tree", deletion of the duplicate
`perf/store-read-only-stats`, and rebasing `feat/capability-manifest` to drop
rewritten copies of other branches.

## What happened on `main`

All eight changes are merged:

| Branch / change | Merge evidence |
| --- | --- |
| `fix/history-late-join-task-events` | `7060229` Merge PR from … |
| `fix/bridge-clean-shutdown` | `635de60` |
| `perf/bridge-cancel-poll-default` (`017`) | `6b93ce7` |
| `fix/bridge-stop-id-after-restart` | `191e744` |
| `feat/workflow-entry-validation` (`021`) | `4fcae45` |
| `fix/reset-fault-entry-points` (`020`) | `a60415b` |
| `feat/bringup-launch` (`019`) | `a4dd450` |
| `feat/capability-manifest` (`022`) | `a319389` (PR #119), commit `0deb0aa` |

Notes on the ordering actually observed:

- `perf/bridge-cancel-poll-default` and `fix/bridge-stop-id-after-restart` were
  merged before clean shutdown; all three touch the bridge and were resolved in
  the merged tree.
- `fix/reset-fault-entry-points` was retargeted/merged after
  `feat/workflow-entry-validation`, as #133 suggested.
- `feat/bringup-launch` landed before `feat/capability-manifest`; the manifest
  landed as a single commit `0deb0aa` (the rewritten duplicate commits were
  dropped, which is what #133 asked for). History `022` records the result.
- `feat/workflow-entry-validation` also carried the read-only stats connection
  (`018`), so the duplicate `perf/store-read-only-stats` branch was correctly not
  merged.
- Local and remote branch list: only `main` exists on `origin`; the old feature
  branches have been deleted. The worktree also has the active agent branches,
  which are not the old stack.

The prerequisite from #133 §3 (node-level tests runnable without vcan, #94) was
delivered by `7b5f865` (`InMemoryTransport` + injected transport + bridge node
tests; ADR-0005).

The test-on-merged-tree rule is visible in CI and history: post-merge fixes and
re-runs (`0d07577` PR #134, `ed11a0a`, `3419fc0`, `a72762d`, `ceee8e9`) show the
merged tree, not individual branches, being tested. This record cannot verify
GitHub-side ordering beyond the commit graph.

## Remaining hygiene items

1. **PR template** — #133 §5 asks for "a PR template line stating which tests were
   run on the merged tree". `.github/pull_request_template.md` is added in this
   batch with that line plus issue reference and seed/evidence fields.
2. **Combined-merge CI check** — #133 proposes failing when open PRs sharing
   commit patch-ids conflict as a set. This needs a GitHub API caller with
   permission to list open PRs and perform mergeability checks; the repository's
   current CI has no such job or token usage. It remains open; a local script
   checking patch-id overlap could be a first step, but it cannot know remote
   mergeability without API access.
3. **Branch cleanup** — verified remote `main`-only at recording time; ongoing
   practice (delete after merge, one concern per branch) is process, not code.

## Decision needed

1. Adopt the PR template as the standard (edit wording if needed).
2. Decide whether to fund the combined-merge CI check; it is low value once no
   large stack is pending, high value if stacked PRs continue.
3. Close #133 once the template lands; the landing itself is done.
