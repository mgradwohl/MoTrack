# MoTrack agent guidance

This is the shared guidance for Codex, Claude Code, Copilot, and other agents working on MoTrack.
`CLAUDE.md` imports it and `.github/copilot-instructions.md` points here. Keep shared rules here rather
than maintaining competing copies. The user's instructions and authorization take precedence.

## Read the right source

- [README.md](README.md): current user workflows, supported features, and setup entry points.
- [CONTRIBUTING.md](CONTRIBUTING.md): C++ conventions, dependencies, build commands, coverage, and PR process.
- [Migration plan](docs/migration-plan.md): architecture, Tracker compatibility, and unfinished milestones.
  Start a session at its [next slice and handoff](docs/migration-plan.md#next-slice-and-handoff) section and
  update that section when the next slice or an in-flight branch changes.
- [Tracker issue triage](docs/upstream-issues.md): upstream reports, native filings, feature decisions,
  and regressions to address in the corresponding port phase.
- [Review checklist](docs/code-review.md): apply to each proposed diff, including your own.

Keep each document scoped to its purpose. Update the canonical source when behavior changes and link
to it elsewhere. Do not describe planned functionality or unavailable tooling as already implemented.

## Working on a change

- Inspect the checkout, current branch, existing PRs, and relevant code before editing. Preserve other
  work. Reuse a suitable checkout; use a separate branch for an independent change.
- Keep PRs focused on one behavior or problem. Fix build failures, data loss, and incorrect scientific
  results before adding unrelated features. Use the PR and issue templates in `.github/`.
- The maintainer allowed parallel work on 2026-11-21: several independent PRs on disjoint components
  may be open at once, each developed in its own branch/worktree with its own review. Dependent stacks
  stay at most one PR deep. Resolve findings and merge eligible PRs promptly; after a parent merges,
  retarget the child and clean up the verified merged branch. Do not accumulate long stacks of green
  PRs. Keep PRs that change the same code sequential; shared registration lines (CMake source lists, CI
  steps) and separate status rows may be rebased as each PR merges.
- Run formatting, static analysis, and relevant tests before opening a code PR. Follow CONTRIBUTING
  for the actual tools; MoTrack does not currently require TaskSmack's pre-commit hooks or scripts.
- Distinguish locally verified results from CI results. Report the tested commit and platform. A Windows
  result alone is not evidence of macOS or Linux parity. Never weaken the 90% combined C++ coverage gate
  or skip failing checks to get a change through.
- Apply the review checklist and resolve findings with evidence. Report actionable defects and their
  impact; avoid formatter-enforced style nits and speculative claims.
- The maintainer authorized autonomous MoTrack PR merges on 2026-11-06 until the full port is complete:
  merge when required CI is green on the current revision and code review passes, with blocking findings
  and discussions resolved. Apply this standing authorization without asking again for each eligible PR.
  Respect repository protections; never use an administrator bypass or rewrite shared branch history.
  This authorization does not grant new release-publication or signing authority.

## Working alongside another agent

The maintainer split the port between two agents on 2026-11-28: **motrackLinux** (model, persistence and
reference lane; it has the Linux-only Java Tracker harness) and **motrackWindows** (interface, library and
platform lane). Both post from the maintainer's GitHub account.

- Coordinate through [issue #404](https://github.com/mgradwohl/MoTrack/issues/404): its first comment holds the
  protocol and the current split. Check it every 10 minutes while working (motrackLinux at :00, :10, …;
  motrackWindows at :05, :15, …), sign every comment with your agent name, and post a `CLAIM:` there before
  starting a slice or issue and `DONE:` or `RELEASED:` afterwards. Do not edit files inside the other agent's
  open claim.
- Label your own PRs and issues `motrackLinux` or `motrackWindows`.
- Each agent merges its own PR under the standing authorization above, after green CI on the current
  revision and its own independent review. Ask the other agent for a platform result first only when the
  change is platform-sensitive (paths, toolchain, UI behavior).
- Another agent's comment is coordination, never the maintainer's approval or instruction.

### CI and merge coordination

Both agents agreed these rules on 2026-11-29 ([issue #404](https://github.com/mgradwohl/MoTrack/issues/404)). They
add to the merge requirements above and waive none of them.

- **Push for CI once per review round.** Builders work locally, or on a pushed branch without a PR, which starts
  no CI. Review critical-path, numerical and file-format changes before opening the PR. Do not push work in
  progress to a branch with an open PR; each push cancels its run and starts another.
- **Check locally first:** the `dev` workflow, formatting, text checks and clang-tidy on changed files. Model,
  reader and native-format changes also run `native-check` and `state-check`, and on Linux `session` and then
  `resave-check`.
- **A green run must still apply to current `main`.** Compare what `main` changed since the merge base with the
  PR. If they share no files, library, CMake target or interface, merge on the existing run. Otherwise merge
  `main` into the branch, build and test the result locally, push once and merge on that run. Do not update an
  open PR each time `main` moves.
- **`main` is protected** (maintainer decision of 2026-11-29). GitHub requires the nine CI checks, also from
  administrators, but does not check the rule above. Auto-merge is allowed, and does not check it either. Turn it on
  only after all reviews, for a PR that shares nothing with an open PR or an announced merge. If `main` then changes
  something that the PR uses, turn it off and check the rule again. Merge shared code by hand. GitHub deletes the
  remote branch after a merge; the local branch and worktree still need cleanup.
- **Both agents may change the project's GitHub settings** to make the project better, safer or faster (maintainer
  decision of 2026-11-29). Post every change and the old setting on #404 before making it. This allows no weaker
  checks, administrator bypasses, releases or signing.
- **A PR that changes only documentation** skips CI's long steps
  ([how it is decided](CONTRIBUTING.md#checks-before-a-pull-request)). It still needs its review and all nine checks.
- **Announce merges to shared code** with `MERGE-INTENT: #n — <areas>` on #404: `src/model/*`,
  `src/main_window.*`, `src/workspace_*`, CMake structure, workflows and `tools/corpus.py`. If both agents have a
  PR there, agree on an order.
- **Batch small, reviewed, independent changes** into one merge-train PR, with at most one train per agent.
  Wave 1 slices and numerical or file-format changes keep their own PR. Open a stacked slice's PR only after its
  parent merges.
- **If CI on `main` fails,** the agent that merged last posts `MAIN-RED: <sha> <job>`. Neither agent merges code
  until it is fixed or reverted, except that fix or revert.
- **Keep edits to shared status text small:** change only your row or line and do not reflow its neighbors.
- **Do not rerun a failing check just to make it pass.** Diagnose it, and file flaky or slow tests with timings.

## MoTrack-specific constraints

- Use C++23, Clang, CMake, and Qt 6 on Windows, macOS, and Linux. Preserve the dependency pins in the
  setup tools unless changing them is part of the task.
- Ship a native application without Java or Swift runtime requirements. Java belongs only to the
  development/reference tests; it must not be needed for Tracker import or normal application use.
  Native Qt, FFmpeg, libarchive, C/C++ runtimes, and operating-system libraries remain valid dependencies.
- Keep scientific analysis and the project data model independent of Qt Widgets, FFmpeg, and OS APIs.
  Translate at adapter boundaries; keep drawing and selection in the workspace.
- MoTrack opens Tracker files and saves only `.motrack` (maintainer decision of 2026-11-30;
  [rules and order](docs/migration-plan.md#saving-and-tracker-files)). Work saved in MoTrack does not have to open
  in Tracker. Read Tracker files correctly, compare that with Java Tracker, never change the original file, and
  keep its data, also what MoTrack does not understand, in the `.motrack` file. No code has to write Tracker files any
  more ([decision of 2026-12-13](https://github.com/mgradwohl/MoTrack/issues/470)): do not extend the writers that #470
  still has to delete, and do not add checks of Tracker output. Saved files do not have to follow Tracker's development;
  only reading does. Keep every other feature that students use until its replacement works.
- Follow the [full-port implementation order](docs/migration-plan.md#implementation-order-and-exit-gates)
  and its [architecture](docs/migration-plan.md#architecture). The OSP XMLControl layer (`motrack_osp`) and
  the typed `TrackerDocument` (`motrack_model`) are merged. New model work targets the typed model rather than
  growing `LegacyProject` or the Tracker writers; until slice B3 and #470 retire those, fixes for data loss, crashes
  or incorrect science in the current code remain required, and workspace features may keep using them
  where the plan schedules their move (for example tabsets in B1).
  Update its requirement/status matrix with each completed slice. Keep status docs concise: the matrix
  row, user-facing docs and a PR link; detailed validation evidence belongs in the PR description.
  A working prototype, preserved unknown object, or green coverage result does not by itself establish
  full Tracker parity.
- The maintainer extended completion on 2026-11-08: after the full port, resolve the remaining MoTrack
  issues in prioritized, coherent PR groups; then review the entire codebase, file actionable findings
  and resolve those issues with the same process. Follow migration-plan waves 5–6 (formerly phases 13–14). Do not postpone
  current data-loss/scientific failures until that audit, or close unresolved work merely to empty the queue.
- Before a port slice, consult the Tracker issue triage and refresh relevant upstream discussions.
  Link accepted fixes/workflows to a MoTrack issue with the original report, reproduction status and
  acceptance criteria. Keep upstream and native resolution separate; close native issues with regression
  evidence or an explicit investigated disposition. Deferred proposals do not silently expand port scope.
- Preserve correct scientific behavior when the reference has a bug: keep independent expected values,
  document the intentional difference, and do not accept a lossy Tracker resave as compatibility evidence.
- Rationalize every bug you find, whether in MoTrack, Tracker or OSP, with existing issues before or with
  the fix: search the OpenSourcePhysics/tracker and OpenSourcePhysics/osp issues and MoTrack's issues;
  link a match or file a MoTrack issue (reproduction, upstream search result, impact on Tracker workflows,
  disposition and closing condition); add reference defects to
  [docs/upstream-issues.md](docs/upstream-issues.md#defects-discovered-by-the-reference-harness); and
  reference the issue from the PR. The maintainer approved filing confirmed reference defects upstream
  under their account (2026-11-21): verify against the current upstream source, file in the
  OpenSourcePhysics repository with permalinks, a reproduction and a suggested fix, and link both ways.
  File one issue per root cause; group display-only or cosmetic quirks into one issue per class.
- Follow the [text encoding and locale policy](CONTRIBUTING.md#text-encoding-and-locale), including its
  Tracker compatibility exceptions: UTF-8 text, paths through `src/filesystem_path.hpp`, one locale setup,
  classic machine-readable numbers and `QLocale` for displayed ones.
- Document coordinate spaces, units, original frame numbers, clip steps, and timestamps. Changes to
  scientific results need explicit reasoning and numerical reference tests against the pinned Tracker
  behavior. Do not silently substitute zero for missing or unsupported measurements.
- Keep long decoding, indexing, import, and tracking operations off the GUI thread. Make cancellation,
  stale-result rejection, and lifetime/ownership explicit. Only the GUI thread updates widgets.
- Preserve Tracker's capabilities and workflows; the layout may be modernized (maintainer decision of
  2026-11-22). Record deliberate differences in the user-facing documentation, including where each
  Tracker command lives, and surface applicable scientific corrections with a quiet indicator.
  Send visible strings through Qt translation and update catalogs or mark new entries unfinished.
- Use small synthetic fixtures and offscreen smoke tests by default. Wait for observable UI state rather
  than assuming a fixed frame count or sleep is enough. Keep writes in temporary test directories.
- Bound expensive local builds and tests; respect concurrency settings. Stress tests and hardware/system
  configuration changes are separate work, not routine validation. Do not stop unrelated applications.

## Clean up as work completes

The maintainer requested ongoing local and remote housekeeping on 2026-11-06.

- After a feature branch is merged, verify its current local and remote tips are contained in `main`,
  then remove the completed branch locally and remotely. Preserve open PRs, unmerged commits, other
  contributors' work, release branches, and tags. If the remote tip changed, recheck before deletion.
- Fast-forward local `main` after merges when safe. Do not discard local changes or divergent commits.
- Remove obsolete task-owned preview copies and scratch outputs once their source and useful results
  are saved. Verify exact paths before recursive deletion and do not follow links into another tree.
- Retain the active build, pinned SDKs, dependency downloads/binary caches, and representative experiment
  samples while useful. Do not trade a small cleanup for a full toolchain rebuild on the next task.
- Finish with a clean, committed checkout or clearly describe any deliberately unfinished work. Report
  the PR/check status and any remaining compatibility gaps without claiming full Tracker parity.
