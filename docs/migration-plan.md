# MoTrack full-port plan

This is the canonical scope, requirements, architecture, status, and execution order for completing
the native desktop port. It is not a claim that the port is complete. Contributor commands live in
[CONTRIBUTING.md](../CONTRIBUTING.md), agent workflow in [AGENTS.md](../AGENTS.md), and per-change
checks in [code-review.md](code-review.md). The [Tracker issue audit and triage](upstream-issues.md)
maps upstream reports to native issues, regression requirements and accepted/deferred feature
decisions. Consult it as each slice is ported.

**Status upkeep.** Keep this document concise. When a slice lands, update its requirement row, the
user-facing documentation and the merged-slice list with the PR link. Detailed validation evidence
(commands, case counts, coverage numbers, CI runs) belongs in the PR description, not here.

## Goal and completion contract

Deliver Tracker's desktop video-analysis and modeling workflows in a C++23 application on Windows,
macOS, and Linux. Users must be able to open existing Tracker experiments, perform the corresponding edits and
analysis, and save them as `.motrack` files that lose nothing. **MoTrack does not save Tracker files, and work saved
in MoTrack does not have to open in Tracker** (maintainer decision of 2026-11-30, which replaces the earlier
requirement; see [saving and Tracker files](#saving-and-tracker-files)).

**Baseline.** On 2026-11-21 the maintainer set the target to the current upstream
[OpenSourcePhysics/tracker](https://github.com/OpenSourcePhysics/tracker) default branch (`SwingJS`),
tracked as it moves, rather than the frozen 6.3.5 release. Desktop behavior added or fixed upstream
after 6.3.5 is in scope; browser/SwingJS execution and experimental side branches are not.
The [maintainer's fork](https://github.com/mgradwohl/tracker) has no commits of its own; on 2026-11-21 it
trailed upstream `SwingJS` by 126 commits, so upstream is the tracked source. Tracker desktop **6.3.5** is
still the newest tagged desktop release. Its official JAR (SHA-256
`3b655f4370613afa5c4224c8e2e435d21a1f1fdcc28274937890feb90e1460d0`) remains the pinned *validation
executable* until a reference build of a newer upstream revision is pinned. The post-6.3.5 desktop and file-format changes are
inventoried in [upstream-delta.md](upstream-delta.md). Its candidate sources are the
`version_6.3.5` tags (Tracker [`dc064f9`](https://github.com/OpenSourcePhysics/tracker/tree/dc064f922fd924826fb42030b9cd5f5bbc720c9f),
OSP [`d56207b`](https://github.com/OpenSourcePhysics/osp/tree/d56207b0ae737458a31365d368f1c28e4bd3202a)); see the
audit checkpoint for the remaining build-provenance gap. Those upstream changes become requirements or regression cases here; each re-pin records its revision.

Full completion requires every requirement below to be implemented and verified on the supported
desktop platforms, or explicitly resolved by a maintainer-approved compatibility decision. A gap cannot
be removed from scope merely by preserving its XML, hiding its control, documenting it as unsupported,
or reaching the coverage threshold. Include the OSP services exposed by Tracker, such as Data Tool,
function/model builders, and the Library Browser; porting only Tracker's own Java classes is insufficient.

Replacing Swing, Java VM management, and Xuggle with native components is an implementation change,
not permission to omit the user workflows they support. MoTrack never requires Java: Java appears only
in development/reference validation. Record deliberate behavior changes, including corrections to
reference bugs.

**Maintainer decisions of 2026-11-21.** The compact trackbar is the default, as upstream, with a View toggle
that MoTrack remembers. Camera capture is in scope as a native Qt Multimedia workflow. Clear upstream bugs are
fixed rather than reproduced, with independent expected values and a recorded difference. Several independent
PRs on disjoint components may be open at once. Installers, signing/notarization, SBOM and release
publication (R27) are outside the current completion contract; local staging remains. Every UI locale
that Tracker ships is in scope: catalogs are seeded from Tracker's own translations where strings
correspond, remaining strings are machine-translated and marked `unfinished` for later human review.
Tracker's unlisted `fil_PH`, `sn` and `sr` catalogs are outside this scope
([Translations](../CONTRIBUTING.md#translations)).

**Maintainer decisions of 2026-11-22.** Machine-translated strings ship visible, without a label; they stay
`unfinished` in the catalogs for review, so builds must not pass `-nounfinished`. The interface keeps every
Tracker capability but may modernize its layout: menus, toolbars and panels can be reorganized where a
cleaner design helps, and the user guide maps each Tracker command to its MoTrack location. Where MoTrack
corrects a Tracker defect, the user guide lists the difference and an opened experiment shows a quiet,
non-blocking indicator (status or diagnostics, no pop-up) naming the corrections that apply to it.

**Maintainer decisions of 2026-11-30.** MoTrack opens Tracker files and saves only `.motrack`, so that the format can
have fixes, keep the most detail and grow ([rules and order](#saving-and-tracker-files)). The Exponential fit
([#426](https://github.com/mgradwohl/MoTrack/issues/426), item 2) is paused and unmerged. Its serious problems and
[#465](https://github.com/mgradwohl/MoTrack/issues/465) must be solved before students can use these fits (I4).

## Current status

### Progress at a glance

Updated **2026-11-28**. Update this table in the PR that merges a slice. It counts slices, not effort: the
wave 2 and 3 slices are the large, user-facing ones. Details are in the
[wave table](#implementation-order-and-exit-gates) and the [requirement matrix](#requirements-and-status-matrix).

| Wave | Delivers | Slices merged | State |
| --- | --- | --- | --- |
| 0 Foundations and kernels | Lossless Tracker file layer, corpus and oracles, kernels K1–K8, library model | 11 of 12 | A2 partial: a source-built post-6.3.5 reference JAR exists as a candidate, not pinned, without cases yet |
| 1 Model switch-over | Typed `TrackerDocument`, ID-based track UI, oracles O1–O4 and native saves of every class as CI gates | B1, B2.1–B2.4b and B2.5 of B1–B4 | **Current.** B2.4a, the type switch ([PR #409](https://github.com/mgradwohl/MoTrack/pull/409)), its follow-up, no stored track order ([PR #428](https://github.com/mgradwohl/MoTrack/pull/428)), B2.4b, export through the descriptors ([PR #437](https://github.com/mgradwohl/MoTrack/pull/437)), and B2.5, native version 7 ([PR #499](https://github.com/mgradwohl/MoTrack/pull/499)), are implemented. Next: B3, then B4 ([handoff](#next-slice-and-handoff)) |
| 2 Track and object families | Coordinates, full point mass, tools, centers of mass and frames, models, media and filters, AutoTracker, saved views, data functions | 0 of 9 | C0's dependency core is a library nothing evaluates through yet; C1–C8 wait on wave 1 |
| 3 Interface | Plot/table parity, views, menus, Data Tool, builders, Library Browser, exports, preferences | 0 of 8 | Parts of I8 landed early: camera capture, every Tracker locale, opening from the desktop |
| 4 Close parity | Upstream reconciliation, accessibility, help, clean-machine acceptance | — | Not started |
| 5 Issue backlog | Remaining MoTrack issues | — | Not started |
| 6 Codebase audit | Whole-repository review and fixes | — | Not started |

Requirements R01–R28: 1 implemented (R01), 19 partial, 7 missing end to end (R08, R12, R13, R18, R19, R20,
R24) and 1 deferred (R27).

Snapshot **2026-11-28**, main at [`cbdd70a`](https://github.com/mgradwohl/MoTrack/commit/cbdd70a)
(after [#400](https://github.com/mgradwohl/MoTrack/pull/400)). Each listed PR passed review and the
required checks in force at its merged revision; its description records the evidence. The edited
actual-Tracker round-trip suite has run on Linux CI for every writer PR since #45.

Implemented, tested workflows: local movie/image opening, playback and indexed stepping, clip limits,
a shared background decoder with a bounded cache, point-mass creation/marking/rename/deletion,
independent vector editing, undo/redo, distance calibration, axes, transient distance/angle tools,
position/velocity/speed/acceleration/momentum/energy plots, a straight-line fit, CSV export,
template-based AutoTracker off the UI thread, native save/reopen, audited standard `.trk`/`.trz` saving
with a paired `.motrack` companion and recovery, portable archive export, a tabbed multi-experiment
workspace and per-experiment Revert, Tracker tabsets and `.zip` experiments, opening from the command line,
drops and macOS open requests, native camera capture and a catalog for every Tracker locale. Wave 0's
libraries (the OSP layer, kernels K1–K8, the library model and the dependency core) are merged but mostly
not yet used by the application; see [next slice and handoff](#next-slice-and-handoff).

| Area | Merged PRs |
| --- | --- |
| Foundation, vectors and reference corpus | [#34](https://github.com/mgradwohl/MoTrack/pull/34), [#36](https://github.com/mgradwohl/MoTrack/pull/36), [#38](https://github.com/mgradwohl/MoTrack/pull/38), [#47](https://github.com/mgradwohl/MoTrack/pull/47), [#151](https://github.com/mgradwohl/MoTrack/pull/151) |
| Source preservation, IDs, associations, archive payloads, sessions | [#37](https://github.com/mgradwohl/MoTrack/pull/37), [#40](https://github.com/mgradwohl/MoTrack/pull/40)–[#44](https://github.com/mgradwohl/MoTrack/pull/44) |
| Media-free standard writer: mass, marks, vectors, clip, calibration, units, timing | [#45](https://github.com/mgradwohl/MoTrack/pull/45), [#46](https://github.com/mgradwohl/MoTrack/pull/46), [#48](https://github.com/mgradwohl/MoTrack/pull/48)–[#54](https://github.com/mgradwohl/MoTrack/pull/54), [#108](https://github.com/mgradwohl/MoTrack/pull/108), [#110](https://github.com/mgradwohl/MoTrack/pull/110), [#112](https://github.com/mgradwohl/MoTrack/pull/112) |
| Source references, views and dependent-member indexing | [#55](https://github.com/mgradwohl/MoTrack/pull/55)–[#62](https://github.com/mgradwohl/MoTrack/pull/62), [#96](https://github.com/mgradwohl/MoTrack/pull/96)–[#99](https://github.com/mgradwohl/MoTrack/pull/99) |
| Renames, track creation, deletion and selection/plot/table cleanup | [#100](https://github.com/mgradwohl/MoTrack/pull/100)–[#104](https://github.com/mgradwohl/MoTrack/pull/104), [#107](https://github.com/mgradwohl/MoTrack/pull/107), [#113](https://github.com/mgradwohl/MoTrack/pull/113)–[#118](https://github.com/mgradwohl/MoTrack/pull/118) |
| Reference-harness reliability and bounded test groups | [#106](https://github.com/mgradwohl/MoTrack/pull/106), [#109](https://github.com/mgradwohl/MoTrack/pull/109), [#111](https://github.com/mgradwohl/MoTrack/pull/111), [#138](https://github.com/mgradwohl/MoTrack/pull/138) |
| Linked images, image archives, paired save and recovery, portable images | [#119](https://github.com/mgradwohl/MoTrack/pull/119), [#120](https://github.com/mgradwohl/MoTrack/pull/120), [#121](https://github.com/mgradwohl/MoTrack/pull/121), [#124](https://github.com/mgradwohl/MoTrack/pull/124)–[#128](https://github.com/mgradwohl/MoTrack/pull/128), [#130](https://github.com/mgradwohl/MoTrack/pull/130), [#134](https://github.com/mgradwohl/MoTrack/pull/134) |
| Movies: baseline, mass/marks, clip, MOV archives, packaging, calibration, authoring | [#132](https://github.com/mgradwohl/MoTrack/pull/132), [#133](https://github.com/mgradwohl/MoTrack/pull/133), [#136](https://github.com/mgradwohl/MoTrack/pull/136), [#139](https://github.com/mgradwohl/MoTrack/pull/139), [#141](https://github.com/mgradwohl/MoTrack/pull/141)–[#144](https://github.com/mgradwohl/MoTrack/pull/144) |
| Vectors on image/MOV media and varying calibration | [#145](https://github.com/mgradwohl/MoTrack/pull/145), [#147](https://github.com/mgradwohl/MoTrack/pull/147) |
| Multi-member archives, group persistence, save state and checkpoints | [#152](https://github.com/mgradwohl/MoTrack/pull/152), [#154](https://github.com/mgradwohl/MoTrack/pull/154)–[#156](https://github.com/mgradwohl/MoTrack/pull/156), [#158](https://github.com/mgradwohl/MoTrack/pull/158), [#159](https://github.com/mgradwohl/MoTrack/pull/159) |
| Workspace registry, shared services, bound editors, input preparation | [#160](https://github.com/mgradwohl/MoTrack/pull/160)–[#163](https://github.com/mgradwohl/MoTrack/pull/163) |
| Tabbed desktop shell and per-experiment Revert | [#164](https://github.com/mgradwohl/MoTrack/pull/164), [#165](https://github.com/mgradwohl/MoTrack/pull/165) |
| Wave 0 A1: lossless OSP XMLControl layer (`motrack_osp`) with O1/O2 oracles | [#197](https://github.com/mgradwohl/MoTrack/pull/197) |
| Wave 0 A2 (library corpus and census) and A3 (loaded-state oracle, known-defect registry) | [#238](https://github.com/mgradwohl/MoTrack/pull/238), [#199](https://github.com/mgradwohl/MoTrack/pull/199) |
| Wave 0 kernels K1–K8 | [#191](https://github.com/mgradwohl/MoTrack/pull/191), [#177](https://github.com/mgradwohl/MoTrack/pull/177), [#260](https://github.com/mgradwohl/MoTrack/pull/260), [#223](https://github.com/mgradwohl/MoTrack/pull/223), [#248](https://github.com/mgradwohl/MoTrack/pull/248), [#237](https://github.com/mgradwohl/MoTrack/pull/237), [#239](https://github.com/mgradwohl/MoTrack/pull/239), [#250](https://github.com/mgradwohl/MoTrack/pull/250) |
| Wave 0 L1 library collection model; wave 2 C0 dependency core | [#318](https://github.com/mgradwohl/MoTrack/pull/318) (merge train), [#264](https://github.com/mgradwohl/MoTrack/pull/264) |
| Wave 1 B1 typed loaders and export on `motrack_osp`; tabsets | [#294](https://github.com/mgradwohl/MoTrack/pull/294), [#169](https://github.com/mgradwohl/MoTrack/pull/169), [#363](https://github.com/mgradwohl/MoTrack/pull/363) |
| Wave 1 B2 and B3 designs; B2.1 typed document, B2.2 commands and history, B2.3 descriptor composition | [#324](https://github.com/mgradwohl/MoTrack/pull/324), [#351](https://github.com/mgradwohl/MoTrack/pull/351), [#337](https://github.com/mgradwohl/MoTrack/pull/337), [#354](https://github.com/mgradwohl/MoTrack/pull/354), [#355](https://github.com/mgradwohl/MoTrack/pull/355) |
| Wave 1 B2.5 native version 7 | [PR #499](https://github.com/mgradwohl/MoTrack/pull/499) |
| Locales and text policy, desktop opening, camera capture | [#270](https://github.com/mgradwohl/MoTrack/pull/270), [#298](https://github.com/mgradwohl/MoTrack/pull/298), [#371](https://github.com/mgradwohl/MoTrack/pull/371), [#259](https://github.com/mgradwohl/MoTrack/pull/259), [#360](https://github.com/mgradwohl/MoTrack/pull/360), [#285](https://github.com/mgradwohl/MoTrack/pull/285) |

The [corpus](../tests/corpus/README.md) manifest holds 84 pinned cases. On every PR, CI compares what MoTrack
reads with Java Tracker, makes 152 edits, saves each as `.motrack` and opens it again (`native-check`), and opens and keeps
the files that Tracker saves in its own sessions (`resave-check`). Known
Tracker 6.3.5 defects stay explicitly unaccepted with strict MoTrack guards and independent expected
values: vector-sum member loss ([#63](https://github.com/mgradwohl/MoTrack/issues/63)), unvisited
custom-table columns ([#64](https://github.com/mgradwohl/MoTrack/issues/64)), archived AVI extraction
([#140](https://github.com/mgradwohl/MoTrack/issues/140)) and negative-time vector rows
([#146](https://github.com/mgradwohl/MoTrack/issues/146)). See [upstream-issues.md](upstream-issues.md#defects-discovered-by-the-reference-harness).

Major current limits: standard writes cover only the audited schemas in the
[format guide](native-format.md); older native files cannot reconstruct lost source associations;
saved views and cross-tab import are unfinished; the track/coordinate models are reduced;
AutoTracker and plotting are basic; there are no particle models, persistent measurement tools,
video filters, Data Tool, Library Browser or video export. The README describes available interactions.

### Next slice and handoff

This section is the starting point for whoever continues the port, on any machine. Keep it to the next
steps and in-flight state; requirements stay in the matrix and designs in their own documents.

**Saving only `.motrack`** (2026-11-30) changes the order: B2.5 first, then the replacements for what only the
Tracker export does, and only then its removal. The steps, the issues and the agents are in
[saving and Tracker files](#saving-and-tracker-files). The Exponential fit work (#426, #406, #501) has merged; its
open follow-ups (#465, #514, #516, #517) wait for the Data Tool (I4).

**Critical path (sequential, wave 1).** Every wave-2 family waits on it.

1. **B2.4a, type switch** (implemented, [PR #409](https://github.com/mgradwohl/MoTrack/pull/409)): `WorkspaceDocument::project` is a `model::TrackerDocument`,
   with `LegacyProject` a read-only derived view ([design](tracker-document.md#as-built-in-b24a)).
2. **B2.4a's follow-up** (implemented, [PR #428](https://github.com/mgradwohl/MoTrack/pull/428)): `DocumentParts::trackOrder` is removed, so the track list follows
   the export order; the tests that reordered the list assert that order instead
   ([slice](tracker-document.md#implementation-slices-follow-up)).
3. **B2.4b** (implemented, [PR #437](https://github.com/mgradwohl/MoTrack/pull/437)): production export is the descriptor composition; B1's composition became only a
   comparison, which #473 removed ([slice](tracker-document.md#implementation-slices-b24b)). **B2.5**, native
   version 7 (implemented, [PR #499](https://github.com/mgradwohl/MoTrack/pull/499)): every native save writes version 7, versions 1–6 still open ([as built](tracker-document.md#as-built-in-b25)).
4. **B3**, the ID-based track list, selection and inspector, which deletes `LegacyProject` and the legacy
   writer ([design](track-ui.md); B3.1, B3.2 ([PR #454](https://github.com/mgradwohl/MoTrack/pull/454)) and B3.3 ([as built](track-ui.md#b33-as-built)) are merged; B3.4a ([as built](track-ui.md#b34a-as-built)) and B3.4c ([as built](track-ui.md#b34c-as-built)) too, B3.4d follows, and B3.4b was dropped on 2026-12-12, so B3.5b waits for [#470](https://github.com/mgradwohl/MoTrack/issues/470)), then **B4**, which can start after B3.5a. Its
   gates are the [oracles that stay](#acceptance-oracles) and a native save test for every class.

**Side work that does not touch the critical path's files** may run in parallel, one PR each: the open
MoTrack issues for merged kernels and workflows, upstream filings for confirmed reference defects, and the
remaining A2 items (a source-built post-6.3.5 reference and a corpus file from 6.3.5 or later). The
[codec matrix](media-formats.md) is merged and lists its open defects. The Library Browser can start too: its
[slices I6.1 to I6.17](library-browser.md) touch neither the document model nor the workspace.

**Decisions taken (maintainer, 2026-11-28).** Native version 7 stores the import baseline with the full
typed state, as the B2 design recommends; the Architecture table's native-format row is updated to match, and
B2.5 implements it.
All fifteen questions of the [Library Browser design](library-browser.md#11-open-questions) are decided as
recommended. A truncated movie opens with a warning and never shows a wrong frame
([#415](https://github.com/mgradwohl/MoTrack/issues/415), implemented: a status-bar note says so).
Status documents get their factual errors fixed as they are found; the long history sections of the format,
paired-saving, name-reference and corpus guides are trimmed only when their slice is touched.

**Working on another machine.**

- `tools/setup-dev.sh` automates Ubuntu 24.04 x86-64, macOS and (as `setup-dev.ps1`) Windows only; it stops
  on any other Linux release. Nothing under `.dev-tools` or `build` is committed, so a new checkout needs
  setup, including a several-minute FFmpeg build, before the first C++ build.
- On another Linux release with LLVM 23 already installed, the SDKs can be set up without root (verified on
  Ubuntu 26.04, 2026-11-28: prerequisite check and the full `dev` workflow pass). Unpack the `libstdc++-14-dev`,
  `libgcc-14-dev`, `nasm` and `patchelf` packages (`apt-get download`, then `dpkg-deb -x`) into
  `.dev-tools/local-root`, put its `usr/bin` on `PATH`, set `MOTRACK_GCC_INSTALL_DIR` to its
  `usr/lib/gcc/x86_64-linux-gnu/14`, then run `python3 tools/dev_sdk.py install`,
  `python3 tools/media_sdk.py install` and `source tools/dev-env.sh`. This is a workaround, not a supported
  platform: CI on Ubuntu 24.04 remains the Linux evidence.
- Actual-Tracker checks (`tools/corpus.py` session, round-trip and oracle commands) need Java 17 and Xvfb
  and run on Linux only; the committed fixtures let every platform run the comparisons without Java.
  The pinned JAR and real experiments download into `.dev-tools/tracker-reference` of each checkout.
- These need a person at the machine and stay open until someone records the result: real-camera checks
  ([steps](camera-capture.md#checking-with-a-real-camera)) and interactive file-manager opening (#68).
- Agent tools may keep private notes outside the repository; anything another agent needs belongs here or
  in [AGENTS.md](../AGENTS.md).

### Phase 4 remaining work

1. **Saved views.** Persist and restore view layout, selection and playhead per experiment in the
   native workspace, and read/write Tracker's saved view state where Tracker stores it. See
   [shell ownership](workspace-sessions.md#desktop-workspace-shell).
2. **Cross-tab import** of tracks and data between experiments.

Tracker tabsets ([#150](https://github.com/mgradwohl/MoTrack/issues/150), [PR #169](https://github.com/mgradwohl/MoTrack/pull/169))
open and save through the workspace on `motrack_osp`; see [Tracker tabsets](workspace-sessions.md#tracker-tabsets).
Archive-member entries (`archive.trz!/member.trk`) open that member alone and are kept when saving ([#325](https://github.com/mgradwohl/MoTrack/issues/325)).

Group acceptance includes edit A/save/close A/edit B/save/reopen both, reverse order, undo after
saving, original-input removal, native close/reopen, Save As, edits during saving, canceled/partial
commits and stale recovery. Two independent native companions do not establish shared group recovery.

### Reference inventory audit checkpoint

The 2026-11-09 audit examined the pinned 6.3.5 JAR (9,659,919 bytes, SHA-256
`3b655f4370613afa5c4224c8e2e435d21a1f1fdcc28274937890feb90e1460d0`) against the `version_6.3.5`
tags above. All 2,732 class SourceFile attributes map to 629 source paths; 783 of 788 nonclass
resources match exactly (four differ by line endings, one is the generated manifest); 32 UI locales,
14 menu filters, 335 resource keys, 45 action definitions and all 76 full-configuration flags agree.
This does **not** prove full source/binary equivalence: the tag's bundled `distribution/tracker.jar`
is an earlier May 27 build (SHA-256 `e1698b89083969a5bbefc7c88a025389dfe7e95613848d0c043e72be6e13459c`)
and the packaging target copies prebuilt `bin` outputs. The audit also found the tabset workflow
(#150) and moving reference frames in the real Diabolo archive ([#148](https://github.com/mgradwohl/MoTrack/issues/148)).
The tag's bundled JAR must not replace the tested reference merely because it is inside the tag. Constant-pool
presence and registration agreement do not establish live workflow coverage; dynamic menus and other
classes still need inventory work. Post-6.3.5 upstream changes need the same inventory before the baseline is re-pinned.

## Requirements and status matrix

**Implemented** means the explicitly described slice is in merged code with tests. **Partial** means
some of the complete requirement remains. **Missing** means there is no supported end-to-end workflow.
Phase numbers are former phase numbers, mapped to waves under the [implementation order](#implementation-order-and-exit-gates); they are not dates or percent completion. Each
requirement needs a source/reference case, public-entry-point test, persistence test when relevant,
and platform evidence before it can be marked complete.

| ID | Required desktop behavior | Status and remaining work | Phase |
| --- | --- | --- | --- |
| R01 | Reproducible native builds, CI, review, numerical tests, at least 90% combined C++ line coverage | Implemented foundation: three-OS CI, static analysis, coverage gate, corpus and actual-Tracker acceptance harness. Applies to every new component. | 0, every phase |
| R02 | Open `.trk`/`.trz`; preserve all supported and unknown content, references, metadata, and archive tabs | Partial: point masses, independent vectors and calibration import; original XML, persistent IDs and source associations; exact original archives (native v5) and multi-member groups (v6); every readable archive project opens as a lazy tab, with unsafe-named and Finder members skipped and reported ([#212](https://github.com/mgradwohl/MoTrack/issues/212)); Tracker `.zip` experiments open like `.trz` and save to a new `.trz` pair, never into the `.zip` ([#224](https://github.com/mgradwohl/MoTrack/issues/224)); a read-only reference index covers names, selections, views and dependent members. Table dataset rows have source-structure evidence only; media-backed application acceptance remains. A1 (#197) adds the OSP-exact XMLControl reader/renderer (`motrack_osp`, [design](osp-xmlcontrol.md)); O1 against Java runs on Linux CI and O2 on all three platforms. B1 ([#294](https://github.com/mgradwohl/MoTrack/pull/294)) imports through it with typed loaders, Tracker's reader semantics and loader defaults (#196, #214). Tracker's clip `frameshift` and Java's last-wins array slots for coordinate keys and track frames apply on import, and native values of the earlier reading migrate only when nothing would be overwritten or dropped ([#313](https://github.com/mgradwohl/MoTrack/issues/313), [#314](https://github.com/mgradwohl/MoTrack/issues/314), [PR #330](https://github.com/mgradwohl/MoTrack/pull/330); shifted sample export is #328). An empty saved mass unit stays empty (reading revision 3), and import refuses arrays Tracker's loader cannot build, while a native document preserving such a source opens native-only with export refused ([#315](https://github.com/mgradwohl/MoTrack/issues/315); time-unit trimming is #356). Loaded-state oracle and known-defect registry ([oracle dumps](oracle-dumps.md), [PR #199](https://github.com/mgradwohl/MoTrack/pull/199)): MoTrack's positions, pixels, steps, clip and calibration match every case, including Tracker's default timing and length unit (#214); finite velocities and five-point accelerations are compared, the accelerations in a calibrated stride-3 case with a gap (#207, #332), and unmodeled content is a ratcheted gap. Tabsets read through `motrack_osp` (#150, [PR #169](https://github.com/mgradwohl/MoTrack/pull/169)). B2.1 ([#337](https://github.com/mgradwohl/MoTrack/pull/337)) types every loaded object in a `TrackerDocument` (`motrack_model`, [design](tracker-document.md)) with counter and countdown identities, source bindings and graph edges for untyped owners' reference slots; its legacy view equals B1's import for every corpus file and fixture, and golden native fixtures pin how versions 1–6 open. B2.2 ([#354](https://github.com/mgradwohl/MoTrack/pull/354)) deletes and restores members, attachment targets and boosters of corpus files with every reference kept bound or dangling. B2.4a ([PR #409](https://github.com/mgradwohl/MoTrack/pull/409)) makes that typed document the application's model (`WorkspaceDocument::project`): the preserved source and its associations live in it, and native versions 1–6 open into it. B2.5 ([PR #499](https://github.com/mgradwohl/MoTrack/pull/499)) writes native version 7 ([format](native-format.md#version-7)): the baseline, every object's identity and binding, the typed state and both allocators survive reopen, a file of another reader revision follows the current reader where nothing was edited and keeps every stored value where it conflicts, and stale associations persist with their bindings kept verbatim ([#317](https://github.com/mgradwohl/MoTrack/issues/317)); golden fixtures pin how version 7 opens. Tabset archive-member entries open that member alone and are kept when saving (#325). Remaining: editing for every other track type (now preserved only). | 1–3 |
| R03 | Save all work as `.motrack` only, also with its media in one portable file and with several experiments, and reopen it without data loss. Never change the opened Tracker file | Partial. **The requirement changed on 2026-11-30.** Open: [#467](https://github.com/mgradwohl/MoTrack/issues/467)–[#473](https://github.com/mgradwohl/MoTrack/issues/473). Built for the earlier requirement, and still in the application until #470: depending on the source schema, audited writers cover mass/marks, independent vectors, clip range/stride, media-free timing, fixed/partly fixed/varying calibration, unit labels, audited renames, track creation/removal and selection/plot/table cleanup. Routes are media-free, linked-image, image-archive, constant-rate linked-movie, MOV-archive, portable and multi-member archive, with paired save and recovery; archive saves keep every stored member name and media-reference spelling, NFC or NFD ([#308](https://github.com/mgradwohl/MoTrack/issues/308)); the [format guide](native-format.md) defines which edits each schema and route accepts (for example, movie mass/time-label and image numeric-timing limits). B1 ([#294](https://github.com/mgradwohl/MoTrack/pull/294)) renders every standard export through `motrack_osp` with O8 checked on each export and QDom layout guards removed; tabsets saved over an existing one are edited in place with the same check (#169). B2.1 records B1's export of each golden native fixture byte for byte and dumps point-mass and vector saver trees from the typed document for O3. B2.3 ([#355](https://github.com/mgradwohl/MoTrack/pull/355)) composes exports from typed state through the field descriptors, with B1's Tracker-behavior checks split from its patches into admission checks, and makes B1's decision with B1's bytes on every writer test, corpus case and fixture; O8 also covers prolog, epilog and gap bytes ([#316](https://github.com/mgradwohl/MoTrack/issues/316)). B2.4a ([PR #409](https://github.com/mgradwohl/MoTrack/pull/409)) keeps every output byte: B1's writer exports the typed document's legacy view, and native files stay versions 5 and 6, serialized from that view. B2.4b ([PR #437](https://github.com/mgradwohl/MoTrack/pull/437)) switches production export to the descriptor composition with every byte, decision and message unchanged; B1's composition stayed only as a comparison, which [#473](https://github.com/mgradwohl/MoTrack/issues/473) removed. B2.5 ([PR #499](https://github.com/mgradwohl/MoTrack/pull/499)) saves native version 7, standalone, paired and in archive groups, decoding every body before a file is replaced, and `native-check` saves and reopens all corpus cases and edits. Remaining: every feature below as it becomes editable, dataset-owner removal, broader movie containers and timing; #63/#64/#140 guards stay. | 2–3, every feature |
| R04 | Multiple experiment tabs, independent undo/dirty state, tab/project Save As, cross-tab import and reusable views | Partial: tabbed workspace with independent histories/playheads/jobs, lazy editors, reorder/hide/reopen, Save All, whole-source close decisions (#164), per-experiment Revert (#165) and Tracker tabset open/save with pinned-Tracker checks of reopen, unchanged resave and edited reopen (#150, [PR #169](https://github.com/mgradwohl/MoTrack/pull/169)). B2.1 adds the owner-held legacy view cache keyed by runtime identity and document revision; B2.2 ([#354](https://github.com/mgradwohl/MoTrack/pull/354)) adds ID-addressed commands and `DocumentHistory` with owner-held revisions and a revision floor on assignment, at parity with TrackEdits. B2.4a ([PR #409](https://github.com/mgradwohl/MoTrack/pull/409)) puts them behind every document: sessions and archive members own a typed document, `TrackEdits` is an index-based façade over the commands, saved baselines and Revert hold typed values, and media indexing and archive resolution are document operations outside history. B3.1 ([#408](https://github.com/mgradwohl/MoTrack/pull/408)) adds `trackRows`, the identity-addressed rows of the track list, not yet used by the application (B3.2). B2.5 ([PR #499](https://github.com/mgradwohl/MoTrack/pull/499)) stores each document's identities and allocators in native version 7; no history is stored, and Revert's comparison of saved baselines is unchanged. Remaining: saved views/layouts, cross-tab import. | 2–4 |
| R05 | Movies, stills, image sequences and zipped sequences; accurate clip/time/frame controls and media properties | Partial: local movies/images, trim/stride, indexing, orientation, colour conversion that honours each frame's range and matrix tags (deliberately unlike Tracker's BT.601; #261, PR #366; the indicator for affected movies is #379), bounded caching, playback; audited constant-rate movies save; a [codec and container matrix](media-formats.md) from 37 checksum-pinned clips, established on Windows (PR #417). Remaining: variable-rate timing, zipped sequences, its open defects (#416, #434), movies with a frame that cannot be timed (PR #435), its codecs without a clip (VP8/VP9, 10-bit HEVC, DV; AV1 is expected to fail) and clean-machine packaged verification on three platforms (#73), broader movie packaging, media properties and time controls, numeric media timing edits. The synthetic AVI does not reproduce or resolve the historical MOV/Open Recent report in #65. | 1, 3–4, 6 |
| R06 | Complete point-mass editing and appearance: selection, dragging/nudging, numeric positions, multiselect, locks, labels, trails, paths, and vector overlays | Partial: manual marking/replacement, repeat, rename/delete, mass, undo, movie authoring. B3.1 ([#408](https://github.com/mgradwohl/MoTrack/pull/408)) adds the field semantics (quantities, domains, per-frame components and key policies) and `validateField`, which the model's commands use. B3.2 ([#454](https://github.com/mgradwohl/MoTrack/pull/454)) edits tracks and their marks by identity, so an edit cannot reach another track. Remaining: the crosshair marking aid and hit tolerances ([upstream](upstream-delta.md) U6, U8), selection behavior, dragging/nudging, numeric entry, multiselect, locks, labels, trails/footprints/vector overlays, path length (#91). | 4–5 |
| R07 | Independent vectors, linked vectors, sums, their data, editing, and persistence | Partial: independent vectors import/display/edit/undo/save on all routes. B3.2 ([#454](https://github.com/mgradwohl/MoTrack/pull/454)) edits vectors and their samples by identity. Remaining: attached/linked vectors, vector-sum evaluation (#63), negative-time rows (#146), mixed-track snapping, full attachment/display semantics. | 3–5 |
| R08 | Center-of-mass tracks, constituents, dependent updates, and moving reference frames | Missing native evaluation/editing: membership is preserved and indexed, constituent renames export, and a Java reference case checks total mass and weighted positions. Moving reference frames: #148. | 2, 5 |
| R09 | Fixed or varying calibration, axes, calibration sticks/points, offset origins, attachments, coordinate locks, and L/M/T/angle units | Partial: calibration keys, stick, axes and every existing fixed/varying/partly fixed form save. Remaining: calibration points, offset origin, fixed-state toggles, key deletion, locks, attachments, units UI/defaults including angle units, reference frames. | 3–5 |
| R10 | Persistent tape measures, protractors, circle fitting, attachments, and their changing measurements | Partial: transient distance/angle tools only; source attachments are indexed and a three-tape Java reference exists. Remaining: persistent tools, geometry edits, attachments, round trips. | 5 |
| R11 | Full AutoTracker: masks, search areas, keyframes, target offsets, match scores, subpixel positions, evolution/tethering, look-ahead, line search, stop/retry/skip, and live/fast modes | Partial: fixed grayscale patch, bounded search, background operation, uncertainty stop. Kernel K7 ([template matching](template-matching.md)) ports OSP's `TemplateMatcher` against the pinned JAR (reference defects #216–#218). The AutoTracker workflow remains for C6 (#71, #90). | 5–7 |
| R12 | Ordered, editable video filter stack with saved parameters and reproducible filtered frames | Missing end to end. Kernel K6 ports all 14 registered filters and the ordered stack with Tracker's reset and key-frame rules ([video filters](video-filters.md)), pixel-exact against the pinned JAR; it corrects perspective interpolation (#219), brightness truncation (#220) and dark-trail fading (#281). Remaining: media pipeline, evaluation cadence (#282), inspectors, saved filter XML (#221), copy/paste and UI (C6). | 6 |
| R13 | RGB region and line-profile tracks, shapes/widths, changing image statistics, spatial/time data, and persistence | Native tracks missing. Kernel K8 ports RGB-region pixel inclusion and statistics and both line-profile algorithms ([image sampling](image-sampling.md)), checked against the pinned JAR by a Java oracle; it corrects four reference defects (#232–#235) and preserves the region placement quirks (#236). It samples the filtered frame Tracker measures; tracks, key frames, filter-stack integration, calibration, views and persistence remain for C6. | 6–7 |
| R14 | Complete motion data and derivative choices, gaps/interpolation, motion smoothing, filtered clones, and correct units | Partial: translational quantities with gap handling. The K4 [motion kernels](motion-kernels.md) ([PR #223](https://github.com/mgradwohl/MoTrack/pull/223)) port Tracker's derivative algorithms, angular derivatives and motion filters, and fix #204. The workspace plot and export now take velocity and five-point acceleration from the K4 kernel (#207, [PR #329](https://github.com/mgradwohl/MoTrack/pull/329)); decoded movie times are compared with the stream's time base, and intervals unequal beyond it get a time-aware five-point fit (#331, [PR #334](https://github.com/mgradwohl/MoTrack/pull/334)); whole-millisecond timestamps in a finer time base (MKV remuxed to MP4) are compared at 1 ms (#335, [PR #357](https://github.com/mgradwohl/MoTrack/pull/357)). Remaining: data columns, interpolation, derivative options and filtered clones in the model and UI (C2), #205–#206, and the variable-frame-timing decision (#87). | 5, 8 |
| R15 | Plot/table parity: selectable axes/columns, synchronized plots, comparisons, ranges, selection, sorting, formatting, text columns, clipboard, and data refresh | Partial: one selected series and a basic marks table; saved table/plot owners, guests and formats are preserved, indexed and safely renamed/removed. Remaining: native plot/table editing and saved views, media-backed dataset behavior, #64, text columns (#80). | 4, 8, 10 |
| R16 | Data Builder expressions, parameters, custom variables, saved function sets, and autoloading | Partial: Qt-free [expression kernel](expression-engine.md) (K1, #191) with Tracker and corrected dialects; corrects Tracker's precedence, log and inverse-hyperbolic defects (#185–#188, #200) and evaluates and flags the `+` exponents that Tracker's models and fits reject (#215). Remaining: binding, dependency tracking (#74), Data Builder UI, persistence and autoloading. | 8 |
| R17 | Data Tool and Fit Builder workflows: statistics, automatic/manual/custom fits, uncertainty, residuals, integration and Fourier analysis, saved analysis state | Partial: the workspace has straight-line slope/intercept/R² only. Kernel K3 ports the Data Tool curve fitter ([curve fitting](curve-fitting.md)): every built-in fit, user-defined fits through a model callback, fixed parameters, Autofit/manual fits, uncertainties, band, rms and R², checked against the pinned OSP classes by a Java oracle ([PR #260](https://github.com/mgradwohl/MoTrack/pull/260)); it corrects reference defects [#240](https://github.com/mgradwohl/MoTrack/issues/240)–[#242](https://github.com/mgradwohl/MoTrack/issues/242), [#244](https://github.com/mgradwohl/MoTrack/issues/244), [#306](https://github.com/mgradwohl/MoTrack/issues/306), [#307](https://github.com/mgradwohl/MoTrack/issues/307), [#310](https://github.com/mgradwohl/MoTrack/issues/310) and [#311](https://github.com/mgradwohl/MoTrack/issues/311), and reports a fit only at a minimum verified independently of the units of the data ([#406](https://github.com/mgradwohl/MoTrack/issues/406)). Kernel K5 ([data analysis kernels](data-analysis-kernels.md)) ports the Data Tool statistics, correlation, Coordinates/Slope/Area tools and Fourier Spectrum against the pinned JAR and corrects #225–#228 and #231 ([PR #248](https://github.com/mgradwohl/MoTrack/pull/248)). The 6.3.5 Data Tool shows no residuals. Binding K1 expressions, the Data Tool/Fit Builder UI and view, per-tab state, saved analysis state and the column model (I4, #230) remain. | 1, 8 |
| R18 | Analytic/kinematic particle models, parameter editing/synchronization, initial conditions, model overlays, and stamping | Missing. | 8–9 |
| R19 | Cartesian/polar dynamic particles and interacting two-body systems, numerical solvers, launch conditions, and model data | Missing natively; boosters and system members are preserved/indexed with a Java reference case. Kernel K2 ports every OSP solver Tracker can instantiate ([ODE solvers](ode-solvers.md)), checked against the pinned JAR by a Java oracle; it corrects the reference's Adams6 predictor ([#178](https://github.com/mgradwohl/MoTrack/issues/178)) and backward multistep loop ([#179](https://github.com/mgradwohl/MoTrack/issues/179)). Native models, polar/interacting dynamics (including the two-body external-force defect, [#192](https://github.com/mgradwohl/MoTrack/issues/192)), model editing and broader export remain. | 8–9 |
| R20 | External multi-point models from text/clipboard and external modeling programs, time mapping, refresh/auto-paste, and stamping | Missing; use a tested native data adapter, never an embedded Java application. | 8–9 |
| R21 | Main/world/plot/table/page views, layouts, track controls, notes, drawings, labels, and supporting documents | Partial: main video, table, plot, zoom/pan and axes. B3.1 ([#408](https://github.com/mgradwohl/MoTrack/pull/408)) adds the Qt-free rows and field semantics for the track list and inspector ([design](track-ui.md)). B3.2 ([#454](https://github.com/mgradwohl/MoTrack/pull/454)) adds the track list, which shares one selection with the toolbar's track box. B3.3 adds the inspector, which shows the selected track's fields and edits names and masses, with Undo and Redo named after their step ([as built](track-ui.md#b33-as-built), [command map](tracker-commands.md)). Remaining: world/page views, annotations, notes, layout persistence including the saved single-view layout (upstream U1/F1), compact trackbar by default with a remembered toggle (upstream U5). | 4, 10 |
| R22 | Data export with track/column selection, formatting, raw precision, delimiters and clipboard; image/plot/print export | Partial: point-mass and selected-series CSV. Remaining: other data, graphics and print workflows (#81). | 8, 10 |
| R23 | Video/clip export and transcoding, image sequences, overlays, correct output timing, thumbnails and portable experiment packaging | Partial: portable archive packaging (R03). Video/image-sequence export missing. | 3, 6, 10 |
| R24 | Library Browser: local/remote collections, metadata/search, recent resources, cache management, downloads and authoring/sharing collection files | Missing end to end. L1's Qt-free collection model is merged ([library collections](library-collections.md)); the access policy (I6.1, [PR #432](https://github.com/mgradwohl/MoTrack/pull/432)), the description HTML sanitizer and page readers (I6.2, [PR #511](https://github.com/mgradwohl/MoTrack/pull/511)), the search grammar (I6.3, [PR #430](https://github.com/mgradwohl/MoTrack/pull/430)) content kinds, file names and ComPADRE query encoding (I6.4, [PR #515](https://github.com/mgradwohl/MoTrack/pull/515)) and the transport over Qt Network with address pinning (I6.5a and I6.5b, [PR #519](https://github.com/mgradwohl/MoTrack/pull/519)) the cache store (I6.6, [PR #524](https://github.com/mgradwohl/MoTrack/pull/524)), the shared archive rules (I6.20, [PR #528](https://github.com/mgradwohl/MoTrack/pull/528)) and the archive reader (I6.7, [PR #530](https://github.com/mgradwohl/MoTrack/pull/530)) are merged, and nothing uses them yet; downloads, loaders, search service and interface are designed, not implemented ([Library Browser design](library-browser.md), [PR #410](https://github.com/mgradwohl/MoTrack/pull/410): slices I6.1–I6.21; I6.1–I6.17 edit no file of the model lane, the workspace integration I6.18 edits the window files, and the Java oracle cases, I6.21, wait for the reference lane). Offline/cancel/error behavior and collection-format compatibility required (#92), with the safety rules for remote collections (#300, #301), the corrected ComPADRE selection (#213) and the library part of the network inventory (#86). | 11 |
| R25 | Preferences, shortcuts, accessible focus/labels, font/icon sizing, locale-aware numbers, all baseline language catalogs, searchable help and diagnostics | Partial: every Tracker locale ([PR #270](https://github.com/mgradwohl/MoTrack/pull/270)): Tracker-seeded where strings match, the rest machine-translated (`unfinished`, shown); right-to-left Arabic/Hebrew; basic keyboard controls; the [text encoding and locale policy](../CONTRIBUTING.md#text-encoding-and-locale) with locale-aware data views, read-outs and number fields that also take classic input and refuse ambiguous text (#278). B3.1 ([#408](https://github.com/mgradwohl/MoTrack/pull/408)) adds `FieldRefusal` codes, so refused values can be explained by a translated message instead of English text; nothing shows them yet. Remaining: translation review (#272), language choice and Tracker's decimal-separator preference (#273, #75), RTL review (#271), accessibility, help, diagnostics, the remaining locale-aware input (#66, #67). | every phase, 10–12 |
| R26 | Robust desktop lifecycle: open/drop/file association, close/cancel, recovery, resource limits, responsive long tasks, and clean shutdown | Partial: worker/cancel/dirty-state, whole-source close and save recovery; ordered command-line, drop and macOS open-request opening with spaces, Unicode and long paths, an open file selected instead of reopened by requests, tabsets and the Open project/video menus (#338), and declared types in the staged macOS bundle and Linux desktop entry ([workspace guide](workspace-sessions.md#opening-from-the-desktop)). Remaining: interactive file-manager acceptance on all three platforms (#68), installer registration (R27), multi-document recovery, resource regressions (#72, #76). | 2–4, 12 |
| R27 | Installable releases, runtime deployment, signing/notarization, upgrades, notices, SBOM and provenance | **Deferred by maintainer decision (2026-11-21)**; local staging only. Installer issues #82, #84, #85, #93 and #95 wait for this decision to be revisited; the clean-system launch part of #83 (no Java or development SDK) stays in wave 4 (former phase 12). | outside current contract |
| R28 | Native camera capture: preview, record and open the recording as a new experiment with its real timing | Partial ([#285](https://github.com/mgradwohl/MoTrack/pull/285)): Qt Multimedia cameras and preview, Motion JPEG `.mov` recording with each frame's camera time (macOS Qt timing defect worked around, #303), automatic collision-free save to the captures folder (optional Save as) before the clip opens through the movie path, keep-or-discard question when closing during a recording; no network listener ([details and differences from upstream U4](camera-capture.md)). Remaining: real-camera checks on each platform ([steps](camera-capture.md#checking-with-a-real-camera)); MJPEG passthrough (#304). | wave 3 (I8) |

The reference inventory is grounded in Tracker's
[desktop feature overview](https://opensourcephysics.github.io/tracker-website/),
[point-mass help](https://opensourcephysics.github.io/tracker-website/help/pointmass.html),
[AutoTracker help](https://opensourcephysics.github.io/tracker-website/help/autotracker.html),
[coordinates](https://opensourcephysics.github.io/tracker-website/help/coords.html),
[tables](https://opensourcephysics.github.io/tracker-website/help/tableview.html),
[plots](https://opensourcephysics.github.io/tracker-website/help/plotview.html),
[models](https://opensourcephysics.github.io/tracker-website/help/particles.html),
[two-body systems](https://opensourcephysics.github.io/tracker-website/help/systems.html),
[external models](https://opensourcephysics.github.io/tracker-website/help/datatrack.html), and
[Library Browser](https://opensourcephysics.github.io/tracker-website/help/library_browser.html).
Slice A2 (former phase 1) reconciles every menu, track class, saved property, and bundled OSP tool against this matrix;
newly discovered baseline requirements extend it rather than disappearing between broad categories.
[Upstream changes after 6.3.5](upstream-delta.md) add sub-requirements and regression cases to these rows,
including the `CVVideo` class and movies without `start_times` (R05), dated `semantic_version` values
(R02/R03), single-view layout keys (R04/R21) and the upstream regression fixes U7–U19.

The [video-filter inventory](https://github.com/OpenSourcePhysics/tracker/blob/020692a3d23781763dd8a7a19d73bf004c3faefe/src/org/opensourcephysics/cabrillo/tracker/resources/help/video_filters.html)
(that revision is a post-6.3.5 `SwingJS` commit; the help file and filter registry are unchanged between the
6.3.5 tag and the current tip) includes brightness/contrast, highlight/shadow, deinterlace, strobe, ghost/dark ghost, grayscale,
negative, baseline subtraction, sum/average, perspective, radial distortion, resize, and rotate/reflect: the 14 filters `TrackerPanel` registers (`BarrelPincushionFilter` is in the JAR but not registered).
Parameters, ordering, enable/disable, copy/paste, temporal reset behavior, and saved state are part of
parity. Motion filters in R14 are a separate numerical-data pipeline.

## Architecture

Re-planned on 2026-11-21 after an architecture review: the reduced `LegacyProject` model plus per-field
"audited" XML patches and bespoke acceptance cases cannot scale to full parity. MoTrack instead mirrors how
Tracker itself persists objects, on top of an exact model of OSP's file format. Keep the existing C++23 /
Qt 6 Widgets / FFmpeg / libarchive choices. The shipped application never needs Java or Swift; native
C/C++ and operating-system libraries are allowed, and Java is confined to development/reference tests.

### Current code

The [CMake targets](../CMakeLists.txt) are `motrack_project`, `motrack_media`, `motrack_image_package`,
`motrack_input`, `motrack_workspace`, and the application. `motrack_project` stays independent of GUI and
decoder APIs. `DocumentSession` and `ArchiveGroupSession` own editable document data, source/archive
preservation, history and save bookkeeping; `WorkspaceSession` owns them as a registry; `WorkspaceWindow`/
`WorkspaceContext` own input preparation, shared workers and whole-source saving
([workspace guide](workspace-sessions.md)); each `MainWindow` is a per-experiment editor. These session,
workspace, paired-save and recovery layers treat the project model as an opaque value, which makes it
replaceable. The model itself (`LegacyProject`) is reduced to point masses and independent vectors, and
the standard writers patch the original XML through QDom with many layout guards.

### Target layers

| Layer | Design |
| --- | --- |
| OSP XMLControl (`motrack_osp`, new) | Lossless parse/render of OSP's format with OSP's **line-oriented reader** semantics, not a generic XML DOM: root `<object class=` within the first lines, `</object>` and self-closing objects consume the following line, arrays/collections stop at the first non-`<property` line, `>null</property` is null, CDATA ends only at `]]></property>`, no entity decoding, repeated names resolve to the last. The writer follows OSP: CDATA for `" < > & '`, compact `{a,b}` primitive arrays, `[n]` elements skipping nulls, four-space indent, the file's own line endings. An immutable source keeps the original bytes and a node table with line spans; rendering copies untouched lines verbatim, so unedited content stays byte-identical even next to edits. Every render is checked by re-parsing it with the same reader. QDom remains for diagnostics only. Tabsets, function sets, preferences, Data Tool files and library collections use the same layer. |
| Typed Tracker model (`TrackerDocument`, new) | One C++ type per Tracker class, loaded and saved like Tracker's `XML.ObjectLoader`s. The typed value is the editable state and the parsed tree the immutable baseline: saving re-renders only properties whose decoded value changed, so an unchanged value keeps its original text. Unknown classes stay `UnknownObject` nodes. Per-class field descriptors drive load/save, generic edit commands, inspectors, the native sidecar and oracle dumps. References resolve to IDs at load and render back to names at save; export of a rename/delete is refused only where an unknown object could hold a reference. |
| Identities and commands | `ObjectId` generalizes `TrackId` to every addressable object (tracks, functions, parameters, filters, views) with the same never-rewinding counter. Commands are `SetField`, `Insert`, `Remove` and `Batch` (AutoTracker runs, multi-selection); a removed object keeps its source binding, so undo restores its original bytes. Copy-on-write object sharing keeps saved baselines and worker snapshots cheap. |
| Science (`motrack_science`, new) | Qt-free kernels on immutable snapshots: track data columns (Tracker's DatasetManager), coordinate systems and reference frames, derivatives and motion filters, an OSP-compatible expression parser, fitting, ODE solvers, statistics/integration/FFT, video filter kernels, template matching, RGB/line sampling. Each kernel is checked against the OSP/Tracker class it ports, called headless in Java. |
| Media, workspace and views | The existing media pipeline, workspace sessions, paired save and recovery remain. Views (plot/table/world/page, track controls, inspectors, Data Tool, builders, Library Browser) consume the typed model and science results; only the GUI thread updates widgets. |
| Native format | Implemented (B2.5, [PR #499](https://github.com/mgradwohl/MoTrack/pull/499); decided 2026-11-28): version 7 stores the import baseline with the full typed state, the object identities and bindings, both identity allocators, the media fields and MoTrack-only extension data, as the [B2 design](tracker-document.md#3-native-version-7) and the [format guide](native-format.md#version-7) specify; it does not store re-rendered Tracker XML. Versions 1–6 still open through the reduced reader and convert into `TrackerDocument`; unknown associations from versions 2–3 remain explicit, and stale ones persist with their earlier bindings. Version 1 retained no source XML, so its documents keep native-only editing and standard export stays refused, as before. Group envelopes keep their UUIDs. Builds before B2.5 refuse version 7. |
| Dependencies | Explicit references and a checked dependency graph drive sums, centers of mass, reference frames, attachments, custom functions, filtered clones and models. Recompute only affected results, reject cycles and dangling references, and invalidate by document revision. Names are labels, not identity; see the [source name/reference design](tracker-name-references.md). The Qt-free [dependency graph](dependency-graph.md) core (C0) is a library that no family evaluates through yet. |
| Saves and services | Today, until #470 and #471 ([rule](#older-text-about-tracker-export)): stage and validate both outputs of a paired save, retain recoverable valid files and report partial failures; standard exports never depend on a `.motrack` reader. Filesystem dialogs, clipboard, network/library access and printing stay at adapters. User documents never execute imported code; external-model exchange uses a documented data boundary. |

During the switch-over `LegacyProject` becomes a read-only view derived from `TrackerDocument`, so there is
only ever one editable model; it is deleted once commands and UI are ported.

### Acceptance oracles

Tracker rebuilds XML from its own objects and drops content it does not model, so "MoTrack's save equals
Tracker's save" is not a valid compatibility test, and a lossy Tracker resave is never accepted as evidence.
Tracker shows how its files are read. Saves are checked against MoTrack's own expected state:

| Oracle | Check | Required in CI |
| --- | --- | --- |
| O1 | MoTrack's parsed tree equals a Java `XMLControlElement` dump of the same file (headless, every corpus file). | `xml-oracle` |
| O2 | Rendering an unedited parse reproduces the file byte for byte, on Windows, macOS and Linux. | `xml-oracle`; `--o2-only` on Windows and macOS |
| O3 | MoTrack's typed-load dump equals a dump of Tracker's loaded `TrackerPanel`, also for a file that Tracker saved again. | `state-oracle`, `state-check`, `session` |
| O4 | Track data columns at every frame match Tracker's DatasetManager within the declared tolerances. | `state-check` |
| Native saves | Each edit gives the independently expected values, can be undone and redone, and survives saving as `.motrack` and opening again without the original file. The stored original Tracker bytes do not change. | `native-check`, `resave-check`, C++ tests |

**O5 to O8 checked what MoTrack wrote to Tracker files.** They ended with
[#473](https://github.com/mgradwohl/MoTrack/issues/473), because no code has to write Tracker files any more
([decision](#saving-and-tracker-files)). What they proved about reading, editing and `.motrack` is still checked:

| Earlier oracle | Sorted into | What checks it now |
| --- | --- | --- |
| O5, Tracker loads MoTrack's save | Saving: ended | The same 152 edits in `native-check`. Files that Tracker saved: `resave-check` |
| O6, edits by MoTrack and by Java give equal loads | MoTrack's side stays. Java's side was never built and is not needed | `native-check` compares with independent values; `CommandSequences.*` runs random commands with undo |
| O7, a created object is written as Tracker writes it | Saving: ended | Name, mass, marks and samples of created tracks: `native-check`. MoTrack does not store a look yet. C2 adds it with Tracker's defaults: a red `Diamond` for a point mass, a magenta `BoldArrow` for a vector, both visible and with a trail |
| O8, bytes outside the edit do not change | Saving: ended | `native-check` compares the stored Tracker bytes with the original. The writers' unit tests keep O8 until [#470](https://github.com/mgradwohl/MoTrack/issues/470) deletes them |

A [known-defect registry](oracle-dumps.md#known-defect-registry) records where Tracker is wrong (#63, #64, #140, #146, #209) instead of accepting its output.
Entries are keyed per corpus case and object (or per case for whole-file failures such as #140), carry the
upstream issue and an independent expected value, and require MoTrack to equal that value. An entry fails when
Tracker stops deviating, so stale entries surface when the reference is re-pinned; no entry waives a property
across files.

All long I/O, decoding, search, filtering and model work needs cancellation, bounded memory and
request/document generation checks. Only the UI thread modifies widgets or commits live document
edits. Keep RAII for non-Qt resources and Qt parent ownership for widgets. Do not run local system
stress tests as routine feature validation; use representative bounded workloads.

## Implementation order and exit gates

Work proceeds in waves. Within a wave, independent slices on disjoint components may be developed and
reviewed in parallel; dependent stacks stay at most one PR deep. Each slice lands with tests, UI where
applicable, native serialization, translations and documentation. Exit gates are required
results, not statements that their harnesses already exist; each gate below carries the former phase gate it
replaces word for word where one existed.

**Since 2026-11-30, work no longer has to be saved for or reopened in Tracker.** Read every slice and gate below with
[the rule for older text](#older-text-about-tracker-export).

| Wave | Slices (parallel within a group unless noted) | Exit gate |
| --- | --- | --- |
| 0 — Foundations and kernels | **A1** OSP XMLControl parser/renderer with fuzzing, a Java dump and O1/O2 over every corpus file (critical path). **A2** reference and corpus (former phase 1): a hash-pinned fetch manifest of real experiments across Tracker 4.x–6.3.5 and later upstream builds; a Java generator covering every saved class; the menu/action/class/OSP-tool inventory that I3 checks against; runtime/dependency provenance and the source-built reference for post-6.3.5 behavior; the platform/codec matrix. **A3** generic Java state/data dumper, differ and known-defect registry (O3/O4). Kernels **K1** expression engine, **K2** ODE solvers, **K3** fitting, **K4** derivatives and motion filters, **K5** statistics/integration/FFT, **K6** video filter kernels, **K7** template matching, **K8** RGB/line sampling, each with a Java kernel oracle. **L1** library collection model on A1. | Every corpus file passes O1/O2 on all three platforms; each kernel matches its OSP/Tracker counterpart within declared tolerances, including degenerate and near-zero inputs. Former phase 1: reproducible baseline report with provenance, expected values/tolerances, every requirement mapped to a case, and explicit gaps; no claims based only on synthetic XML. |
| 1 — Model switch-over (sequential) | **B1** typed loaders for the classes already supported (panel subset, clip/clip control, coordinate system, point mass, vector), with the standard writer and tabsets rebased on A1; guards that encode real Tracker behavior stay, QDom layout guards go. **B2** `TrackerDocument` behind `WorkspaceDocument::project`, ID-addressed commands, native v7 with v1–6 readers; `LegacyProject` read-only ([design](tracker-document.md)). **B3** ID-based track list/selection and descriptor-driven inspector; delete `LegacyProject` and the QDom writer ([design](track-ui.md)). **B4** the reading and loaded-state oracles become required CI gates, and native saves are checked for every class ([oracles](#acceptance-oracles)). | `native-check` with every edit, `resave-check`, all native migrations, paired save/recovery and workspace tests pass throughout. Former phase 3: the round-trip suite passes in actual Java Tracker, including untouched objects and other tabs; reopen after native close/reload, and reimport Tracker's resave; no silent loss. Former phase 4: two experiments with different timing/units can be edited, switched, saved, canceled and reopened without state or worker results crossing documents. Former phase 2: native save/close/reopen retains unknown objects and associations; duplicate names, reorder/delete/undo, old-native migration and cancellation tests pass. Source-input removal does not break future export metadata. |
| 2 — Track and object families (after B2; each slice also requires O3, O4 and native saves to pass for its classes) | **C0** dependency evaluation (sequential, first): explicit references and a checked graph that reject cycles and dangling references and invalidate by document revision; names are labels, not identity ([name/reference design](tracker-name-references.md)). Then in parallel: **C1** coordinates: fixed-flag toggles, key deletion, axes, offset origin, calibration points and stick, units/angle settings. **C2** complete point mass, data columns, derivatives and filtered clones (K4). **C3** tape measure, protractor, circle fitter and attachments. **C4** centers of mass, vector sums and chains, then reference frames (#148). **C5** models: analytic, dynamic, polar, two-body, external data tracks (K1/K2). **C6** media: format/sequence/property/control matrix, full clip timing, ordered filter stack (K6), perspective, RGB region and line profile (K8), full AutoTracker (K7), engine/class changes from [upstream](upstream-delta.md). **C7** persisted views and documents (TViews, single-view layout, drawings, notes), cross-tab import and track copy/paste between experiments. **C8** data functions and function-set autoload (K1). | Former phase 5: every mechanical type is creatable/editable/undoable, produces reference numerical data, and round-trips with relationships intact; interleaved edits and frame changes update all views correctly. Former phase 6: reference image/coordinate tests and playback/seek tests pass for ordered filter combinations; repeated seeking gives the defined result within memory/time budgets; filter settings round-trip. Former phase 7: golden tracking/statistics cases cover subpixel matches, occlusion/low confidence, template evolution, keyframes, stop/retry/cancel and calibrated sampling; UI stays responsive and results round-trip. Former phase 8 (data part): reference quantities, smoothing, expression errors and analysis results match declared tolerances; saved functions reopen correctly. Former phase 9: reference projectile, oscillator, collision/two-body and externally supplied trajectories agree at original frame times; parameters, dependencies and solver settings survive both save formats. |
| 3 — Interface | **I1** plot/table parity (C2). **I2** world/page views and layouts. **I3** toolbars, menus and track controls against the A2 inventory, including the compact trackbar default with a remembered toggle and the crosshair tool. **I4** Data Tool and Fit Builder (K3/K5). **I5** Data and Model Builders (K1/K2/C5/C8). **I6** Library Browser network, search and cache (L1; [design](library-browser.md), not implemented). **I7** data/image/print/video export. **I8** preferences, every Tracker locale, accessibility, help, diagnostics, drop/command-line/file-association opening, native camera capture. | Former phase 8 (tools part): fits, uncertainties and Data Tool results match declared tolerances; saved analysis and view state reopen correctly. Former phase 10: representative lessons can be authored, annotated, exported and reopened; rendered/exported timing, coordinates, units and saved layouts remain correct. Former phase 11: reference collections and portable experiments open with relative paths and documents intact; offline and interrupted transfers preserve existing local work. |
| 4 — Close parity | Reconcile the current upstream inventory, finish every locale (Tracker's translations where they map, the rest machine-translated and marked `unfinished`), keyboard/accessibility/RTL checks, diagnostics/help, command-line/drop opening and licenses/notices for staged builds. Installers, signing and release publication are deferred (R27). | All in-contract requirements closed with evidence; full corpus and interactive acceptance pass on staged Windows/macOS/Linux builds, and each staged build launches and opens the corpus on a clean machine or container with no Java runtime or development SDK. |
| 5 — Resolve the remaining issue backlog | After full-port acceptance, refresh every open MoTrack issue and group related work by shared cause/component. Address data loss, incorrect science, security and crashes first, then compatibility/workflow defects, usability and remaining feature work. Keep upstream/native links and evidence current. | Every applicable issue has a verified fix and linked PR/evidence. Duplicates and investigated non-reproductions have explicit evidence-based dispositions; unresolved decisions or external blockers remain visible and are not closed just to empty the queue. |
| 6 — Audit the complete codebase and resolve findings | After the existing issues are fully addressed, conduct a thorough review of production code, adapters, workers/UI lifetimes, scientific algorithms, persistence/migrations, archive/XML/media boundaries, tests, dependencies, setup and CI. File actionable findings as MoTrack issues, prioritize them and group coherent fixes into reviewable PRs. | All audit findings are addressed with regression evidence and reviewed current-head CI. Recheck affected areas after fixes and refresh the issue inventory before declaring the expanded task complete. |

Former phases map to waves as follows. The requirement matrix's phase column, the decisions table below, the
[issue triage](upstream-issues.md) and the [upstream inventory](upstream-delta.md) still use former phase
numbers until each row is re-mapped with its slice.

| Former phase | Delivered by | Status |
| --- | --- | --- |
| 0 Stabilize | every wave | Ongoing gate for every slice: three-platform builds/tests/static analysis and coverage pass; the current supported workflow remains usable. Fix data loss, crashes and incorrect science before unrelated features. |
| 1 Reference and corpus | wave 0 (A2) | Partial: [#238](https://github.com/mgradwohl/MoTrack/pull/238) adds the hash-pinned real-world library corpus (Tracker 3.00–6.3.3) and its census. Gap: no file from 6.3.5 or a later upstream build yet, so the gate's "4.x–6.3.5 and later upstream builds" range is not covered. A post-6.3.5 reference JAR builds reproducibly from pinned sources and runs in the harness ([result](upstream-delta.md#5-reference-build-feasibility-desktop-jar-from-the-current-tip)); it is a candidate, not pinned. Open: its re-pin and post-6.3.5 cases, inventory, provenance, source mapping, codec matrix. |
| 2 Preserve documents and identities | waves 0–1 (A1, B2) | Audited slices merged; ObjectId generalization in B2. |
| 3 Standard round trips | — | Replaced on 2026-11-30: Tracker files are only read ([rules](#saving-and-tracker-files)). The merged writers stay until #470. |
| 4 Multi-document and shared UI | waves 1–2 (B3, C7) | Workspace, shell, Revert and Tracker tabsets (#150, [PR #169](https://github.com/mgradwohl/MoTrack/pull/169)) merged; saved views and cross-tab import open. |
| 5 Coordinates and mechanical tracks | wave 2 (C0–C4) | Open. The C0 [dependency core](dependency-graph.md) exists as a library built ahead of B2; typed-model integration and every family remain. |
| 6 Media and image transformations | waves 0, 2 (K6, C6) | Open: K6 video filter kernels ([video filters](video-filters.md)); media matrix, filter pipeline and saved filters in C6. |
| 7 Automated and image-based measurement | wave 2 (C6) | Open. |
| 8 Analysis and expressions | waves 0, 2, 3 (K1, K3–K5, C2, C8, I1, I4, I5) | Open. |
| 9 Modeling | waves 0, 2 (K2, C5) | Open. |
| 10 Presentation and output | wave 3 (I2, I7) | Open. |
| 11 Library workflows | waves 0, 3 (L1, I6) | Open. |
| 12 Close parity | wave 4 | Open. |
| 13 Issue backlog | wave 5 | Not started. |
| 14 Codebase audit | wave 6 | Not started. |

Localization, accessibility, performance checks and serialization accompany every slice.

The [upstream issue triage](upstream-issues.md) adds concrete regression cases to these exit gates,
including historical issues already fixed in Tracker. Resolve applicable native filings as their slices
land; record an investigated disposition when the original report cannot be reproduced. Intentional
corrections to reference bugs require independent expected results and explicit compatibility limits.
Deferred upstream proposals are separate from the baseline and do not postpone its completion.
The [corpus and reference harness](../tests/corpus/README.md) pins Tracker 6.3.5, real upstream
experiments and Java-authored synthetic fixtures with independent expected values; it remains the
authority for procedures, tolerances and deliberately unaccepted reference results.

### Decisions that must be closed before their dependent phase

| Decision | Current position | Needed by |
| --- | --- | --- |
| Executable/source reference | Baseline tracks upstream `SwingJS` (2026-11-21); no desktop release newer than 6.3.5 exists. The 6.3.5 JAR's URL, bytes and SHA-256 are pinned for validation and run under Temurin 17. Post-6.3.5 behavior needs a source-built reference from paired Tracker `SwingJS` and OSP `swingJS` revisions; the tip's committed `tracker.jar` has no recorded source revision and cannot be pinned. A candidate was built reproducibly from Tracker `34b1b503` and OSP `d49c6ecf` (2026-11-28, Linux, Temurin 17) and agrees with every 6.3.5 baseline the headless and Xvfb reference commands check ([build and results](upstream-delta.md#5-reference-build-feasibility-desktop-jar-from-the-current-tip)). It is not pinned, and by maintainer decision (2026-11-28) stays unpinned until wave 1 is complete (through B4), with 6.3.5 the only pinned reference until then. Before a re-pin: the choice of revisions, cases for the post-6.3.5 items, harness version handling, the JavaCV media path and a second platform remain. | 1 (wave 0, A2), before golden results for post-6.3.5 behavior |
| OS and CPU support | In-contract verification uses the CI runners: Windows Server 2025 x64, macOS 15 arm64 and Ubuntu 24.04 x64. These are test environments, not declared minimum end-user OS versions; release minimums and further Intel/Arm coverage are decided with R27. | 1; release minimums with R27 |
| Codec coverage and export | FFmpeg import works for tested fixtures; pin a format/codec/container test matrix and identify any licensing or platform limitations. Do not label untested formats supported because FFmpeg recognizes their names. | 1, 6 and 10 |
| Numerical equivalence | Freeze quantity-specific tolerances, derivative/solver choices, units and gap semantics from actual reference results, including boundary and near-zero values. | 1, extended per feature |
| External-model exchange and supporting documents | Verify the reference's data protocols and choose native adapters/viewers without silently excluding those workflows or executing arbitrary document content. | 9–11 |

Closed: native preservation representation ([native format](native-format.md)) and paired-save
recovery ([paired saving](paired-saving.md)). Unresolved decisions stay visible here. Routine
implementation choices can be made within the authorized port scope; any change to required behavior
or declared compatibility must be recorded.

## Post-port completion work

The maintainer extended the objective on 2026-11-08: completing the full Tracker port is followed by
resolving the remaining MoTrack issue backlog, then a complete code review, issue filing and resolution
of the review findings. These are additional completion gates, not replacements for unfinished parity.
Waves 5–6 (formerly phases 13–14) have not started. Continue fixing defects discovered during implementation before adding
unrelated features; do not defer a current data-loss or scientific failure to the later audit.

At each sweep, record the issue inventory and priority, relevant reproduction/expected behavior,
related upstream report, affected requirements and intended PR grouping. Group issues when one
coherent change resolves the same cause; keep unrelated changes separate. Close issues with linked
fixes and concrete validation, or a documented investigated disposition where appropriate. Do not
silently discard applicable work or treat an unverified report as a proven fix.

The final audit applies the [review checklist](code-review.md) across the whole repository, including
cross-component interactions and representative user workflows. Record actionable findings with a
reproduction or concrete failure scenario, severity and acceptance criteria before implementing fixes.
Preserve the [upstream triage](upstream-issues.md) distinction between native fixes and Tracker's own
resolution. Deferred upstream proposals remain outside the parity baseline; the post-port
sweep tracks the MoTrack issues that remain after the port.

Every resulting PR still requires passing review, current-revision Windows/macOS/Linux CI and the
unchanged 90% combined C++ coverage gate. Clean verified merged branches and obsolete task outputs
after merging. Release publication and signing still require separate authorization.

## Verification and definition of done

- Keep the hard **90% combined handwritten production-C++ line coverage** gate, Clang formatting/static
  analysis, numerical/unit tests, public workflow tests and staged smoke tests on all three platforms.
  Exclude generated/dependency/test sources, not inconvenient production modules. A reference runner's
  results and real interoperability checks are additional evidence, not substitutes for these gates.
- Use exact comparisons for identities/frame assignments and explicit per-quantity absolute/relative
  tolerances for scientific results. Reference differences must be explained; do not increase a tolerance
  merely to hide an error. Test absent data, invalid units/expressions, gaps, singular fits and solver failure.
- Test failures and lifecycle operations: cancel/supersede, reopen, undo/redo, mixed-document edits,
  missing/relocated media, read-only destinations, interrupted paired writes, corrupt/truncated archives,
  oversized input and shutdown. Keep parsing and archive resource limits explicit and fuzz those boundaries.
- Use small deterministic CI fixtures, a separately fetched real corpus, and bounded longer scenarios.
  Record machine/workload/time/memory when measuring performance. Establish budgets in slice A2 (former phase 1) and keep
  regression baselines; never infer safety from an unbounded local stress test.
- For each requirement, link the merged PR in its row; the PR records reference version/case,
  tests/tolerances, platform results and known differences. Update status when code lands;
  an open PR or local demonstration is not a completed main-branch feature.
- Before declaring the **full port complete**, reconcile the current upstream inventory again, close every
  row and subfeature, show that Tracker files are read correctly and that `.motrack` files keep all work, verify representative interactive teaching workflows
  on a staged build, and finish every locale's catalog (machine-translated entries may remain `unfinished`).
  Installers are outside the current contract (R27). Any exception needs an explicit maintainer
  decision recorded with its effect on the parity claim.
- Under the maintainer's standing authorization, reviewed PRs with green current-revision CI may be merged
  autonomously. Then fast-forward local `main`, remove verified merged branches locally/remotely, and remove
  obsolete task-owned outputs while retaining active builds, caches, SDKs and useful corpus samples.

## Saving and Tracker files

**Maintainer decision of 2026-11-30:** "We won't support opening work from motrack back into tracker. save only
motrack." MoTrack opens `.trk`, `.trz`, Tracker `.zip` files and tabsets, and saves only `.motrack`. This replaces the
earlier requirement that an edited experiment can be saved and reopened in Tracker. Without that limit, `.motrack`
can have fixes, keep the most detail and grow.

**Maintainer decision of 2026-12-13** ([#470](https://github.com/mgradwohl/MoTrack/issues/470)): remove all code that
writes Tracker files as soon as no command uses it. Only reading has to follow changes in Tracker; no saved file has to
stay compatible with Tracker as Tracker develops.

**Current status: the application still saves Tracker files,** with paired saves, the portable archive export and
tabsets (see R02 and R03). Each part is removed only after its replacement works, in the order below.

### Required behavior

- **Reading is not reduced.** Every supported Tracker class is read correctly and compared with Java Tracker. Show what
  is not supported, before an operation could lose it. A file that opens is no proof that it was read correctly.
- **Never change or replace the opened Tracker file,** its archive or its media.
- **Keep the original Tracker data in the `.motrack` file,** also what MoTrack does not understand: the import
  baseline, and for a `.trz` the exact archive. Later versions can then read more of it. Closing and reopening must
  not need the original file.
- **All work survives saving and opening again:** edits, identities, relationships, unknown content, duplicate names,
  order, deletion, and undo and redo. Version-1 files cannot recover content that they had already lost.
- **Media references can be moved.** A portable `.motrack` contains its media and needs no other file.
- **Saving is safe.** Validate and stage a write before it replaces a file, keep the existing file after a failure, and
  do not clear the unsaved state unless the save succeeded. The protection of damaged projects and their originals
  (B2.5) stays.
- **Old work stays usable.** Every native version still opens, existing pairs still open, and **a paired save that was
  interrupted before an update can still be recovered.**
- **An old Tracker file must not hide newer work.** When a Tracker file is opened and a `.motrack` with the same name is
  next to it, MoTrack says so if they might differ and lets the student choose which one to open. It changes and
  replaces neither. **This comes with the first change to Save,** because from then on only the `.motrack` gets new work.
- An edit may be refused because MoTrack itself cannot keep it correctly, and not just because Tracker cannot store
  it. Until the export is gone, an edit that it would lose is still refused.

### Older text about Tracker export

This rule covers the whole plan: every requirement, architecture row, slice, gate and status entry. A class no longer
has to be written to Tracker files or reopened in Tracker. Where older text asks for a round trip with Tracker, a
standard or paired save, an export or O3–O8, it now means that Tracker files are read correctly, compared with Java
Tracker, and that the class survives saving as `.motrack` and opening again, with its relationships and unknown
content. Text about what is already built still describes today's code. The checks of written Tracker files are gone
([#473](https://github.com/mgradwohl/MoTrack/issues/473)). **The writers and paired saves keep their unit tests until
[#470](https://github.com/mgradwohl/MoTrack/issues/470) and [#471](https://github.com/mgradwohl/MoTrack/issues/471)
remove them.**

### Steps

Labels on the issues show the agent. Order matters, because **students must not lose a feature between two steps.**

| Step | Issue | Agent | After |
| --- | --- | --- | --- |
| 1 | B2.5, native version 7 | both | — |
| 2 | [#467](https://github.com/mgradwohl/MoTrack/issues/467): one portable `.motrack` with its media ([design](native-format.md#version-8-design-not-implemented)) | motrackLinux | 1 |
| 3 | [#468](https://github.com/mgradwohl/MoTrack/issues/468): several experiments in one `.motrack` ([design](workspace-sessions.md#several-experiments-in-one-motrack-design)) | motrackLinux | 1, with 2 |
| 4 | [#469](https://github.com/mgradwohl/MoTrack/issues/469): save commands write only `.motrack`. **Its first part includes the check for a newer `.motrack` next to a Tracker file** | motrackWindows | 1 for Save and Save As, 2 and 3 for the portable export and tabsets |
| 5 | [#471](https://github.com/mgradwohl/MoTrack/issues/471): simple, safe saves, recovery of old paired saves, and the rest of the rules for old pairs | motrackLinux | 1 and 4 |
| 6 | [#470](https://github.com/mgradwohl/MoTrack/issues/470): remove the Tracker writers. First [#473](https://github.com/mgradwohl/MoTrack/issues/473): remove only the checks of Tracker output | motrackLinux | 4, and native save tests for what those checks proved. Since the decision of 2026-12-13 it does not wait for 2 and 3 |
| 7 | [#472](https://github.com/mgradwohl/MoTrack/issues/472): allow edits that were refused only because of Tracker | motrackLinux | 6 |

B3.3 and B3.4 continue as planned, except that B3.4b was dropped (maintainer decision of 2026-12-12): the export's save
checks are not converted to the typed document, because step 6 deletes them. **No required CI check is removed or weakened for this, and the 90% coverage gate does not change.**
What students can choose, such as copied or linked media by default, is decided by the maintainer in the designs of
steps 2 and 3.

### Corpus and acceptance tests

Current inventory, checked on 2026-11-06:

| Material | Availability | What it proves today |
| --- | --- | --- |
| `point-mass.trk`, `image-sequence.trk`, `movie.trk` and `archive.trz` | Committed under [tests/fixtures](../tests/fixtures), with tiny generated media and additional inline XML tests. | Targeted parser, timing, path and application regressions; not reference-app round-trip proof. |
| `independent-vectors.trk` | Java-authored synthetic fixture, reproducible generator and checksum recorded in [the corpus](../tests/corpus/README.md). | Sparse/zero independent vectors and nonuniform calibration; native import and actual Java session resave, with tail/component checks. Native vector export adds moved/added/deleted samples and empty/first-sample round-trip cases; clip export covers trim/stride and retention of samples outside the clip; fixed-calibration export checks origin/rotation/nonuniform scale without moving image samples. A length-unit case preserves a Unicode label without moving geometry or changing calibration. Snapping cases explicitly verify rejected unsafe exports. CI evidence belongs to each writer PR. |
| `center-of-mass.trk` | Java-authored synthetic fixture and independent weighted-position expectations in the corpus manifest. | Two named point masses and their center at sparse frames. Native import reports the center as unsupported; the Java application baseline checks resolved members, total mass and image/world positions across resave. |
| `keyed-calibration.trk` | Java-authored synthetic fixture and independent Java snapshot with pinned bytes; reproducible generator in the corpus. | Fully varying origin/rotation/nonuniform scale at frames 0/4/9, with point-mass image/world coordinates checked before and at transitions. Native import and Java application resave reference; a standard-export case adds/edits keys with unchanged image marks and independent world values. See its writer PR for CI evidence. |
| `BallToss.trz`, `protractor.trk`, `asinewave.trk` | Reproducibly fetched using [tests/corpus/manifest.json](../tests/corpus/manifest.json), with committed independent Java snapshots. | Native import/coordinate comparisons for real point masses, clip/calibration values and reporting unsupported models/tools. No complete GUI load or standard-file export claim. |
| `binary_star.trz` | Local development sample; project records Tracker 6.2.0 and contains `DynamicSystem` and `DynamicParticle` objects. | Useful future model/preservation case; no automated corpus baseline yet. |
| `bouncing_cart.trz` | Local development sample; project records Tracker 6.1.1 and contains `DynamicParticle` and `TapeMeasure` objects. | Useful future model/tool/preservation case; displaying its media does not implement those tracks. |
| `tab_video.trz` | Local development sample; project records Tracker 4.62 and contains a `TapeMeasure`. | Useful older-format case; despite its name, the inspected archive contains only one `.trk`. |
| Library corpus (514 files, 492 unique, 0.83 GB; refreshed 2026-11-21) | Real experiments from Tracker's default Library Browser collections (ComPADRE, Tracker Home Library, Shared Library). They are pinned by URL, size and SHA-256 in [library-manifest.json](../tests/corpus/library-manifest.json) together with verbatim rights statements, fetched into the ignored cache and checked monthly by `library-corpus.yml`. | A census of the Tracker features that real files use, MoTrack's desktop open result for each file and the 6.3.5 XML/coordinate reference for each project. Findings: #211, #212, #213, #224, #229. This is not round-trip or parity evidence (slice A2, corpus part). |

The older `binary_star`, `bouncing_cart` and `tab_video` downloads are not in the reproducible corpus.
Record provenance, redistribution terms, download location and hashes before promoting them into automated reference tests.
Add real point-mass/vector experiments and a genuinely multi-tab archive; the existing samples cannot
stand in for those cases.

The existing small synthetic fixtures test importer behavior, not broad Tracker compatibility. Extend
the versioned corpus with source URL, redistribution permission, checksum, producing Tracker version,
features exercised, and expected values. Keep tiny synthetic edge cases in ordinary CI and provide a
reproducible fetch/check process for larger real experiments where redistribution is not appropriate.

For each supported workflow, load the original in the pinned Java Tracker and compare what MoTrack reads.
Edit it in MoTrack, save it as `.motrack`, close MoTrack and open the file again, also when the original
Tracker file is gone (linked media must still be available). Verify edited and untouched values: original
frame numbers, clip time, calibration, units, track samples, dependencies, unknown content, media and other
archive tabs. Check that no byte of the original file or its media has changed. Merely parsing XML or
reading a ZIP is insufficient.

`native-check` and `resave-check` ([description](../tests/corpus/README.md#run-the-checks)) prove reading and
`.motrack` without the Tracker writers. Older paired saves that were interrupted must still be tested for recovery (#471), also after the
Tracker writers are gone.

Cover point masses and independent vectors first, alongside unsupported objects that must survive.
Include multiple Tracker versions, variable frame rates, calibration keyframes, Unicode and relocated
paths, missing media, multiple archive tabs, unknown properties, failed `.motrack` saves, and older paired
saves that were interrupted. Run the
corpus through the public import/save paths on all three platforms; record the tested Tracker versions
and known gaps instead of making an unqualified claim of compatibility with every Tracker file.
