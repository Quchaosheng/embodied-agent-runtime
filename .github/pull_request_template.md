## What changed

<!-- One or two sentences. Link the issue: Closes #NNN -->

## Failure or safety case considered

<!-- What can go wrong, and what does the change do about it? -->

## Tests run on the merged tree

<!-- Required by docs/decisions/0014-branch-stack-landing.md: state the branch/commit
     the tests actually ran on, not just that the PR was green when opened. -->

- [ ] Targeted tests:
- [ ] Full `colcon test` / `make test` (if feasible):
- [ ] Sanitizer or repeat run (when touching concurrency/cancel/shutdown paths):

## Evidence boundary

<!-- For hardware, CAN, camera, actuator or stop claims: say what was simulated or
     virtual and what was not. Do not claim physical motion or stopping distance. -->

- [ ] No new hardware/simulation claim, or the claim is limited to what is listed above.

## Flaky or randomized tests

<!-- If this adds or fixes a randomized/timing test: print the seed and make it
     reproducible with `EAR_SEED=<n>` once that convention exists (#126). -->
