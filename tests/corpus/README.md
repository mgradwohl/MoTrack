# Tracker compatibility corpus

This is the reproducible reference corpus for [slice A2 (former phase 1)](../../docs/migration-plan.md#implementation-order-and-exit-gates). The sections below were written slice by slice and keep their original wording and counts; [manifest.json](manifest.json) is the current case list (84 cases on 2026-11-28).
It compares MoTrack's importer and coordinate calculations with snapshots produced by the actual OSP
XML loader and `ImageCoordSystem` implementation bundled in the official **Tracker 6.3.5** JAR.
`tools/corpus.py` passes the manifest's reference version to the Java programs in `tools/reference/` in the
`MOTRACK_REFERENCE_VERSION` environment variable; each refuses a JAR of any other version (or a run without
it) and labels its output with the JAR's own `OSPRuntime.VERSION`.

The original report names its verification level `xml_and_coordinate_api`. A separate session probe
uses Tracker's actual application/async-loader lifecycle to open the media-free experiments, an audited image sequence,
and an audited constant-rate movie baseline,
save through Tracker's normal saver and reopen in a fresh Java process. Its report is labeled
`tracker_session_resave`. It checks loaded track classes/names, mass values, step points, clip bounds,
units and coordinate probes before/after Java's own resave, and compares available point-mass/coordinate
data with the independent XML baseline. Independent vectors are checked by their loaded tails,
components and original frame numbers before and after Java resave.

Neither check proves MoTrack `.trk`/`.trz` export, complete model/function parameter fidelity, rendering,
general media decoding, cross-platform Java UI behavior or the required paired-file round trip. A successful
parser or Java-only resave check must never be reported as a complete MoTrack round trip.

Session failures now identify the case, edit mode, save/reopen stage and input filename, while retaining
the original process error as the cause. The Java probe reports its input/stage/wait state and, on the
internal loading deadline, a bounded snapshot of its own event/worker/timer/main thread stacks. It
does not wait for the event thread to produce diagnostics or alter the loader's completion path.
Within the same eight-frame-per-thread bound, it retains up to three OSP/reference application frames
before filling the remaining slots with leading platform frames. A dialog's Tracker caller can sit
below eight Swing frames; retaining that caller helps identify the cause without dismissing a dialog.
A headless Java regression checks buried callers, empty/short/long stacks, duplicates and output size.
The existing private display/home, 256 MB heap, 30-second internal wait and 45-second subprocess limit
remain; failures still fail immediately, without automatic retries. Failure-path tests cover both
stages, process/launch/outer-timeout errors, cleanup and unchanged invocation counts.
On failure, Python also inspects at most 1 MiB of that input without modifying it. A bounded report
records its byte count/hash, XML parse status/root class, short beginning/end excerpts and (for
malformed XML) the parser error and nearby text. Oversized or unavailable inputs are identified
without replacing the original failure. This distinguishes a truncated/malformed resave from a
well-formed file that Tracker's loader rejects; XML validity alone is not compatibility acceptance.
Each escaped string is bounded before JSON serialization, keeping the complete report below 3000
characters without dropping parser metadata when corrupt bytes or Unicode expand into escapes.
Save-stage failures include separate bounded input and resave-output reports, including a missing
or empty output, before temporary-directory cleanup. Reopen failures inspect that same resave as
their input. The original process failure remains the cause in both cases.
This provides evidence for [MoTrack #105](https://github.com/mgradwohl/MoTrack/issues/105). The observed
attachment-reopen timeout was Tracker's bad-file dialog after a zero-byte reference resave.

The pinned loader can call its completion hook from both `checkDone` and `doneAsync`. The reference
harness now admits that hook once per requested load, so a second callback cannot start another
evaluation timer and overwrite the resave while the process exits. Callback counts are retained in
successful reports and repeated callbacks are identified in CI output. The normal application
loader/saver and all scientific comparisons remain in place; the helper also rejects an empty save.
Headless regressions cover duplicate, reentrant and failed callbacks without retrying failed work.
[CI run 42447119293](https://github.com/mgradwohl/MoTrack/actions/runs/42447119293), at reference-fix
revision `e23a2255268757feb9b1e2ce03603228894737d7`, observed two loader callbacks in the save and
reopen stages, including the previously failing attachment cases. Admitting the action once passed
the full application/edited-export suite and all six platform/coverage checks (94.72% combined line
coverage). This fixes the harness's repeated-save lifecycle; it does not patch Tracker's loader or
claim that all upstream save defects are resolved. Current-head CI and review remain merge gates.

A third command, `roundtrip`, adds **limited** MoTrack standard-export cases. The mass case, labeled
`motrack_mass_roundtrip`, changes the first point mass's mass in the real protractor experiment,
saves/reopens native data after removing its input copy, exports `.trk`, opens/resaves/reopens through
Tracker's application, then reimports Tracker's resave in MoTrack. The expected mass is derived from
the committed Java baseline, independently of the native probe's output. A normalized DOM-tree comparison
checks that no other source content changed, including unknown objects, comments and processing instructions.
The loaded mass, classes/names, samples, coordinates and clip are checked against that expected edit.
The second case, `motrack_marks_roundtrip`, moves the first mass's original mark, adds a mark at frame 3,
and replaces the second mass's original mark with one at frame 7. It independently checks image/world
coordinates and Java's loaded manual keyframe lists `{0,3}` and `{7}`, before and after resave. Sparse
frames also exercise OSP's line-oriented array reader: an accidental blank line must not hide later marks.
Two further mark cases delete every mark from the first mass, resave that empty track through Java,
then add its first mark in MoTrack. They verify empty key arrays and newly created frame data in the
actual Tracker loader, saver and native reimport. Empty point masses are allowed; expected samples
and keyframes still have to match exactly.
The vector cases change tails/components, insert/delete samples, clear a vector, then add its first
sample after Java resaves the empty vector. They compare unchanged XML, image-space tails/components,
loaded Java vectors and native reimport. Clip ranges, fixed calibration and length labels have additional
cases described below. Selected/unselected point-mass names have a conservative protractor round trip.
Broader names/dependencies, partly fixed calibration and track-membership edits, media/archive
round trips, desktop export UI and paired saves remain unfinished.

## Real-world library corpus

The cases above are a small set of audited examples and synthetic fixtures. The library corpus adds the
experiments other Tracker users have published in the collections that Tracker's Library Browser loads by
default. It shows which Tracker features real files use and which of those files MoTrack mishandles.
Nothing in it is committed except metadata, hashes and the census report.

| Source ID | Root | Loaded by Tracker as |
| --- | --- | --- |
| `compadre-tracker` | ComPADRE REST record service `osp_tracker.cfm?OSPType=Tracker` | `TFrame` → `LibraryComPADRE.TRACKER_SERVER_TREE` (per-subject queries of the same service) |
| `osp-tracker-library` | `opensourcephysics.github.io/resources/CAB/tracker_library.xml` | `LibraryBrowser.TRACKER_LIBRARY` ("Tracker Home Library") |
| `osp-shared-library` | `opensourcephysics.github.io/resources/CAB/shared_library.xml` | `LibraryBrowser.SHARED_LIBRARY` (community collections) |

[library-manifest.json](library-manifest.json) has one entry for each distinct downloadable Tracker file
(`.trz`, `.trk`, or a `.zip` that contains a `.trk`). Each entry records:

- a stable ID, the source URL, the original file name, the byte count and the SHA-256;
- the title, authors, subjects and information URL;
- the source's rights or license statement, copied verbatim and not interpreted;
- the collection paths or ComPADRE record details, the number of projects and the discovery date.

A byte-identical file listed again keeps its first ID, and later copies name it in `duplicate_of`.
ComPADRE documents are kept whatever their attachment type. `compadre.library_browser_records` lists the
records whose Library Browser entry opens each document under OSP's own selection rules; it is empty for
documents Tracker cannot reach ([#213](https://github.com/mgradwohl/MoTrack/issues/213)).

The manifest has three more lists:

- `sources[].skipped`: collections that could not be read, or that point at hosts outside the allowlist.
- `excluded`: candidates that failed to download, or archives without a project.
- `withdrawn`: entries that are no longer listed upstream.

```sh
python tools/corpus.py discover-library [--source ID] [--redownload]   # refresh the manifest (network)
python tools/corpus.py fetch-library [--source ID]                     # download missing pins, verify all
python tools/corpus.py verify-library                                  # offline verification
python tools/corpus.py library-projects                                # every project as a private .trk + index.json
python tools/corpus.py library-census --probe build/dev/motrack_corpus_probe [--java JAVA] [--jobs N] [--check]
```

Downloads go to the ignored `<cache>/library/files/<id>-<first 12 SHA-256 digits>.<ext>`, which `--cache`
places with the other reference downloads. Content-addressed names keep a stale or restored cache from
blocking a re-pinned file:

- `fetch-library` deletes a cached copy whose bytes do not match its pin and downloads it again; new bytes
  are published only after they match.
- A verified copy under an older name is adopted without a download.
- Every file the manifest no longer names, including partial downloads, is pruned.

A refresh reuses a verified pin when its URL and listed size are unchanged. Otherwise it downloads to a
staging name. If that download fails, the previous verified pin is kept.

**Request limits:**

- Requests are made one at a time, at least one second apart, with the generic user agent `MoTrack-corpus/1.0`.
- Throttling (429), 5xx and network or TLS errors, including errors while reading the body, are retried
  three times with exponential backoff.
- Size caps are 64 MiB per file, 1.5 GiB in total and 16 MiB per metadata response.
- Every request must be plain HTTPS. Every redirect hop is checked against the hosts that request may reach;
  for file downloads, that is only the download allowlist.
- Experiment files come only from `www.compadre.org`, `opensourcephysics.github.io` and `iwant2study.org`.
  Metadata may also come from `api.github.com`, for the OSP resources license, and from the Shared Library's
  other collection hosts.
- `robots.txt` was checked on 2026-11-21. ComPADRE disallows only its user, groups, workflow and `physlets2`/`physlets3`/`pqp2` paths, which the corpus does not request. `iwant2study.org` allows all crawlers, and
  `opensourcephysics.github.io` has no `robots.txt`.

**Untrusted files:**

- Archives are read member by member with the 32 MiB XML bound, and member names never become paths.
  macOS AppleDouble companions (`__MACOSX/…` and `._name`) are not projects; the census counts them under
  `(appledouble)`.
- An archive that Python cannot read is recorded as that experiment's `archive_error`, naming its ID and
  cached path, and the census continues.
- `TrackerReference` instantiates no saved class except `ImageCoordSystem`.
- XML with document type or entity declarations is refused.
- Nothing downloaded is executed. The probes and Java run on private copies with offscreen Qt and a private Java home.

**Rights:**

- ComPADRE statements come from each item's detail page.
- Files hosted on `opensourcephysics.github.io` carry the heading of the license file of the
  `OpenSourcePhysics/resources` repository.
- `iwant2study.org` entries have none, because its listing publishes no statement.
- The corpus fetches files only for local testing and never redistributes them. Some experiments are also in
  [`samples/`](../../samples/README.md), after their own checks, with their licenses.

The census ([library-census.json](library-census.json)) records the following:

- **Per experiment:** the archive member types and the number of tabs (TrackerPanel projects, plus the tabs
  a tabset lists).
- **Per project:** the root class, `semantic_version`/`version`, track classes, models, data functions,
  video class and file type, filters, reference frame, Data Tool tabs and custom views. These fields are
  read structurally from the XML.
- **MoTrack's desktop open path, per platform:** `motrack_corpus_probe --open` runs the bounded archive
  reader, opens every member, resolves media and indexes movies. The result is `opened`, `rejected`,
  `crashed` (memory error, signal or Windows exception) or `timed_out`.
- **With `--java`:** the pinned Tracker 6.3.5 XML/coordinate reference (`TrackerReference.java`, as in
  `corpus.py reference`) compared with MoTrack's import snapshot of each project.

The census is a report, not acceptance evidence.

`--check` regenerates the report and fails on any difference, with two exceptions:

- A platform with no committed native results publishes them instead. They are written to
  `<cache>/library/library-census.json`, which CI uploads, so the maintainer can commit them as that platform's
  baseline.
- Experiments listed under the manifest's `known_issues` are compared only by their marker, for defects
  whose outcome is undefined behaviour and may differ between runs. The list is empty now: it held the 12
  experiments affected by #211 until that fix landed (#295). The mechanism stays for future undefined-behaviour
  defects.

Give `--check` the same options the committed census was recorded with; a census recorded with `--java`
cannot be checked without it.

A fix for #212, #224 or #229, or any change to MoTrack's open path, changes the committed results. Regenerate
the census locally on Windows with `--java` in the same PR, run the workflow once for the `linux` results, and
drop fixed experiments from `known_issues`.

`corpus_library.library_projects(manifest, cache)` and the `library-projects` index give each project's
experiment ID, archive member, private path, size and SHA-256, so corpus oracles such as A1's O1/O2 checks
can run over every library file without touching the archives.

[library-corpus.yml](../../.github/workflows/library-corpus.yml) runs monthly and on manual dispatch, so it
does not fetch about 0.83 GB from the source hosts every week:

1. It runs the unit tests.
2. It restores the most recent download cache with the SHA-pinned `actions/cache`.
3. It fetches and verifies the pins, which also prunes unpinned files. Whenever the set of verified files
   changed, it saves a new cache entry, even after a partial fetch.
4. It builds the probe and runs `library-census --check` with Java 17.
5. It uploads the regenerated census.

Ordinary PR CI runs only the network-free unit tests in `test_corpus_library.py`.

Findings from the first census:

- [#211](https://github.com/mgradwohl/MoTrack/issues/211) (fixed by #269 in #295): movie indexing wrote past
  the converted frame buffer for H.264 widths that are not multiples of 16. The Windows debug CRT reported heap
  corruption and Linux glibc aborted on four files. All 12 affected experiments now open.
- [#212](https://github.com/mgradwohl/MoTrack/issues/212): archives that Tracker's own export filled with
  absolute-path members, or that contain macOS `Icon\r` or `__MACOSX/._*.trk` AppleDouble files, are rejected as a whole.
  The census excludes AppleDouble files from project and tab counts, which leaves 11 experiments with 2–4
  real projects and 507 TrackerPanel projects.
- [#213](https://github.com/mgradwohl/MoTrack/issues/213): Tracker's Library Browser cannot reach ComPADRE
  `Source Code` TRZ attachments (OSP reference defect).
- [#224](https://github.com/mgradwohl/MoTrack/issues/224): `.zip` experiments open in Tracker but were rejected
  by extension. Renamed to `.trz`, all 33 opened. MoTrack now opens a `.zip` like a `.trz`, and the census
  probes each `.zip` directly instead of retrying it under a `.trz` name.
- [#229](https://github.com/mgradwohl/MoTrack/issues/229): a Tracker 4.88 step saved as `NaN` rejected the whole
  experiment. A point-mass step is now ignored, as in Tracker (fixed by #495); a vector step is still refused.
- [#196](https://github.com/mgradwohl/MoTrack/issues/196): a track name with control characters that XML
  forbids is accepted by OSP's line reader but rejected by MoTrack's QDom importer.
- [#150](https://github.com/mgradwohl/MoTrack/issues/150): one published `.trk` is a `TFrame` tabset. MoTrack now reads it, but its only entry names an archive member (`Bungeemodelenergy.trz!/Bungeemodelenergy.trk`, [#325](https://github.com/mgradwohl/MoTrack/issues/325)), and the census cache does not keep the archive beside it.
- All 14 projects where Java and MoTrack differ use a moving reference frame (`referenceframe`, #148). MoTrack
  returns no world coordinates for them, while the XML/coordinate reference evaluates only the static
  `ImageCoordSystem` and ignores the frame. Neither result is Tracker's displayed value.
- The Shared Library lists one `.trk` that is not a Tracker file (a JaCoB simulation). Java and MoTrack
  both refuse it, which is correct.
- The Shared Library collections "LivePhoto Videos", "NTNU Videos" and "University of Cincinnati" list no
  Tracker files.

The committed census holds two native baselines. The `windows` baseline was generated locally on Windows 11
with the `dev` (debug) build. The `linux` baseline comes from the workflow's validation run
[44986545856](https://github.com/mgradwohl/MoTrack/actions/runs/44986545856) on Ubuntu 24.04 with the pinned
toolchain from `tools/toolchain.env` (Clang 23, GCC 14 libstdc++, Qt 6.8.3). All 492 experiments give the
same outcome on both platforms. macOS has no baseline. Before the #211 fix, the first
validation run ([44978631660](https://github.com/mgradwohl/MoTrack/actions/runs/44978631660)) showed why
undefined behaviour needs `known_issues`: Windows' debug CRT stopped all 12 affected experiments, while
Linux glibc aborted on four (`double free or corruption`) and opened the rest.

The `windows` rows were regenerated on 2026-12-10 and the `linux` rows on 2026-12-11, both after #229's fix for steps
without a position (#495, #321), which opens both `RVhimnokkinematics01` experiments. The platforms now agree. The Java
reference drops a point-mass step whose x or y is NaN or missing, as Tracker's `PointMass.refreshData` does, so both
experiments match it too. An infinite coordinate would show as `differs`: Tracker keeps that step, and MoTrack
deliberately ignores it.

<!-- library-census:start -->

Generated from manifest refresh 2026-11-21 by `python tools/corpus.py library-census`; see `library-census.json` for every experiment.

| Census | Result |
| --- | --- |
| Experiments / projects (TrackerPanel) / bytes | 492 / 510 (507) / 783,645,678 |
| Tracker versions (projects) | 5.0.0 (57), 4.87 (55), 4.91 (47), 4.85 (45), 4.92 (42), 4.80 (32), (not recorded) (31), 6.1.6 (27), … 34 more |
| Track classes (projects using) | CoordAxes (506), TapeMeasure (459), PointMass (430), DynamicParticle (206), AnalyticParticle (75), Calibration (39), LineProfile (34), Protractor (28), DynamicParticlePolar (24), CenterOfMass (12), PerspectiveTrack (5), Vector (4), … 6 more |
| Video classes (projects) | xuggle.XuggleVideo (398), ImageVideo (95), (none) (8), gif.GifVideo (7), quicktime.QTVideo (2) |
| Video file types (projects) | mp4 (371), jpg (89), mov (23), (none) (8), gif (7), png (6), avi (2), flv (2), … 1 more |
| Video filters (projects) | RotateFilter (6), DeinterlaceFilter (5), GhostFilter (3), PerspectiveFilter (3), BrightnessFilter (2), BaselineFilter (1) |
| Models (projects) | DynamicParticle (206), AnalyticParticle (75), DynamicParticlePolar (24), DynamicSystem (1), ParticleDataTrack (1) |
| Data functions | 1057 in 133 projects |
| Archive member types (experiments) | trk (492), html (295), png (295), mp4 (245), pdf (77), jpg (63), mov (13), docx (8), … 13 more |
| Tabs per experiment (experiments) | 1 (480), 2 (6), 3 (3), 4 (2), 0 (1) |
| MoTrack desktop open, linux (experiments) | opened (489), rejected (3) |
| MoTrack open failures, linux (excluding known issues) | Invalid Tracker XML at line 10: No OSP root object in the first 10 lines. (1), No Tracker project in this archive could be read. CM_Breaklookang_analysis_CM_Breaklookang.trk: Invalid Tracker XML at line 753: The document is not valid UTF-8. It reads as Windows-1252 text, which Tracker's File &gt; Export &gt; Tracker file writes on some systems. Convert the file to UTF-8, for example (1), No file listed in this Tracker tabset could be opened (Bungeemodelenergy.trz!/Bungeemodelenergy.trk: not found). (1) |
| Unsupported tracks reported, linux (experiments) | CoordAxes (488), TapeMeasure (452), DynamicParticle (202), AnalyticParticle (75), Calibration (39), LineProfile (34), Protractor (28), DynamicParticlePolar (24), CenterOfMass (11), PerspectiveTrack (5), … 6 more |
| MoTrack desktop open, windows (experiments) | opened (489), rejected (3) |
| MoTrack open failures, windows (excluding known issues) | Invalid Tracker XML at line 10: No OSP root object in the first 10 lines. (1), No Tracker project in this archive could be read. CM_Breaklookang_analysis_CM_Breaklookang.trk: Invalid Tracker XML at line 753: The document is not valid UTF-8. It reads as Windows-1252 text, which Tracker's File &gt; Export &gt; Tracker file writes on some systems. Convert the file to UTF-8, for example (1), No file listed in this Tracker tabset could be opened (Bungeemodelenergy.trz!/Bungeemodelenergy.trk: not found). (1) |
| Unsupported tracks reported, windows (experiments) | CoordAxes (488), TapeMeasure (452), DynamicParticle (202), AnalyticParticle (75), Calibration (39), LineProfile (34), Protractor (28), DynamicParticlePolar (24), CenterOfMass (11), PerspectiveTrack (5), … 6 more |
| Java 6.3.5 XML/coordinate vs MoTrack import (projects) | match (493), differs (14), both_rejected (2), native_rejected (1) |

<!-- library-census:end -->

## Sources and cases

[manifest.json](manifest.json) pins each upstream URL, byte count and SHA-256, the upstream revision,
recorded producing Tracker version, relevant requirement IDs and known features. Examples and the
reference JAR are downloaded unchanged into ignored `.dev-tools/tracker-reference`; they are not
vendored. The manifest links the upstream license and records the unaudited media-redistribution limit.
The fourth case is a small committed synthetic fixture authored by Tracker 6.3.5's own serializers using
[VectorFixture.java](../../tools/reference/VectorFixture.java), with LF-normalized bytes and a pinned
checksum. Its expected snapshot comes from the Java reference, never from MoTrack. Local fixtures are
verified in place and restricted to this corpus's `fixtures` directory; they are never fetched or replaced.
The fifth case uses [KeyedCalibrationFixture.java](../../tools/reference/KeyedCalibrationFixture.java)
to author a varying coordinate system and point-mass samples at calibration-key boundaries. Its bytes
are likewise pinned and reproducible; expected values come only from the Java reference.

| Case | Producing version | Checked imported content | Unsupported content retained in the source fixture |
| --- | --- | --- | --- |
| Ball toss | 5.1.5 | Eleven marks at frames 2–12, mass, clip bounds/time origin and world coordinates | Tape measure, display settings and archive media |
| Protractor | 6.0.7 | Two named point masses, their marks/calibration; mass-value and mark edits through the standard round-trip runner | Protractor and its saved settings |
| Independent vectors (synthetic) | 6.3.5 | Two independent vectors, sparse frames, a zero vector, nonuniform scale; actual Java session resave | Track colors/footprints and coordinate axes |
| Keyed calibration (synthetic) | 6.3.5 | Origin, rotation and nonuniform scale vary at frames 0/4/9; marks before and at each transition; import and Java session resave | Coordinate axes and display settings |
| Center of mass (synthetic) | 6.3.5 | Two unequal point masses at sparse frames; independently expected constituent names, total mass and weighted image/world positions in the Java session | Native center-of-mass editing/evaluation and moving reference frames |
| Vector sum (synthetic) | 6.3.5 | Two named vectors and independent sums including zero/missing frames expose a pinned 6.3.5 member-initialization defect; explicitly classified failure, not accepted compatibility | Native dependent-vector evaluation/editing and safe standard-file handling |
| Plot guests (synthetic) | 6.3.5 | Three point masses with sparse marks/nonuniform calibration; two plots with ordered C/B and B comparisons; native reference index and actual Java session resave | Native comparison-plot UI and safe standard rename export |
| Model dependencies (synthetic) | 6.3.5 | A named booster, two Cartesian particles and their system; independent static positions, component masses and center across Java resave; native source-reference index | Native models/solvers, polar/interacting dynamics and edited model export |
| Dynamic sine | 5.1.2 | Clip and calibration; dynamic particle is reported as unsupported | Model parameters, functions and plot settings |

The probe reads the `.trk` member selected by the manifest from BallToss's `.trz`. It does not exercise
MoTrack's archive extractor, so the existing archive/workspace tests remain necessary. No archive member
paths are extracted by the corpus script. Add genuine multi-tab archives, upstream vector examples/dependent vectors,
current 6.3.5 features, partly fixed/reference-frame calibration, media/timing cases and failure cases next.

The executable's SHA-256 is verified and its runtime version reports 6.3.5. The June 22, 2026 upstream
commit is recorded as a **source candidate**, not a verified binary-to-source mapping. Full source and
dependency provenance, the complete requirement inventory and media/archived-session loading remain phase-1 work.
Initial snapshots were generated on Windows with Eclipse Temurin 17.0.21+9; CI repeats the reference
calculation using its Java 17 JDK on Linux. No Java runtime is added to the MoTrack application.


The saved-view baseline visits each customized table through Tracker's normal selection/refresh path,
waits for populated column names, and restores its original selection before taking snapshots. Reports
explicitly label this preparation. An immediate unvisited protractor resave on pinned Tracker 6.3.5
was observed to write null column slots and lose the angle column on reopen. The runner does not
accept that loss as the expected result or change the original-file expectations. This visited-view
case does **not** establish fidelity for an immediate unvisited Tracker resave. Hidden customized
tables and that upstream save behavior still need separate acceptance/handling before full parity.

## Run the checks

Activate the usual MoTrack development environment and build with testing enabled. The ordinary
`coverage` preset builds the test-only `motrack_corpus_probe` target.

```sh
python tools/corpus.py fetch
python tools/corpus.py verify
python tools/corpus.py check --probe build/coverage/motrack_corpus_probe
python tools/corpus.py reference --java /path/to/jdk-17/bin/java
python tools/corpus.py session --java /path/to/jdk-17/bin/java
python tools/corpus.py roundtrip --probe build/coverage/motrack_corpus_probe --java /path/to/jdk-17/bin/java
python tools/corpus.py compose-check --probe build/coverage/motrack_corpus_probe
python tools/corpus.py native-check --probe build/coverage/motrack_corpus_probe
python tools/corpus.py resave-check --probe build/coverage/motrack_corpus_probe   # after session
python tools/corpus.py state-oracle --java /path/to/jdk-17/bin/java
python tools/corpus.py state-check --probe build/coverage/motrack_corpus_probe
python tools/corpus.py expression-oracle --java /path/to/jdk-17/bin/java
python tools/corpus.py xml-oracle --probe build/coverage/motrack_corpus_probe --java /path/to/jdk-17/bin/java
python tools/corpus.py ode-oracle --java /path/to/jdk-17/bin/java
python tools/corpus.py sampling-oracle --java /path/to/jdk-17/bin/java
python tools/corpus.py motion-oracle --java /path/to/jdk-17/bin/java
python tools/corpus.py analysis-oracle --java /path/to/jdk-17/bin/java
python tools/corpus.py filter-oracle --java /path/to/jdk-17/bin/java
python tools/corpus.py fit-oracle --java /path/to/jdk-17/bin/java
python tools/corpus.py library-oracle --probe build/coverage/motrack_corpus_probe --java /path/to/jdk-17/bin/java
python -m unittest discover -s tests -p 'test_corpus*.py'
```

`library-oracle` compares the [library collection model](../../docs/library-collections.md) with the pinned
OSP `Library` classes.

`compose-check` compares the descriptor composition ([design](../../docs/tracker-document.md)), which production
export uses since slice B2.4b, with B1's composition, which stays only as this comparison until B3, without Java:
every edit of
[`compose_scenarios.hpp`](../compose_scenarios.hpp) on every case (`motrack_corpus_probe --compose-scenarios`), then
every MoTrack export of the round trip whose input exists without Tracker. The two must make the same decision, with
the same bytes where both export, or the command fails; refusals may give another reason, which the summary counts. `roundtrip` makes the same
comparison of its own exports, including those of Tracker-authored inputs (`first-mark`, `first-vector`,
`clip-boundary`). With `MOTRACK_COMPOSE_REPORT` naming a file, the probe appends one JSON line per composition.
`compose-check` writes its exports to a temporary directory under the checkout's `build` directory, never into the
cache, and is a required step of the CI build on Linux, macOS and Windows; `roundtrip` runs on Linux CI.

`native-check` proves that MoTrack reads Tracker files and keeps every value in a `.motrack` file. It needs no Java and
writes no Tracker file. It is a required CI step on Linux, macOS and Windows. For every case, once without an edit and
once for each edit in `NATIVE_EDITS` of [`corpus_native.py`](../../tools/corpus_native.py):

1. The probe opens the file as the application does and makes the edit
   ([`corpus_edits.cpp`](../corpus_edits.cpp)). It undoes every step, which must give the original project, and redoes
   every step, which must give the edited project.
2. It saves the project with the application's own save and reads it back. A project from an archive is saved with all
   its experiments, and its first experiment is also saved alone.
3. The check deletes the Tracker file and moves the folder. A second process opens the saved projects. Every value must
   be the one that was saved, digit by digit.
4. The check compares the result with the expected values of the corpus, which do not come from MoTrack: marks,
   vectors, clip, calibration, tracks, selected track, references between tracks, key frames, frame times, media
   contents, and the original Tracker bytes.

The check fails if a case is missing, or if the probe knows an edit that no case has. To check another native format,
add it to `nativeFormat` in the probe and to `NATIVE_FORMATS`.

`resave-check` proves that MoTrack reads what Tracker itself writes. `session` keeps every file that Tracker saved, and
two tabsets that Tracker saved, under `reports/tracker-output` in the cache. `resave-check` reads them with MoTrack and
compares them with the expected values, also the selected track and the key frames that Tracker wrote. At least one
point mass must have key frames. It needs no Java, but it needs the output of a `session` run with the same
manifest, and fails without it. CI runs it on Linux.

Every export of the round trip also takes the **native route** (O5, slice B2.5;
[design](../../docs/tracker-document.md#5-oracles-and-tests)): the probe saves the document as native version 7
beside its native file, reopens it, requires the same typed state and exports again, and the two exports must hold
the same bytes, or be refused with the same message. A paired save reopens the pair's own version-7 companion
instead, and the archive-group modes compare the export from separate companions with the export after the group
envelope is reopened. The probe makes the check in every export command, so `compose-check` and `roundtrip` both
fail on a difference; with `MOTRACK_NATIVE_ROUTE_REPORT` naming a file it appends one JSON line per route, which
`roundtrip` summarizes.

`filter-oracle` runs the pinned OSP [video filters](../../docs/video-filters.md) on synthetic frames and compares
the result with `tests/science/video-filter-reference.json` exactly; `--record` replaces the fixture for review.

`state-oracle` dumps every case as Tracker's application loader leaves it (Linux with Xvfb) and diffs the
committed [loaded-state dumps](state) and the [known-defect registry](known-defects.json); `state-check`
compares MoTrack's modeled subset with those dumps on any platform without Java and requires its gaps to equal
the committed [gap baseline](state-gaps.json). The
[oracle-dump guide](../../docs/oracle-dumps.md) defines the schema, tolerances, registry and gaps.

`expression-oracle` is a kernel oracle rather than a corpus case: it reruns
[`ExpressionOracle.java`](../../tools/reference/ExpressionOracle.java) with the pinned JAR in a temporary
Java home and compares the result with
[`expression-reference.json`](../science/expression-reference.json) under the rules in the
[expression engine notes](../../docs/expression-engine.md#kernel-oracle). `--record` rewrites that fixture
for review. The C++ tests read the committed fixture and need no Java.

`xml-oracle` runs oracles O1 and O2 of the [OSP XMLControl library](../../docs/osp-xmlcontrol.md#oracles):
every case file and XML archive member, the committed fixtures and the synthetic reader fixtures (in four
line-ending variants) are read by the pinned Java `XMLControlElement` and by MoTrack, and both trees must be
identical; each unedited MoTrack render must reproduce its input byte for byte. Archive members are read in
memory and the documents are written to a temporary directory. `--reports PATH` selects where the summary and
any mismatching dumps are written (default `CACHE/reports/xml-oracle`). It runs headless on any platform;
`--o2-only` skips Java and checks only the byte-identical renders, as CI does on Windows and macOS.
Documents MoTrack deliberately refuses (registered reasons only, such as `truncated`) still have their
trees compared with Java's.

`ode-oracle` integrates the [ODE solver kernel](../../docs/ode-solvers.md) test systems with the pinned
OSP classes and compares them with `tests/science/ode-reference.json`, using that kernel's own
per-solver tolerances; `--record` replaces the fixture for review.

`python tools/corpus.py match-oracle --java /path/to/jdk-17/bin/java` runs the pinned `TemplateMatcher` on the
[template-matching kernel](../../docs/template-matching.md)'s synthetic scenes and compares the result with
`tests/science/match-reference.json` (exactly, except 1D positions within 1e-9 px); `--record` replaces the
fixture for review.

`sampling-oracle` measures the [image sampling kernel](../../docs/image-sampling.md) frames with the pinned
`RGBStep`/`LineProfileStep` classes and compares them with `tests/science/sampling-reference.json`: exactly,
except tilted profiles within 10⁻⁹. `--record` replaces the fixture for review.

`motion-oracle` runs the [motion kernel](../../docs/motion-kernels.md) cases with the pinned Tracker
derivative and filter classes and compares them with `tests/science/motion-reference.json`, exactly except
for the Butterworth cases, OSP's test function and the FilterSelfTest metrics, which use JDK intrinsics;
`--record` replaces the fixture for review.

`analysis-oracle` is a kernel oracle rather than a corpus case: it runs the Data Tool analysis cases of
[`AnalysisOracle.java`](../../tools/reference/AnalysisOracle.java) with the pinned JAR in a temporary Java
home and compares them with [`analysis-reference.json`](../science/analysis-reference.json) under the
tolerances in the [data analysis kernel notes](../../docs/data-analysis-kernels.md#floating-point-and-the-java-oracle);
`--record` rewrites that fixture for review. The C++ tests read the committed fixture and need no Java.

`fit-oracle` runs the [curve-fit kernel](../../docs/curve-fitting.md) cases through the pinned OSP Data Tool
classes (`tools/reference/FitOracle.java`) in a temporary Java home and compares the result with
`tests/science/fit-reference.json` under that kernel's agreement classes; `--record` replaces the fixture
for review. The C++ tests read the committed fixture and need no Java.

On Windows, use `build/coverage/motrack_corpus_probe.exe` and the path to `java.exe`. Python 3.10 or newer
is supported. The reference command uses Java source-file mode and therefore needs a JDK, not just a
JRE. The first `fetch` needs network access; later checks are offline against verified cached files.
`--cache PATH` changes the cache location. The reference JVM uses a private home inside that cache for
any preferences or helper files. Downloads have time/size limits, subprocesses have a timeout
and the Java heap is bounded. A corrupt existing cache entry is reported and preserved, never silently
replaced or treated as success.

The `session` and `roundtrip` commands require Linux with Xvfb installed and compile their helpers with
the adjacent JDK `javac`. It starts and owns a new Xvfb server using `-displayfd` to allocate its display;
Java always uses that display, even when the contributor already has a desktop `DISPLAY`. The runner
terminates only its own server on success or failure, with bounded startup/shutdown waits. It refuses
to run on Windows. CI's Ubuntu runner supplies Xvfb and Java 17. WSLg mounts `/tmp/.X11-unix`
read-only, where the default server never becomes ready; pass `--xvfb-abstract-socket` (also to
`state-oracle`) to add `-nolisten unix`, so the private server listens only on Linux's abstract socket.
Each case gets a fresh private Java home
and output directory. Save and reopen each get a fresh JVM/private home, a 30-second loader
deadline inside the 45-second subprocess limit, and a 256 MiB heap. This avoids collisions between
Tracker's static drawing/snapping registries when distinct application windows reuse panel IDs.
Snapshots must agree before saving, immediately after saving, and after the separate process reopens. Temporary compiled classes,
preferences and Java-resaved experiments are removed on success or failure, except the copies that a successful
`session` run keeps for `resave-check`; successful comparison
reports remain under the cache's `reports` directory. MoTrack itself does not use Java at runtime.

The protractor manifest independently records its selected `mass B`, plot/table selections for all
four view choosers, and the packed selection string from the pinned original XML. The session helper
reads the live selected track objects and the normal serializer's packed representation. These must
match the manifest as well as each other across load/save/reopen, including the existing mass/mark/unit
export cases. Regression checks reject consistently wrong or missing targets, not only resave drift.
Saved-view checks also require the protractor's customized table to belong to `protractor A`, while
its selected table remains `mass B`. The visible columns are ordered `t`, theta; number-format patterns
are checked for time, angle, step and frame. The dynamic-sine plot belongs to `model A`, with time on
x, position y on y, and axes unlinked. Expectations are transcribed from the pinned original XML,
not generated by the native importer or copied from the new session output. The helper serializes
live loaded views without instantiating their nested XML objects. Owner groups and per-column format
rows are normalized by key because their storage order is not semantic; visible columns, plots and
guest lists retain their order. A consistently wrong owner, column, format, selection or axis choice
fails independently of the resave comparison. Transient auto-scaled ranges and rendering are outside
this snapshot. Nonempty dataset indices/plot guests, attachments and further dependent-track cases
remain prerequisites for the corresponding standard-file rename exports.

The session helper shows and seeks each loaded frame on that private display, allowing Tracker's
normal draw-driven particle-model evaluation to run. It observes the expected model steps before
snapshotting, within the existing deadline; it does not assume the XML-load callback means models
have already populated their cached steps.

CI compares native imports on Windows, macOS and Linux after ordinary coverage collection, and runs
both Java baseline probes early on Linux. The edited standard round trip runs on Linux after the
native build. Corpus checks do not inflate the production coverage claim.

## Review and extend baselines

The checked-in [expected snapshots](expected) were generated by the pinned Java reference, independently
of MoTrack's parser. Compare all object keys and list membership. Names, unsupported type names and frame
identities must match exactly; floating-point values use manifest tolerances of `1e-10` absolute and
`1e-12` relative for these coordinate cases. Missing values remain null, and nonfinite values fail.
These tolerances are not a universal rule for future fits, tracking or model solvers.

To deliberately regenerate snapshots for review:

```sh
python tools/corpus.py reference --java /path/to/jdk-17/bin/java --record
```

Inspect the diff and explain every change; CI never records or silently updates a baseline. Keep the
reference version and source-file checksums pinned. Add provenance, expected behavior and requirement
coverage with each case. Never regenerate from MoTrack's output to make a failing comparison pass.

Extend the mass/mark/vector tests to every editable type and operation, media, archives and paired-save
failures. Preservation of unsupported objects and other archive tabs remains mandatory. The writer's
mass, framedata and keyFrames properties follow the pinned upstream [PointMass loader](https://github.com/OpenSourcePhysics/tracker/blob/020692a3d23781763dd8a7a19d73bf004c3faefe/src/org/opensourcephysics/cabrillo/tracker/PointMass.java);
the actual 6.3.5 application check, not source inspection alone, determines acceptance.

The vector fixture can be regenerated to a **fresh temporary path** with a Java 17 JDK:

```sh
java -Djava.awt.headless=true -Xmx256m --class-path .dev-tools/tracker-reference/tracker-6.3.5.jar tools/reference/VectorFixture.java /temporary/path/independent-vectors.trk
```

Compare its bytes/hash with the committed fixture; the generator refuses to overwrite an existing file.
The `roundtrip` command additionally exercises `vectors`, `empty-vectors` and `first-vector` exports
through native save/reopen and separate Tracker application processes.

The `clip` case trims that fixture to frames 2 through 8 with stride 2. Its independent oracle changes
only the three range properties and the coordinate probe frame numbers; fixed calibration and all
vector samples remain unchanged, including samples outside the selected steps. Full-tree comparison
rejects unrelated changes before actual Tracker load/save/reopen and native reimport. Clip timing,
media-backed clips and legacy frame-shift handling remain outside this writer slice. The media-free
frame limit and loader arithmetic are checked against the pinned 6.3.5 JAR, not assumed from current OSP source.
The `clip-boundary` case separately uses a Java-authored axes-only document and selects the single
frame 500000. It exercises the same native persistence/export and actual-application save/reopen path
at Tracker's media-free upper boundary. It retains the existing 256 MiB Java heap and process timeouts;
no measurement/model arrays or long clip-step loops are needed for this boundary case.

The `snap-origin` and `snap-vector` cases instead verify rejected exports leave an existing destination
unchanged. Java independently authors the same near-target geometry, then its actual application must
demonstrate the expected first-draw snap and retain that snapped geometry through save/reopen. These are
explicit rejection tests, not successful native exports or relaxed comparisons of requested geometry.

The `calibration` case changes the vector fixture's existing fixed origin to (100, 120), rotation to
90 degrees and scale to (4, 8) image pixels per world unit. The independent inverse-transform oracle
maps image (13.5, 17.25) to world (12.84375, 21.625); Java's coordinate API and application must agree
before and after resave. All vector image positions/components and unrelated XML remain unchanged.
Native tests additionally exercise undo/redo, native reopen, locked/unsupported coordinate modes,
nonfinite/singular transforms and destination preservation. Partly fixed/moving system export remains pending.

Vector session snapshots compare the scientific tip/tail positions and independently expected
tail/components. Transient drag handles and display points are excluded: Tracker does not serialize
them, and an automatic snap can leave the drag handle at its old location until a fresh reload.
The numerical tolerance and checks on all saved vector geometry remain unchanged.

The `length-unit` case changes only the calibration command's label to micro-metres (`µm`), with no
scale or geometry change. Full XML preservation and native/Java snapshots check that label explicitly,
including after Java resave and native reimport. The Java snapshots now include length and mass labels;
the four baselines were regenerated from the pinned Java reference with all prior values unchanged.
Tracker's omitted length label is explicitly recorded as `m` for the vector session; Java materializes
that default on save, while the original native import still represents an absent label as empty.

The XML reference uses Tracker's normal resource-path reader. OSP's alternate `File` constructor uses
the platform default charset and misdecodes UTF-8 on Java 17 Windows; a bounded comparison confirmed
that the resource reader preserves the micro sign without changing VM-wide encoding settings. Native
string writes use CDATA rather than entities, matching OSP's string reader. Edited unit properties with
comments or processing instructions reject without replacing a file because OSP requires an adjacent
CDATA/property terminator; preserving an intervening comment can make its reader hang.
The actual application round trip remains the final acceptance gate; this adapter fix alone is not GUI evidence.

The `mass-unit` case changes the real protractor experiment's project label from `kg` to `g` with the
native reversible command. A full-tree XML oracle permits only that string change; native/Java
snapshots must retain every numerical mass, mark, calibration and unrelated object. The runner saves
and reopens the native project, exports `.trk`, loads/saves/reopens it in actual Tracker, then reimports
the Java resave. Native tests also cover Unicode labels, absent/existing properties, interleaved mass
value edits and saved-state undo/redo. This verifies label semantics, not automatic unit conversion or
the unfinished units UI.

The `keyed-calibration` baseline has three fully varying keys: frame 0 has origin (320,240), angle 0,
scale (2,4); frame 4 has origin (100,120), angle 90 degrees, scale (4,8); frame 9 has origin (110,130),
angle -90 degrees, scale (2,8). A mark at image (10,20) maps to world (-155,55) at frames 0/3,
(12.5,22.5) at frames 4/8, and (-13.75,-50) at frame 9 within the unchanged corpus tolerance.
All point-mass session samples now include world coordinates evaluated by the loaded Tracker panel;
the harness checks these against the independent baseline before save, after save and after reopening.
Matching wrong values across all three stages must still fail. This establishes a reference for future
keyed-calibration export, independently of the edited standard-file case below.

Regenerate the fixture only to a fresh temporary path and compare bytes before proposing a baseline change:

```sh
java -Djava.awt.headless=true -Xmx256m --class-path .dev-tools/tracker-reference/tracker-6.3.5.jar tools/reference/KeyedCalibrationFixture.java /temporary/path/keyed-calibration.trk
```

The `keyed-calibration` standard round trip uses three reversible native commands: change frame 4's
scales to (8,16), place its origin at (120,140) with zero rotation, and add a key at frame 3 with origin
(80,90), angle -90 degrees and inherited scales (2,4). All image marks and keys 0/9 remain unchanged.
The independent world-coordinate expectations at image (10,20) become (-17.5,-35) at frame 3 and
(-13.75,7.5) at frames 4/8. A whole-tree XML comparison permits only those key edits/addition, then
native reparse, actual Tracker load/save/reopen and native reimport check the edited scientific values.
The loaded Tracker panel's fixed flags and every calibration key's frame, origin, angle and scale are
also checked against independent constants before and after resave; unchanged mark positions alone
cannot prove that all calibration parameters survived.
Fixed-state changes, key deletion, attachments and reference frames are separate follow-ups;
varying vector coordinates have their own later corpus section. This case must not be reported as full calibration parity.

## Frame shift and duplicate coordinate keys

[FrameDataFixture.java](../../tools/reference/FrameDataFixture.java) authors these two loader cases, and the empty-unit case below, with the pinned
serializers, omitting trailing null array elements as TrackerPanel's saver does. Tracker 6.3.5 writes neither shape,
so each mode makes one documented change to the saved document; expectations come from Tracker, never from MoTrack.

- `frame-shift` (#313) adds `frameshift` 2 to a media-free clip of six steps from frame 3. Tracker's application
  loader starts the clip at frame 1 and removes the first two slots of each track's `framedata`. `mass A`'s saved
  [0] [1] [2] [3] [5] [7] load at frames 0, 1, 3 and 5, `single` (only [0], Java length 1) stays at frame 0, `dropped`
  (only [1], length 2) loads nothing, and `vector A`'s [1] [4] leave one sample at frame 2. The coordinate keys at
  frames 0 and 4 do not move, so the mark from saved [5], now at frame 3, uses key 0: image (60, 45) is world
  (-130, 48.75). The mark from saved [7], now at frame 5, uses key 4 (90°, 4 and 8 px per m): (80, 55) is (8.125, 5).
- `duplicate-coords` (#314) renames the key [1] to a second [0] and appends a null [3] after the key [3]. Tracker keeps
  the last [0] (origin (100, 50), scale (5, 10)) and no key at frame 3, so image (10, 20) is world (-18, 3) at every
  frame. Its marks are two frames apart, keeping derivative columns out of this case (#207).

The XML reference applies the same shift (`TrackerReference.droppedSlots`), and the loaded-state dumps come from
Tracker's own loader; MoTrack's [native migration](../../docs/native-format.md#tracker-reading-revisions) of values
saved by its earlier reading is tested with documents that reader wrote. Regenerate each fixture to a fresh path and
compare bytes:

```sh
java -Djava.awt.headless=true -Xmx256m --class-path .dev-tools/tracker-reference/tracker-6.3.5.jar tools/reference/FrameDataFixture.java frame-shift /temporary/path/frame-shift.trk
```

## Empty unit labels

`FrameDataFixture.java`'s `empty-units` mode (#315) saves empty `time_unit` and `mass_unit` strings, which Tracker
6.3.5's saver never writes, beside a media-free clip of five steps, a fixed calibration (origin (320, 240), 2 px per m)
and `mass A` (1.5 kg) with marks at frames 0, 2 and 4. `TrackerPanel.Loader` assigns the mass label as saved, so
Tracker shows no mass unit, but passes the time label to `VideoPanel.setTimeUnit`, which ignores an empty one, so the
time unit stays `s`; the XML reference models that rule (`TrackerReference.timeUnit`). The case's standard round trip
(`native_mass_roundtrip`) multiplies the mass by 2.5, so Tracker reopens MoTrack's export with the empty label kept.

```sh
java -Djava.awt.headless=true -Xmx256m --class-path .dev-tools/tracker-reference/tracker-6.3.5.jar tools/reference/FrameDataFixture.java empty-units /temporary/path/empty-units.trk
```

## Finite velocities and accelerations

[FiniteDerivativesFixture.java](../../tools/reference/FiniteDerivativesFixture.java) authors `finite-derivatives`
(#332) with the pinned serializers: a media-free clip of 16 steps from frame 4 with step size 3, a 30 fps
`StepperClipControl` and a 400 ms start time, a fixed calibration with origin (252.5, 318.75), a 30° angle and 125
and 100 px per m, and a point mass of 0.75 kg with marks at steps 0–7 and 9–15 (step 8, frame 28, is
missing). Its image positions are dyadic polynomials in the step k, x = 100 + 16k + 0.75k² − 0.0625k³ + k⁴/256
and y = 400 − 40k + 2.5k² + 0.03125k³, so the saved marks are exact. Its loaded-state dump is the first whose
finite accelerations are compared: Tracker's own `refreshData` gives velocities at steps 1–6 and 10–14 and
five-point accelerations at steps 2–5 and 11–13, and `state-check` compares them with MoTrack on every platform.

The test suite checks the committed dump against closed forms rather than against a transcription of Tracker.
For a + bk + ck² + dk³ + ek⁴ the stencils give b + 2ck + 3dk² + d + e(4k³ + 4k) px per step and
2c + 6dk + e(12k² + 62/7) px per step²; the step time is (k · 33.333333333333336 · 3 + 400) ms, and world
components undo the calibration. The quartic term separates Tracker's five-point fit from a three-point
difference (12k² + 2) and the five-point central difference (12k²), which agree on a cubic; at step 2 they give
871/896, 121/128 and 15/16 px per step² on x, and the test requires Tracker's. Regenerate the fixture to a fresh
path and compare bytes:

```sh
java -Djava.awt.headless=true -Xmx256m --class-path .dev-tools/tracker-reference/tracker-6.3.5.jar tools/reference/FiniteDerivativesFixture.java /temporary/path/finite-derivatives.trk
```

## Partly fixed calibration export

[MixedCalibrationFixture.java](../../tools/reference/MixedCalibrationFixture.java) uses pinned public
Java setters and serializers to author all six combinations with at least one fixed and one varying
component. Two fresh bounded headless runs reproduced identical fixture bytes. The Java XML/coordinate
baselines were also checked with independent quadrant arithmetic at every sample; no MoTrack output
was used to create them. The original keys are at frames 0/4/9, with image marks (10,20) at 0/3/4/8/9.
Bits 1/2/4 in each case ID mean fixed origin/angle/scale respectively.

The three native commands match the fully varying case: calibrate frame 4 with an eight-pixel x
segment representing one unit, place its axes at (120,140) with zero angle, then place frame 3's axes
at (80,90) with -90 degrees. Fixed-scale cases use scales (8,32) everywhere; varying-scale cases use
(8,16) at frame 4. Fixed origin/angle changes apply globally. If both are fixed (case 3), the final
axes placement changes the existing global settings without adding key 3; the other cases add it.

| Case | Fixed components | Edited world position at frame 4 | Edited world position at frame 9 |
| --- | --- | --- | --- |
| 1 | Origin | (-8.75, 4.375) | (-8.75, -35) |
| 2 | Angle | (-7.5, -13.75) | (-13.75, -50) |
| 3 | Origin and angle | (-4.375, -8.75) | (-8.75, -35) |
| 4 | Scale | (-13.75, 3.75) | (-3.4375, -12.5) |
| 5 | Origin and scale | (-8.75, 2.1875) | (-2.1875, -8.75) |
| 6 | Angle and scale | (-3.75, -13.75) | (-3.4375, -12.5) |

Tracker's loader takes fixed origin/angle from the last key and fixed scale from the first. The writer
checks Java-compatible inverse coefficients using each effective key; unused raw fields cannot replace
that check. Whole-source comparisons permit only independently specified key values/addition and keep
fixed flags, source metadata and all image marks unchanged. Live Java calibration checks expect the
normal serializer's effective values on each key, while native reopening retains its exact raw records.
Native history, numeric boundary tests, all six flags, consistently wrong session snapshots and atomic
rejection of flag changes are covered. Dense-frame work remains bounded; fixed-origin/angle setters
count the full affected range per key instead of only the range after that key.

Acceptance requires normal Tracker load/save/fresh-process reopen and native reimport for every case.
These media-free cases do not cover fixed-state toggles, key deletion, reference frames, varying
vector coordinates, native persistent calibration tools or full standard Save UI. Tracker #12/#13 were
refreshed; MoTrack #78 remains open for the separate two-click placement/endpoint workflow.

## Named center-of-mass reference

`CenterOfMassFixture.java` creates `fixtures/center-of-mass.trk` with the pinned Tracker 6.3.5
serializers. It has no media, three clip frames and two recorded frames (0 and 2). The generator
uses a fresh output path, US locale and LF normalization. Two independent runs reproduced the
7798-byte fixture with SHA-256 `813bc52c54e95ac6034bdb33bccdbaa547f592f4443fa963a5e2159ee00989a2`.
The committed XML/coordinate snapshot was produced by the pinned Java helper, not MoTrack.

Mass A is 2 kg with image points (10,20) and (14,28); mass B is 3 kg with (40,60) and (44,68).
The manifest independently requires member names A/B, total mass 5 kg and weighted image points
(28,44) and (32,52). With origin (20,20), scales (2,4) and zero rotation, the corresponding world
points are (4,-6) and (6,-8). Frame 1 stays unmarked. The actual application helper waits for the
normal draw path to resolve members, then checks these values before/after save and after a fresh
reopen. Missing or consistently wrong membership, total mass, frames or positions must fail.

MoTrack imports the two plain masses and reports the center as unsupported. This is reference
coverage for R08 and named relationships, not native dependent-track implementation or standard
rename/export acceptance. Moving reference frames, nested centers and edited constituent updates
still need their own cases. Run the generator with the same bounded Java settings as the keyed
fixture, substituting `CenterOfMassFixture.java` and a new `.trk` output path.

## Partial native reference index

The protractor case also runs the native probe with `--references`. Its separate
`expected/protractor-references.json` records the original track ordinals and names from the pinned
XML, native point-mass IDs 1/2, and selection targets already verified in the Java session. These
expectations were authored independently of the native index output. They require selected `mass B`
and its plot/table references to target source node 3; axes and the unsupported protractor retain
source identities with no native editable ID. Description text is not treated as a relationship.

This check covers the current partial, read-only index, not standard rename export, full view
settings, attachments or dependent constituents. The runner compares exact paths, names, states and
target lists; it rejects consistently wrong source identities and does not regenerate this expected
file with `reference --record`.

The native read-only reference-index oracle additionally checks nested protractor table selections,
column and format owners, plus the dynamic-sine plot selection and owner. Expected source ordinals
are transcribed from pinned original files, including unsupported source nodes with no native ID.
This does not enable rename export or imply the remaining dependency graph is complete.

## Vector-sum reference

`vector-sum.trk` is authored by [VectorSumFixture.java](../../tools/reference/VectorSumFixture.java)
using the pinned Java APIs, OSP XML controls and Vector FrameData serializer. Two independent vectors
have overlapping marks at frames 0, 2 and 4; only one member is marked at frames 1 and 3. The sum's
cached components are deliberately zero, so an application that fails to resolve its members and
recompute its data must fail even if all three snapshots agree. Fixture generation was reproduced
byte-for-byte in two isolated Java processes; no native output supplies expected values.

Independent expected image-space sums are (10,4), (0,0), (-2,4) at frames 0/2/4. With nonuniform scales
(2,4), zero rotation and image y increasing downward, world components are (5,-1), (0,0), (-1,-1).
The saved tails are (240,260), (280,280), (320,300); no sum sample may exist at frames 1 or 3.
The normal application loader and draw path are exercised before snapshotting. **Tracker 6.3.5 fails
this case:** member names remain pending, the live sum has no members or steps, and its own save writes
an empty member collection. The pinned binary's `VectorSum.Loader` does not reset the inherited
`initialized` flag (unlike `CenterOfMass.Loader`), so normal initialization returns immediately.
The first application run timed out waiting for members; an explicit diagnostic confirmed that state.

The correct independent expectations remain in `session_sums`; the ordinary compatibility validator
rejects the observed result. A separate, version/case-specific known-issue check requires exactly empty
live membership and step data at all three stages and an empty member collection in the actual resaved
XML. All unaffected tracks, units and coordinates must still match. If the defect changes or is fixed,
this check fails for investigation. Reports use `tracker_session_known_issue` with
`compatibility_accepted: false`; CI prints **KNOWN TRACKER DEFECT**, never a passed round trip. This
case cannot serve as native export acceptance and the harness does not repair the Java objects.

This establishes a compatibility blocker, not native vector-sum editing or export acceptance. Duplicate
member names, nested sums, attachment/snapping relationships and edited dependencies remain. Run
`VectorSumFixture.java` with the same bounded Java settings as the other fixture generators and a
fresh temporary output path; do not overwrite a pinned fixture or bless changed expectations.

## Native constituent reference index

Independent source-index expectations for `center-of-mass` and `vector-sum` identify axes at node 0,
the two native base tracks at nodes 1/2 (IDs 1/2), and the unsupported dependent track at node 3.
The selected-track reference targets node 3 and both serialized constituent slots target nodes 1/2.
These expectations are transcribed from the pinned originals, not regenerated from the native probe.
They validate read-only preservation metadata, not dependent-track evaluation or standard rename export.
In particular, the vector-sum index can correctly describe its source while the real Tracker application
still fails to restore the relationship. Native tests cover cross-type names, duplicates, unclassified
same-named classes, malformed/oversized lists, shared resource bounds and native edit/undo/save/reopen.

## Plot comparison reference

[PlotGuestsFixture.java](../../tools/reference/PlotGuestsFixture.java) authors the geometry with real
Tracker point-mass/coordinate serializers and the view control structure with OSP's public XML API.
It does not construct live GUI views or claim GUI authoring. The application-session test subsequently
uses the normal loader, saver and fresh-process reopen without repairing loaded views. Two fresh,
bounded headless generator processes produced identical LF-normalized bytes; the manifest pins them.
Use the same Java invocation/settings as the other generators with a fresh output path.

The selected plot owner is mass A. Plot 0 displays x against t with guests mass C then mass B; plot 1
displays y against t with mass B only. Manifest expectations independently transcribe these names,
order, variables and linked-axis flag. The existing live-view serializer check must retain them before
saving, after saving and after reopening; consistently lost/reordered guests cannot pass. The separate
Java XML/coordinate baseline checks all three masses at their original sparse frames. With origin
(20,40) and scales (2,4), A's world points are (1,2)/(5,6), B's (10,-5)/(12,-7), and C's
(-5,5)/(-3,3). This does not certify rendered curve pixels or all derived plot variables.

The native index expectation is independently transcribed: axes at source node 0, A/B/C at nodes 1/2/3
with IDs 1/2/3, selected owner A, then ordered guest targets 3/2 and 2. Unit cases additionally cover
legacy plot fields, repeated/duplicate/missing names, unsupported source nodes, malformed arrays,
shared resource limits and native rename/delete/undo/save/reopen. Legacy application round trips,
guest editing, media-backed table dataset behavior, attachments and standard rename export remain separate work.

## Table dataset source references

[TableDatasetsFixture.java](../../tools/reference/TableDatasetsFixture.java) uses pinned Tracker 6.3.5
point-mass/LineProfile serializers and OSP XML controls. Its codec check decodes the nonempty
`String[][]` dataset rows through OSP. Two bounded headless generator processes reproduce identical
LF-normalized bytes. The generator is developer-only and adds no Java application dependency.

The original source order is axes (node 0), mass A (node 1, native ID 1), profile A (node 2) and profile B
(node 3). The selected track/table and first column row target A; the second column row targets B.
Dataset rows deliberately reverse that order: B with setting 3, then A with setting 2. The native-index
oracle transcribes these targets independently; the settings are data, not names. Both profiles remain
unsupported source nodes with no native ID. The separate Java XML/coordinate baseline verifies mass
A's image points (22,32)/(30,16), world points (1,2)/(5,6), and clip/calibration metadata.

This is a **source-structure case only**. There is no media, no `session_tracks` manifest opt-in, and no
claim that loaded table columns, profile measurements or a Java application resave are verified. A
media-backed application case remains necessary before dataset editing/export acceptance. Native tests
cover malformed/noncanonical settings, missing/duplicate names, shared budgets and preservation across
native rename, reorder, deletion, undo/redo and save/reopen. They do not enable standard rename export.

## Tape attachment reference

[AttachmentsFixture.java](../../tools/reference/AttachmentsFixture.java) authors two point masses and
three read-only tapes using the pinned Tracker APIs/serializers. Two fresh bounded headless runs produce
identical bytes. The initial attached tape endpoints are deliberately stale. The application probe
uses normal loading and waits for Tracker's deferred attachment refresh to establish the requested
live targets, attached points and endpoint coordinates; it does not call protected refresh methods,
change private state, or sleep for a guessed duration.

At frames 0/1/2, mass A is at image (20,40)/(22,40)/(24,40); B is at (26,48)/(31,52)/(36,56).
Origin (20,40), scale (2,2), and image y increasing downward give world points A=(0,0)/(1,0)/(2,0)
and B=(3,-4)/(5.5,-6)/(8,-8). The fully attached tape must measure 5/7.5/10 m. The partly attached
tape follows A at its first end while its unattached end stays at (40,40), giving 10/9/8 m. A third
tape fixes its first end at (40,40) and follows B at the second, giving sqrt(65)/7.5/sqrt(68) m. The manifest
records these independent endpoints, lengths and target names; a consistent wrong load or lossy resave
cannot pass. Tape snapshots include scientific endpoints in the clip, excluding transient drag handles.
The normal public length getter evaluates measurements after attachments are ready. Empty live endpoints must remain unattached rather than become the literal track name `null`.
The first Linux application attempt exposed normal OSP omission of trailing null extent on save:
`[mass A, null]` is serialized as `[mass A]`. The public tape attachment getter restores two slots.
A headless codec probe also confirms omitted interior null cells (`[1]=mass B` decodes as
`[null, mass B]`). The harness normalizes only its expected tape-slot shape; measurements and live
objects are unchanged. The native index fills bounded implicit null gaps, charging them to the shared
entry budget, but does not invent trailing extent beyond the encoded array.

The native oracle independently transcribes axes at source node 0, masses at nodes 1/2 (native IDs 1/2),
and tapes at nodes 3/4/5 (unsupported, no invented IDs). It retains both full attachment targets plus
each partial tape's target and empty slot. Unit cases add protractor/circle source fields, `step_attachment`,
literal-null names, missing/ambiguous/unknown targets, malformed arrays, shared bounds and native
edit/undo/redo/save/reopen. This is Java's own resave baseline, not MoTrack export acceptance. Native
persistent tools, protractor/circle application behavior, missing target frames, cycles and edited
attachment round trips still need their own coverage. Calibration creation issues in MoTrack #78 remain
separate; these read-only tapes do not exercise interactive calibration or tool placement.

## Model dependency reference

[ModelDependenciesFixture.java](../../tools/reference/ModelDependenciesFixture.java) uses real
Tracker serializers for a point mass, two Cartesian dynamic particles and an empty system. Constructing
a nonempty system requires a live panel, so its named members and one component's booster are authored
through public OSP XML controls. This is source authoring, not a repair of loaded application objects.
Two fresh bounded headless runs reproduce identical pinned bytes.

At frames 0/1/2, the marked booster mass A stays at image (26,32), world (3,4), with mass 2 kg.
Particle A has initial world position (1,2), zero velocity/force and mass 1 kg. Particle B has mass 3 kg,
zero velocity/force and deliberately stale initial position (100,100); its named booster must initialize
it to (3,4). With origin (20,40), scale (2,2) and downward image y, the expected image positions are
A=(22,36), B=(26,32). The system must have mass 4 kg and center
`(1*(1,2) + 3*(3,4))/4 = (2.5,3.5)`, image (25,33), on all three frames.
The booster changes initial state, not the component's mass. These expectations are independently
calculated in the manifest, not recorded from session output or produced by MoTrack.

The normal application loader/draw path must resolve both named relationships. The harness observes
the live models' normal serializers and evaluated steps, then compares names, ordered members, masses
and positions before save, after save and after fresh-process reopen. Consistently stale coordinates,
wrong membership, wrong mass or dropped boosters must fail. This is a static dependency case, not
evidence for moving/polar particles, interacting forces, general numerical solvers or native model export.

The native oracle transcribes axes at node 0, mass A at node 1 (native ID 1), particles A/B at nodes 2/3,
and system at node 4. Selection targets node 4; B's booster targets node 1; ordered system members target
nodes 2/3. Unsupported models receive no invented native IDs. Unit cases cover polar source targets,
wrong base types, unknown classes, repeated/missing/ambiguous names, malformed arrays, shared bounds
and retained source identity across native rename/delete/undo/redo/save/reopen.

## Point-mass standard rename round trip

The `name` and `unselected-name` export modes rename protractor's mass B and mass A respectively to
`élève β & <B>`. The native probe applies repeated renames with undo/redo, saves/reopens a native
document after removing its input copy, and exports from the retained source/identity bindings.
The pinned source download remains unchanged. A temporary source copy adds a note containing both
old names so the full-source DOM comparison rejects blind text replacement.

Independent Python expectations change only the chosen track identity and affected root/packed/nested
table selections. The original custom table belongs to protractor A, so its owners, angle column and
number formats must stay intact. The complete XML comparison also checks comments, other properties
and the note. Java load, normal save and fresh-process reopen then validate selected live track/view
objects, unchanged scientific data and the Unicode label; native reimport must match. The selected
case cannot pass by changing the displayed track name while leaving stale references behind.

The writer admits only the audited media-free mass/axes/unattached-protractor/table schema described
in the [name-reference guide](../../docs/tracker-name-references.md). Unknown attributes/properties,
ambiguous/missing names, unsupported dependent objects and unrepresentable new labels fail before
replacing an existing file. Unit cases cover name swaps against original identities, interleaved mass
edits, reorder/delete/undo, malformed/bounded settings and unchanged column labels containing old names.
Dependent renames, creation/deletion, archive packaging, paired saves and desktop standard Save
remain. Java's known immediate unvisited-table resave limitation remains separately tracked in #64;
these cases use the explicitly reported visited-table preparation.

The `vector-name` mode extends the same workflow to vector B in the pinned independent-vector fixture.
A temporary source copy adds selected-track/plot/table names and a note containing vector A/B; the
committed fixture/checksum is unchanged. The name becomes `élève β & <B>` while every tail, component,
original frame, zero vector, calibration value and null frame-array extent must remain unchanged.
Independent baseline data and the complete-source comparison verify that name export does not rewrite
geometry. Application checks require the selected vector/view targets to survive save/fresh reopen.
The existing first-draw snapping guards remain active; native regressions combine renamed vectors with
unsafe geometry to ensure export still refuses before replacing a file. VectorSum #63 remains blocked.

The `plot-owner-name` and `plot-guest-name` modes use the pinned three-mass plot-guests fixture.
They rename mass A (selected plot and plot owner) and mass B (guest in both plots) separately, through
repeated edits, undo/redo and native reopen. A temporary source note keeps old names as ordinary text.
The independent complete-source comparison permits only the selected track's name and its known
root/plot owner/guest references. It also checks null PointMass frame-data extent and every measurement.
Application expectations require the selected root track, selected plot owner, per-track plot owner,
C/B then B guest ordering, variables, line/point visibility and unchanged sparse mass/coordinate values across Java resave.
Consistently wrong selections, reordered/dropped guests or wrong ownership fail even if all snapshots
agree with one another. Native tests additionally cover later collection ordinals, duplicate/missing
names, malformed arrays and variable labels identical to renamed tracks.

Only modern track-view collections with explicit `linked=false` and the audited unscaled plot fields are eligible; legacy direct
plot slots, fixed ranges/scaling, dataset settings and dependent tracks remain unsupported for rename
export. These checks preserve saved relationships and scientific data, not rendered plot pixels or
native comparison-plot editing.
Linked axes require a separate application case because loading conflicting x variables synchronizes
them. Native regressions refuse linked/missing/malformed settings before replacing a destination.
The line/point flags are independently transcribed as true/true from both the pinned plot-guests and
dynamic-sine source panels, and checked through the live serializers before/after Java save/reopen.


The `center-member-name` mode renames mass A in the pinned center-of-mass fixture, retaining the
original checksum and using a temporary old-name note. Native history, save/reopen after input-copy
removal, export and reimport follow the other name cases. The independent complete-source comparison
permits only the PointMass name and its CenterOfMass member string to change. The selected center,
other member, 5 kg total and world positions (4,-6) at frame 0 and (6,-8) at frame 2 must survive
actual Tracker load/save/fresh-process reopen. Negative oracles reject stale/dropped members, wrong
weighted positions, missing centers and wrong selections even when all three snapshots agree.
Native regressions cover either constituent, reorder/delete/undo, unknown/missing/duplicate/nested
relationships and atomic refusal for empty/missing member collections. Native dependent evaluation
and broader dependency-name export remain unfinished.


The `attachment-first-name` and `attachment-last-name` modes rename mass A and mass B in the pinned
three-tape attachment fixture. They retain the fixture checksum, add an old-name note only in a
temporary input, and exercise repeated edits/undo/redo/native reopen before standard export. Independent
full-source comparison permits only the PointMass name and matching attachment strings to change;
empty endpoint slots, stored geometry and stored lengths remain intact. Live application checks require
both fully attached and partly attached tapes to follow the same masses with the baseline endpoints,
attached flags and independent lengths at frames 0/1/2 through save and fresh-process reopen. The
selected tape remains both ends. Consistently stale targets, filled empty slots, changed lengths or
endpoints, lost tapes and wrong selection all fail the negative oracle. Native reimport also runs.
Only the documented read-only, fixed, non-calibrating tape subset is eligible for rename export.


The `model-booster-name` mode renames the one measured PointMass in the pinned model-dependencies
fixture after repeated edits, undo/redo and native save/reopen. Only its label and particle B's
booster string may change in the complete-source comparison; parameters, functions, member order
and an old-name note remain intact. Both original and renamed application cases independently
require masses 1/3/4, positions (1,2)/(3,4)/(2.5,3.5) across frames 0/1/2 and unchanged zero-force
expressions. The function names fx/fy and fr_internal/fθ_internal and expressions 0 are transcribed
from the pinned source, not generated from native or live resave output. Wrong expressions/functions,
booster references, missing/reordered members and stale boosted coordinates fail even if all three
snapshots agree. Java load/save/fresh-process reopen and native reimport provide final acceptance
in Linux CI. Native model evaluation/editing and broader parameter fidelity remain unfinished.


## Time-unit labels

All project snapshots include `time_unit`, read independently by Java's XML reader; adding this field
was checked against every existing baseline so no prior numerical or structural expectation changed.
The live application snapshot separately uses `TrackerPanel.getTimeUnit()`.

The `time-unit` protractor case changes the absent/default `s` label to `τ & <tick>` through repeated
native edits, undo/redo and native save/reopen after source-copy removal. The entire exported XML is
compared against the original plus only the new `time_unit` field. Actual Tracker load/save and a fresh
process reopen must keep the label and all existing measurements/views. Independent frame-time
expectations are 0 ms at frame 0 and 900 ms at frame 9, derived from the original 100 ms interval.
A consistently wrong label or scaled/changed frame times fails, even when all snapshots agree.

Tracker's time-unit setter changes a label, not the time base. MoTrack likewise leaves numerical time,
derivatives, momentum and energy unchanged; plot labels and CSV headers carry the saved label. Native
migration recovers older documents' labels from preserved XML. Tests also cover unsupported labels,
atomic destination preservation, missing/default fields, history, derived quantities and desktop labels.
The upstream [time-zero locale report](https://github.com/OpenSourcePhysics/tracker/issues/66) was refreshed;
[MoTrack #67](https://github.com/mgradwohl/MoTrack/issues/67) remains open because this does not implement
or verify its separate time-zero action. Desktop unit editing and time-base conversion remain later work.

## Constant clip timing

The media-free `clip-timing` protractor case changes the interval from 100 to 250 ms and the time
origin from 0 to -500 ms. Independent expected frame times are -500/1750 ms at frames 0/9.
`clip-timing-range` also selects original frames 2..8 with stride 2; the expected times are
-500/1000 ms at frames 2/8. The interval is per original frame, not per selected clip step.

The new reversible command preserves marks, calibration and labels; undo restores an omitted
duration when appropriate. Native tests verify the consequent velocity, acceleration, momentum
and energy changes. Both cases save/reopen the native document after source-copy removal, compare
the entire standard XML while allowing only requested timing/range scalars, and independently
inspect native duration and first/last times. Tracker's actual `ClipControl.getMeanFrameDuration()`
and `VideoPlayer.getFrameTime()` supply separate live values through save/fresh-process reopen.
Consistently wrong values fail even if all three application snapshots agree. Existing baseline
files and fixture bytes are unchanged. This slice merged after its Linux actual-Tracker acceptance passed in CI.

This writer requires an existing audited StepperClipControl and a bounded media-free clip. It rejects
unknown controller/clip fields, media/frame shifts, data time sources, particle models, missing or
invalid timing, temporary Java frame-count overflow even on timing-only edits, and times that
overflow or collapse in milliseconds/seconds. Playback rate, current
frame, looping state and unrelated content are preserved. Video timing/stretching, VFR, a timing UI
and the locale-specific time-zero action in #67 remain unfinished.

## Creating point masses

The `create-mass` and `create-empty-mass` modes append `nouvelle β & <C>` to the pinned protractor
experiment with mass 3. The marked case uses original frames 1/4/8, image positions (330,220),
(340,210), (360,230), and independently calculated world positions (10,20), (20,30), (40,10).
Original tracks, views, names, units and calibration stay unchanged. The new mass starts visible,
with trails, unlocked, a red Diamond footprint. These explicit interchange defaults avoid Tracker's
missing `visible` field loading as false; pinned `TTrack.Loader` and `PointMass.Loader` bytecode were
inspected. The XML oracle expects OSP's writer: `PointMass.Loader`'s property order (`locked` omitted while
false) and doubles as `Double.toString` (`3.0`), as for every value MoTrack's standard writer edits.
Empty tracks have no frame/key arrays; marked tracks have manual keys 1/4/8.

The native probe exercises creation/undo, allocation gaps, mass/mark changes, remove/undo, reorder,
native save/reopen and source-copy removal. The complete XML comparison allows only the appended
object. Application snapshots now include track appearance, and independent expectations require
the new mass, keys, coordinates and appearance through Tracker save and fresh-process reopen.
Both exported and Java-resaved files are reimported natively. No baseline or fixture bytes changed.
Negative tests reject consistent wrong mass/name/keys/appearance, altered old content, duplicate new
objects, unsafe names, dangling original references, unsupported schemas/referenced deletions and excessive
dense frame allocation. Creation also validates existing calibration against every retained/new mark,
even when the calibration itself was not edited: an origin (16,16), scales (1e-100,2e-100), and a mark
at (nextafter(16,17),16) expose incompatible affine cancellation and must reject atomically.
The pinned headless ImageCoordSystem API independently gives X=3.1082702275611665e85, while
the native result is 3.552713678800501e85; the regression failed before the guard and passes after it.
Sorted identity comparisons bound membership-change detection to linear work; the writer remaps surviving source identities explicitly.
Native regression cases export a new mass marked at frame 10000 or 500000, reimport the standard file,
save/reopen natively, create another mass and export again. The point-mass frame-array schema audit
uses the same 500000 frame bound as the writer; it does not relax generic array indices, entry/depth
limits or allocation budgets. The frame-10000 reimport regression failed before this audit correction.
Additional regressions reproduce retained objects and null placeholders bypassing the dense-array
budget, plus creation under present-but-unusable calibration (missing angle/nonfinite scale). Edited
exports now count all emitted point-mass arrays; two arrays of 500000 slots reach the one-million-slot
boundary, while one additional marked frame refuses without replacing the file. Reimport does not
reset this limit. Absent coordinates remain supported, but unparseable source coordinates reject creation.
The budget includes retained inherited mass arrays: renaming a constituent of two centers with
null-ended arrays at frame 500000 now refuses without replacing the destination. A separate regression
reproduced creation of 1000 empty masses exceeding the next edit's schema-entry budget; the final
document is now audited after appended metadata and sample patches. A smaller creation batch can
still be reimported, renamed and extended. These checks allocate only sparse native XML in tests.
An empty-mass export followed by standard reimport, marking and native save/reopen reproduced a
mark-only affine-cancellation bypass with the same independently measured coordinates above. Existing
mass edits now use the coordinate checks even without membership/calibration changes; present-but-
unparseable calibration also rejects mark-only exports. Regressions verify the destination stays intact.
This slice merged after its Linux actual-Tracker acceptance passed in CI.

The historical [Tracker #10 save/load report](https://github.com/OpenSourcePhysics/tracker/issues/10)
and its discussion were refreshed. [MoTrack #65](https://github.com/mgradwohl/MoTrack/issues/65) remains
open: these media-free creation cases do not reproduce or resolve the reported MOV/open-entry-point
failure, media relocation, or all saved table behavior.

## Creating independent vectors

The `create-vector` and `create-empty-vector` modes append `vecteur β & <C>` to the pinned independent
vector fixture. The marked case uses original frames 1/6/8, tails (100,120)/(200,180)/(160,100), and
image components (4,-8)/(0,0)/(-6,12). The original nonuniform calibration, two vectors and null frame
extent remain unchanged. The new vector is visible, has trails, is unlocked and uses magenta BoldArrow.
There is no mass or point-mass key list. Pinned Vector.Loader bytecode confirms that a missing frame
array represents an empty vector; the existing endpoint/snapping checks remain mandatory.

The probe covers allocation gaps, creation/undo/redo, sample edits, remove/undo, reordered lists,
native save/reopen after source-copy removal and repeated export. Native regression coverage also
includes creation after standard reimport with a vector at original frame 10000, retaining generic
schema and dense-allocation limits. Whole-source comparison permits
only the appended object. Independent application expectations check exact names, tails, components,
appearance and original data through save/fresh-process reopen; native reimport checks both files.
The Java snapshot also reads the live Vector analysis datasets (`x`, `y`, `mag`, original `frame`),
whose column layout was checked against the pinned JAR. Independent expectations for scale (2,4)
and zero angle require new calibrated components (2,2)/(0,0)/(-3,-3), with magnitudes sqrt(8)/0/sqrt(18).
Both original vectors have separate numerical expectations too. These values are not inferred from
exported XML or from Java's resave. A regression first reproduced the old oracle accepting the same
wrong calibrated values at all three stages; the strengthened check rejects them.
Another regression reproduced 1000 newly appended empty vectors exceeding the schema-entry budget
after export. The shared final schema audit now refuses before replacing the destination; a smaller
batch can still be reimported, renamed and extended. Appended metadata and patched samples both count.
Negative tests reject consistent wrong geometry/appearance/calibrated data and changes to original content. Native
tests cover collisions, dangling links, vector sums, unsafe deletion, mixed provider types, origin/tip
snapping across frames, endpoint precision loss and bounded dense allocation. These cases extend
R03/R07 without accepting dependent vectors or the known VectorSum resave defect (#63). This slice merged after its Linux actual-Tracker acceptance passed in CI.


## Removing unreferenced tracks

The `delete-mass` case removes unreferenced mass A from the pinned protractor experiment. Mass B,
its manual key, the protractor, calibration, selections, table columns/formats and all other source
content must survive. The `delete-vector` case removes vector A while retaining vector B's zero
sample and live calibrated dataset; `delete-all-vectors` retains the axes and original clip/calibration
with no vectors. The XML oracle permits only the exact requested collection-object removals.
Independent expected values remove specified identities from the unchanged baseline; no values are
learned from the export or Java's resave. Negative tests reject consistently resurrected/extra/missing
tracks, changed calibration and altered untouched XML at all three application stages.

The native probe removes a track through normal history, undoes/redoes the deletion, saves/reopens
`.motrack` after removing its temporary input copy, then exports. Native tests exercise first/middle/last
and all deletions across interleaved mass/vector source objects, reordered native lists, allocation
gaps, same-count delete/create, safe name reuse and repeated exports. Original bindings remain in the
native envelope; reimported compact IDs are mapped in surviving source order. Dataset-owner/dependent
removals, replacement-by-the-same-name rebinding, malformed/unknown schemas and ambiguous names refuse
before replacing an existing destination. The historical MOV/open-entry-point report remains tracked
by [MoTrack #65](https://github.com/mgradwohl/MoTrack/issues/65); these media-free cases do not close it.
Actual Tracker save/fresh-process reopen and all-platform CI must pass before merging this slice.

## Removing tracks used by selections

The `delete-selected-mass` case removes mass B from the pinned protractor experiment, clears the main
panel selection and switches its selected plot/table to mass A. The `delete-all-masses` case retains
the protractor and axes; the selected plot/table falls back to protractor A. Original custom protractor
columns/formats, clip/calibration and all unrelated XML must survive. The XML oracle independently
permits only the exact removals and three selection changes, and application expectations explicitly
check the cleared panel, fallback names, packed selections, custom views and surviving measurements.
Negative tests reject consistently wrong selections or lost custom columns at all three app stages,
and reject unrelated XML changes or unexpected original selection shapes.

Pinned 6.3.5 bytecode for `TrackerPanel.removeTrack` clears the selected track, while
`TrackChooserTView.refresh` chooses the first remaining viewable source track. `TrackerPanel.Loader`
omits a null panel selection and restores null when absent. Native regressions cover renamed survivors,
retained tools, no viewable survivors, newly appended replacements, undo/redo, original-envelope native
reopen and repeated export. Copied optional identities keep the checks portable across Clang versions.
The plot/table cleanup below extends this policy; deleting a dataset owner or scientific dependency
still refuses export. This does not accept a dangling name or transfer old data to a same-name replacement.
Actual Tracker load/save/fresh-process reopen and native reimport must pass in Linux CI before merging;
the Windows tests use native code and never launch the Java desktop application.

## Removing plot owners and comparison guests

The original Java-authored `plot-guests` fixture supplies three separate edits: `delete-plot-owner`
removes mass A and its complete custom plot view, clears the panel selection and selects surviving
mass B in the plot chooser. `delete-plot-guest` removes mass B from both plots, preserving only mass C
on the first plot and no guests on the second. `delete-first-plot-guest` removes mass C and compacts
the first plot's guest array to mass B; the second plot retains mass B unchanged.
The pinned `TFrame.createTViews` bytecode creates a default plot in chooser 0 and table in chooser 1;
loading a custom plot preserves that default table. Its first-viewable-track selection is therefore
independently expected to be mass B after owner deletion and mass A after either guest deletion.
The packed selection oracle includes both views. Guest compaction follows numeric array indices,
including out-of-order source cells, while owner collections retain their original order.
A pinned headless OSP check confirms that cells stored as `[1]=C, [0]=B, [2]=D` decode as B,C,D;
the native regression deletes D and requires B,C to survive in that numeric order.

The native probe uses normal deletion/undo/redo, closes/reopens its native companion after deleting
the temporary source copy, then exports. Independent expectations retain baseline mass values,
sparse manual keys, calibrated coordinates, clip/units, surviving plot axes and line/point settings.
The XML oracle permits only the requested object, selection, owner and guest changes. Negative checks
reject stale links, wrong fallback, missing plots, altered axes/calibration or unrelated XML even
when all application stages agree. Native tests cover all seven deletion subsets, renamed survivors,
repeated exports and reusing deleted names after standard reimport without inheriting old links.
Affected arrays/collections retain one property per line. A native regression rejects collapsed child
lines; the pinned headless OSP parser reproduced loss of the plot view before the separator fix and
retained the independently expected owner/guest lists after it. Actual application loading remains a
separate required check.

These cases require actual Tracker load/save/fresh-process reopen and native reimport in Linux CI;
local Windows validation does not run the Java desktop application. Dataset owners and scientific
dependencies remain excluded; table-column/format cleanup is covered below. Media/archive saving, paired transactions and full standard Save are
still unfinished, so [MoTrack #65](https://github.com/mgradwohl/MoTrack/issues/65) remains open.


## Removing custom table owners

`TableOwnersFixture.java` authors three point masses with sparse marks and fixed nonuniform
calibration using the pinned Tracker/OSP serializers. The source reference index records each
column/format owner independently. Native deletion removes whole original owner rows/groups,
compacts indices and preserves survivors through rename, name reuse, undo and native close/reopen.

The accepted application fixture is **`table-default-format-owners.trk`**, generated in
`default-formats` mode. A uses `t,x,y,frame`, B uses `t,x,frame`, and C uses `t,y,frame`. Each uses
only the pinned default numeric formats (frame/step `0`, time `0.000`). Four export cases remove the
first, selected, last or all owners. The expected XML is independently patched, preserving surviving
rows, format groups and packed selections; Java load/save/fresh-process reopen must also retain the
independent geometry, columns and selections. All four cases passed at `7586d95` in
[run 42477554192](https://github.com/mgradwohl/MoTrack/actions/runs/42477554192), Linux job
128722151613, including the corrected empty-table export after deleting all owners.

The following earlier failures are retained separately, never counted as passing round trips:

- `table-owners-subset.trk` (`subset`): original C `t,x` row remained null in the old collapsed-pane run.
- `table-owners-defaults.trk` (`defaults`): default columns omitted custom formats and selection
  in [run 42464749233](https://github.com/mgradwohl/MoTrack/actions/runs/42464749233).
- `table-owners-legacy-formats.trk` (`legacy-formats`): expanded panes populated columns but custom
  formats, order and selection were lost in [run 42467068600](https://github.com/mgradwohl/MoTrack/actions/runs/42467068600).
- `table-owners.trk` (default generator mode): modern per-track format records and packed selections
  retained the selected track but still lost custom formats/order in
  [run 42468681114](https://github.com/mgradwohl/MoTrack/actions/runs/42468681114).
  The original complete strict case remains [table-owners-rejected-session.json](expected/table-owners-rejected-session.json).
  Corruption tests still reject its observed custom-format and order loss; the oracle was not relaxed.

The harness marker `expand_visit_custom_tables_restore_selection` means ordinary divider actions
expand panes before custom table visits, then restore their original selection. Swing `isShowing()`
alone did not imply Tracker's `isViewPaneVisible()`. No expected values or protected refresh methods
are injected. Earlier subset/default failures need revalidation under this expanded-pane workflow
before their conservative guards can be lifted.

Changed exports refuse observed unsafe column shapes and nondefault point-mass numeric formats,
even when backed by modern per-track records. Malformed records and unsupported survivors fail
before replacing the destination; unchanged rendering/native saving still retain their source.
All four fixtures remain geometry/source-index cases under [#64](https://github.com/mgradwohl/MoTrack/issues/64).
Deleting all affected owners removes the unsafe settings; deleting only one cannot exempt another.
Dataset owners, full table editing, media/archive saving and paired-output recovery remain unfinished.

## Linked image sequence baseline

[LinkedImagesFixture.java](../../tools/reference/LinkedImagesFixture.java) creates four 32×24 PNGs
with independently specified RGB ramps, one point mass, fixed nonuniform calibration, a 125 ms
frame interval and a −250 ms time origin. Track/coordinate records use the real Tracker serializers;
the ImageVideo control uses OSP's public XML API and the pinned loader's paths/path/delta_t schema.
The file-based ImageVideo constructor initializes GUI infrastructure, so it is exercised only by
the real application on isolated Linux CI. No Java desktop application runs on Windows.

The manifest pins the XML and each local media asset by byte count and SHA-256. Two headless fixture
generations are byte-identical. Independent geometry agrees with both the pinned Java coordinate API
and MoTrack. The application harness reads every decoded RGB pixel, frame count, dimensions, order
and timestamp before save and after a fresh-process reopen. Expected pixel digests are calculated
directly from the fixture's arithmetic, never copied from Tracker's saved output. Missing media,
reordered frames, altered pixels, dimensions or times fail even if all three session reports agree.
Image reads are bounded to 100 frames of at most 256×256 pixels; filters and movie engines remain
outside this baseline. A media session without independent expectations is rejected.

The reference-only image case has passed actual Tracker save and fresh-process reopen in Linux;
its PR still requires the complete current-head CI and review gates. This baseline does not by
itself establish native export acceptance or general media-format parity.

The following native export case relocates all four images into a Unicode/ampersand-named directory,
changes the mass from 2 to 5 kg and adds the frame-1 mark at image (8,12), world (3,2). It exercises
undo/redo, saves and closes the native document, removes its original XML copy, reopens, and exports
through the new document adapter. Independent checks permit only the requested mass, mark/manual
keys and media paths in the XML, and require all relocated assets to match their pinned bytes.
The actual Tracker session must then retain every RGB pixel and timestamp, edited measurements and
manual keys through save/fresh reopen and native reimport. This edited case passed at commit
`c050b19fdbf6e9e103e5cef62d78f52cdf6cb3e8`, Linux job 128706751494 in run 42471577055.
That run failed later on the separate all-table-owner deletion case. Subsequent physical-path
resolution fixes still require current-revision application and cross-platform checks before merge.

## Linked constant-rate movie baseline

[LinkedMovieFixture.java](../../tools/reference/LinkedMovieFixture.java) authors a four-frame, 32×24,
8 fps uncompressed BGR AVI and a linked Tracker experiment with OSP's public XML controls. The
movie has no audio or external dependencies. Every pixel is specified independently by
`R = x + 16 * frame`, `G = y`, `B = 32 * frame`; frame timestamps are 0, 125, 250 and 375 ms.
The experiment uses the same independently specified geometry as the image baseline: origin (2,20),
scales (2,4), a 2 kg point mass at image (4,16) and (12,4) on frames 0 and 2, and a −250 ms clip
origin. Those marks must remain world (1,1) and (5,4). Expected RGB hashes come directly from the
pixel formula, and the manifest checks the loaded video engine as well as pixels, order and timing.

Two headless JDK 17 generations produced identical bytes. `constant-rate.avi` is 9544 bytes with
SHA-256 `f3a7e7c6091a0259012441ed5a3b2d60d0bcbd01837919ad6122a8af4c2c02fb`;
`linked-movie.trk` is 5246 bytes with SHA-256
`57da7df15a0ce7d1feeb3dec70d98af6b99ca923c282a394fa1fe792aa4d5e6b`.
MoTrack's ordinary video reader checks every decoded pixel, all timestamps, frame count, index
and a backward seek. The pinned Java XML/coordinate API and native importer match the independent
experiment geometry. A bounded headless Xuggle decoder probe also read every pixel and timestamp
exactly on Windows. These are decoder/parser checks, **not actual Tracker application acceptance**.

The new session case uses the normal Tracker application loader, saver and fresh-process reopen
under Linux Xvfb. It retains the existing 100-frame/256×256 sampling bounds, private homes,
256 MB heap, deadlines and independent negative oracles. The `linked-movie` application load/save/fresh
reopen case passed at `ce9122a`, Linux job 128842318578 in
[run 42517071494](https://github.com/mgradwohl/MoTrack/actions/runs/42517071494). Both save and reopen
observed two loader callbacks but executed the reference action once. That run failed later in a
separate desktop-dialog static-analysis check; it is not whole-PR CI acceptance. Subsequent revisions
still require their own checks. This baseline alone does not establish edited movie export and does not close
[MoTrack #65](https://github.com/mgradwohl/MoTrack/issues/65) or claim to reproduce Tracker's historical
MOV/Open Recent report. Variable-rate movies, other codecs and the broader movie/view-preservation
matrix remain separate acceptance work. The edited constant-rate case below requires its own application gate.

The reference manifest additionally pins two development-only dependencies from the recorded
[Tracker source candidate's libraries](https://github.com/OpenSourcePhysics/tracker/tree/dc064f922fd924826fb42030b9cd5f5bbc720c9f/libraries):
`xuggle-xuggler-server-all-5.7.0-20210422.000415-2.jar` (46328130 bytes) and
`slf4j-api-1.7.30.jar` (41472 bytes). Their SHA-256 values are in the manifest. `corpus.py fetch`
verifies them in the ignored `runtime/` reference cache. Only cases explicitly selecting those jars
receive them at runtime; image-only cases keep their existing minimal classpath. Java temporary
files stay in each reference home. No Java/Xuggle/SLF4J dependency is added to MoTrack's build or
shipped application. The Tracker JAR/source-candidate mapping remains unverified as recorded above.

To regenerate into a fresh directory on Linux/macOS after fetching the pinned reference:

```sh
java -Djava.awt.headless=true -Xmx256m --class-path '.dev-tools/tracker-reference/tracker-6.3.5.jar:.dev-tools/tracker-reference/runtime/*' tools/reference/LinkedMovieFixture.java /temporary/new-movie-fixture
```

On Windows, use `;` as the classpath separator and keep headless mode enabled. The actual Java
application acceptance remains Linux-only.

## Selected archive-member export

[ArchiveImagesFixture.java](../../tools/reference/ArchiveImagesFixture.java) packages the existing
Tracker/OSP-authored image experiment with standard JDK 17 ZIP APIs. It fixes timestamps, uses
UTF-8 names and deflation/data descriptors, and includes entry/archive comments, a Unicode-named
supporting document and opaque bytes. Generations of `linked-images/archived-images.trz` under UTC, America/Los_Angeles and
Pacific/Kiritimati are byte-identical: 7947 bytes, SHA-256 `98f34f949e9f7efd0d033aac9b0ed10d00f78ceabeb1d7c93d5f6901b7676b42`.
The fixed local ZIP timestamp is 1980-01-02, away from the DOS epoch boundary. The prior
1980-01-01 fixture reproduced different bytes across time zones.
Regenerate with the linked-image fixture directory followed by a fresh output path as arguments.

The `archived-images` case shares the independent four-image pixel, timing and calibrated-position
expectations. The native probe edits mass and a mark, exercises undo/redo, saves/reopens `.motrack`,
removes the original archive copy and exports `.trz`. Python's independent ZIP reader compares all
untouched compressed records, payloads, central metadata, names and comments, then checks the edited
XML against independently patched expected values. Corruption tests reject changed supporting bytes,
compression, comments, extra members and scientific values.

The Java application receives the actual `.trz` path through its normal loader. A separately read
selected XML supplies only prerequisite metadata for dependency readiness; it does not substitute
for opening the archive or repair loaded values. Tracker then saves `.trk`, and a fresh process
reopens that save while the exported archive remains available for its linked media. This checks
archive opening and linked standard resave, not Tracker's archive-authoring dialog. Independent
pixels/timestamps/geometry are required at all three stages. This slice merged after its Linux actual-Tracker acceptance passed in CI.

Native tests already cover preservation of other `.trk` members. This first application fixture has
one experiment tab; the following two-experiment case adds a separate phase-3 application gate. New archive
packaging, changed media, movie engines, broader ZIP variants and paired-save recovery remain.

The first archive application run (42471529133) loaded all independent media/geometry correctly,
but compared axes drawing handles at `[0,0]` with `[2,20]` after fresh reopen. Public paint/render
attempts did not synchronize those transient handles. The pinned `CoordAxes.Loader.saveObject`
bytecode saves only TTrack appearance and grid settings; scientific origin, scale and angle belong
to ImageCoordSystem. The session report now excludes axes Step handles and explicitly compares
serialized grid settings alongside existing appearance. Independent manifest expectations additionally
require every calibration key/fixed flag, origin `[2,20]`, scale `[2,4]`, zero angle and default grid
for both image fixtures. Headless tests prove moving a handle does not change serialized axes state,
while custom grid settings remain observable. Corruption tests reject changed calibration/grid state
even when it agrees at all three stages. No media pixel, timing, measurement, world-coordinate or
untouched XML assertion is relaxed. Current-revision application acceptance is still required.


### Multiple experiments in one image archive (Linux application acceptance recorded)

`LinkedImagesFixture` accepts an optional `secondary` mode. It writes the same independently known
four frames and calibration with a distinct track, `other image mass`, of 3.5 kg. Both modes were
regenerated and compared byte-for-byte with the pinned XML and PNG files. The secondary native
snapshot uses the same independently calculated positions/times and explicitly changes only the
name and mass; it is not copied from a Tracker session result.

`ArchiveImagesFixture` accepts an optional third argument naming that secondary XML. It adds
`second.trk` beside `experiment.trk`, preserving the original four shared images and supporting
members. The original two-argument mode still produces the exact single-tab fixture. The new
`linked-images/multitab-images.trz` is 8968 bytes, SHA-256
`a90aca9879a79265077e041f44f9b457159faa5d79eebc6362f2efe5130eb247`, identical when generated
under UTC, America/Los_Angeles and Pacific/Kiritimati.

The manifest declares each member and its independent source/expectation. The reference accepts
2–8 explicitly named root-level `.trk` members; duplicate, escaping, unknown, nested-archive or
known-defect expectations are rejected. Before any application run, every archived project must
match its separately pinned source. The Java application opens the actual `.trz` once and must
load exactly the named tabs from that archive. It selects each loaded tab, waits for its normal
readiness, saves it through TrackerIO, and reports its content before and after save. Each saved
`.trk` then reopens in a separate JVM with a separate private home. All experiments must preserve
independent pixels, timing, geometry, calibration, axes settings and track identities at every stage.
Missing/duplicate reports and consistently wrong measurements in the untouched second experiment
fail the Python oracle. Failed loader runs clean up their private homes and outputs.

The native variant edits only `experiment.trk` (mass 5 kg and frame-1 mark at image (8,12),
world (3,2)), including undo/redo and native save/reopen after removing the original archive copy.
The independent ZIP/XML oracle requires the complete `second.trk`, supporting files and compressed
media records to remain unchanged. Actual Tracker must then load both experiments, resave each,
reopen each in a fresh process, and pass native reimport comparisons. Local native, headless API
and negative-oracle checks pass. Both `tracker_archive_tabs_resave` and
`motrack_archive_tabs_roundtrip` passed at `505c40c5`, Linux job 128744837376 in
[run 42484997811](https://github.com/mgradwohl/MoTrack/actions/runs/42484997811), including all loaded
tabs saved and individually reopened. These checks remain required for subsequent revisions.
This does not implement MoTrack workspace tabs, new archive packaging, movie media or Tracker's
archive-authoring dialog. It does not reproduce or resolve the historical MOV/Open Recent report
linked from MoTrack #65.


### Paired-save recovery acceptance

The linked-image and single-experiment image-archive cases also run `paired-linked-images` and
`paired-archive-images`. The native probe interrupts after the standard file is committed, requires
a retained recovery record, completes the companion through the recovery API and reopens it to check
the edited snapshot and original XML. The recovered standard file then goes through the same full
independent XML/ZIP, pixel, timing, geometry, actual Tracker resave/fresh-reopen and native-reimport
checks as the direct export cases. These modes add recovery acceptance; they do not replace direct
writer coverage or establish desktop paired Save availability. The native test executable separately
launches a bounded child probe that exits without destructors and recovers its stale-lock transaction.

Both paired modes passed at `32c21d6`, Linux job 128747171486 in
[run 42485770063](https://github.com/mgradwohl/MoTrack/actions/runs/42485770063). Later revisions
must continue passing these complete application checks, including independent expected values.


### New portable image package acceptance

The linked-image case also declares `packaged-images`. After mass/mark edits, undo/redo and native
save/reopen, the native probe creates a new `.trz` with `experiment.trk` and four copied PNGs under
portable generated member names. It deletes its original external media before returning. An
independent Python ZIP/XML/SHA-256 oracle checks the exact five-member inventory, all four original
image payloads, and every untouched XML value. Negative oracle tests reject missing/extra members,
changed pixels, changed paths and unrelated calibration edits.

Linux CI then opens the new archive in Tracker, checks independent pixels, frame order, timestamps,
calibration and edited mass/marks, saves through TrackerIO, reopens in a fresh private JVM, and
reimports that resave in MoTrack. This full packaged-images case passed at `f8ea95f` in Linux job
128802309844 of [run 42503907010](https://github.com/mgradwohl/MoTrack/actions/runs/42503907010),
with all six platform/coverage checks green. Later revisions still require their own current-head CI
and review; the historical result does not replace those gates. Local native tests separately delete
the original media, move the package, reopen
it, embed it in a native document, remove the package, reopen again and save another standard edit.
The packager copies image bytes without converting formats. The desktop portable-image export command
uses this adapter and preserves ordinary-save destinations and unsaved edits. Movie/clip export,
arbitrary auxiliary-resource collection and general multi-tab authoring remain unfinished.

### Edited linked-movie acceptance

`linked-movie` also declares `native_linked_movie_roundtrip`. The probe copies the pinned AVI into a
Unicode/ampersand output directory, obtains the native decoder's four-frame timestamp index, changes
mass to 5 and adds mark 1 at image (8,12), exercises undo/redo, writes/reopens a native document and
removes its original source project/directory before standard export. The independent expected mark
is world (3,2); original marks, calibration, units, timing, selected track and all movie pixels remain.
A full-XML oracle permits only the requested path, mass and mark/key changes, and SHA-256 verifies the
unchanged movie. Negative tests alter mass, position, timing, calibration, path and movie bytes.

The local native export/oracle/reimport and desktop paired-movie save tests pass. Linux CI loads
the edited export in actual Tracker, compares all independent geometry/media/time expectations, saves,
reopens in a fresh private JVM and reimports the resave in MoTrack. This edited application case passed
at `b9ca22d593f961a5a1e0b996d1a573f00f34a04d`, Linux job 128866258456 in
[run 42524910795](https://github.com/mgradwohl/MoTrack/actions/runs/42524910795), with all six required
checks green and 95.83% combined C++ coverage. Final reviewed revision d9a24c6 also passed this
application case and all six checks in [run 42549945960](https://github.com/mgradwohl/MoTrack/actions/runs/42549945960)
before #133 merged. Future revisions still require current-head CI/review.
This case leaves MoTrack #65 open: it does not establish historical MOV/Open Recent reproduction or
complete movie/view compatibility.

### Image clip range and stride acceptance

The linked-image fixture adds `linked-image-clip` (frames 1 through 3, stride 2),
`linked-image-clip-single` (frame 2 only) and `packaged-image-clip` (a new portable archive containing
the single-frame clip). The existing image archive adds `archive-image-clip` with the strided range.
Each native mode changes the mass to 5 kg and adds the frame-1 mark at image (8,12), retains all
original marks and all four source images, and exports after native reopen and original-source removal.
Independent full-XML and image-byte checks cover even the images and marks outside the active clip.
Archive/package checks also retain their complete inventory and untouched-member requirements.

The independently expected displayed times are -250 ms at frame 1 and 0 ms at frame 3 for the strided
clip, and -250 ms at frame 2 for the single-frame clip. These differ from raw media timestamps:
125, 250 and 375 ms at source frames 1, 2 and 3. Calibration samples use the new clip endpoints.
The reference inspects decoded frames only within the video's active start/end bounds because Tracker
clamps seeks outside that interval; it requires each requested frame to be reached. Source frame count
remains four. After Tracker saves, and again after the separate-process reopen, an independent XML
oracle reads the complete ordered `ImageVideo.paths` array and resolves every local file or ZIP member.
Each asset must match the pinned four-image byte count and SHA-256, including frames outside the clip.
The archived fixture contains the exact same four pinned PNGs. Relative/absolute local paths, file URLs
and local archive-member references are bounded; network references, missing/reordered entries and
ambiguous members fail acceptance. Per-stage inventories are retained in the report. The live clip
is never expanded to inspect excluded frames.

All 84 Python corpus tests pass with this post-resave oracle. Negative regressions corrupt an excluded
image, redirect its reference to another valid image, remove/reorder entries, and corrupt an excluded ZIP
member. At 898328a, all four new image-clip modes passed actual Tracker load/save/fresh-process
reopen and native reimport in [Linux job 128943039408](https://github.com/mgradwohl/MoTrack/actions/runs/42549943932/job/128943039408).
The oracle runs after both saved-file stages. All six checks and review passed before #134 merged;
combined C++ line coverage was 95.71% (8864/9261).

All four native exports/reimports and independent XML/media oracles pass locally. Windows validation
initially passed all nine CTest groups (164.31 s), the then-82 Python corpus tests, formatting and static analysis for
all six changed C++ translation units, with 95.65% production line coverage (8742/9140). The first
full run hit the save-workflow group's 60-second timeout while static analysis was running; after
analysis finished, the unchanged group passed in 21.02 seconds. Coverage retains four existing LLVM
function-mismatch warnings. The Python suite
rejects incorrect clip bounds/stride/count, raw or displayed time, calibration, pixels, source inventory
and missing marks, even if all reported application stages agree on the wrong values. The final
84-test Python suite and all four actual-Tracker modes passed in the merged revision above.
This establishes those audited image ranges only; MoTrack #65 remains open.


### Linked-movie clip range and stride acceptance

The constant-rate movie fixture adds linked-movie-clip (frames 1 through 3, stride 2) and
linked-movie-clip-single (frame 2 only). Each mode uses the native decoder's complete four-frame
index, edits mass and mark 1, changes the clip with undo/redo, saves/reopens the native companion,
removes its original project directory and exports a standard .trk.

The independent expectations retain original marks 0/1/2 and the complete movie. Displayed times are
-250 ms at frame 1 and 0 ms at frame 3 for the strided clip, or -250 ms at frame 2 for the single-frame
clip. Raw movie timestamps remain 0/125/250/375 ms. Active-bound pixel checks do not extend the live
clip. After Tracker saves and again after a fresh process reopens it, a bounded XML/path/hash check
requires the complete saved movie reference to resolve to the pinned original AVI. Its per-stage
reference, byte count and SHA-256 are recorded as saved_movie_assets. The baseline and ordinary
movie-edit modes use the same post-resave verification.

The 86 Python tests reject changed range/timing/marks, missing or changed movie bytes and malformed,
remote or archive references; local relative/absolute/file-URL paths have positive coverage. Both
native exports, full XML/movie hashes and native reimport pass locally. All nine Windows CTest groups
pass in 124.80 seconds, with 95.64% line coverage (8838/9241); formatting and all four changed C++
source-file static analyses pass. Three existing LLVM function-profile mismatch warnings remain visible.
The final reviewed head `4cf2b0f` merged in [#136](https://github.com/mgradwohl/MoTrack/pull/136) after
all six checks passed in [run 42561178958](https://github.com/mgradwohl/MoTrack/actions/runs/42561178958),
including both actual-Tracker clip modes and 95.72% combined C++ line coverage (8874/9271).
This does not close MoTrack #65 or reproduce the historical MOV/
Open Recent report; the upstream issue and complete discussion were refreshed for this slice.

## Existing movie archive round trips

The initial AVI archive remains pinned as `archived-avi`: **15705 bytes**, SHA-256
`aaf84ffdd4e637c93490149d173a4c99d803531e8f239fb8ea736b40bab05b64`. The first Linux run at `bb373ea`
[failed before any MoTrack edits](https://github.com/mgradwohl/MoTrack/actions/runs/42565821290/job/128991986521):
Tracker 6.3.5 does not register AVI for automatic archive extraction and its Xuggle loader cannot open
the resulting jar URL. [#140](https://github.com/mgradwohl/MoTrack/issues/140) records the pinned bytecode,
matching source-candidate registration and native restriction. This case remains in native/headless
import validation with an explicit session exclusion. No reference-loader patch or relaxed expectation
converts this failure into accepted compatibility. Non-MOV movie archive output is refused without
replacing a destination, including after native reopen.

[LinkedMovieFixture.java](../../tools/reference/LinkedMovieFixture.java) accepts a second `mov` argument
to author a genuine QuickTime raw RGB24 movie and OSP controls. Its fixed movie/track/media headers and
sample tables follow Apple's [QuickTime format](https://developer.apple.com/documentation/quicktime-file-format/video_sample_description).
Four 32×24 frames at 8 fps use the independent formula R=x+16f, G=y, B=32f, the original timestamps
0/125/250/375 ms, and the same separately pinned calibration/measurement expectations as the AVI case.
Both native FFmpeg and headless pinned Xuggle decoding check every pixel and timestamp. The original AVI
generator remains available; `mov` selects a different container, not a renamed AVI.

The `linked-mov` fixture's `constant-rate.mov` is **9799 bytes**, SHA-256
`0b00d3dff932ab23c1c4997045b0ef9542b05ce4da2e652fb5413fa4e1368832`; its `linked-movie.trk` is **5246 bytes**,
SHA-256 `1e6570d63d0dfd646c1ff527da32598f5cfa6e18d27f8d2d7aa9824ef6ffc5e8`.
[ArchiveMovieFixture.java](../../tools/reference/ArchiveMovieFixture.java) packages that experiment and
the secondary image experiment without modifying their XML. The archive has nine entries: two experiments,
the complete MOV, four PNGs and two opaque supporting members, with entry/archive comments and a Unicode filename.
Compile the archive generator with `javac -encoding UTF-8`; arguments are the linked-MOV directory,
linked-images directory, fresh output path and `mov`. Omitting `mov` reproduces the retained AVI case.
The movie/XML/archive were independently generated under headless pinned JDK 17 in UTC and
Pacific/Kiritimati with identical bytes. The MOV archive is **15793 bytes**, SHA-256
`521fef2518062773be4e3f7296ed9137aa31ddbf47f0b1f0d04769672fbb0259`.

The positive `archived-movie` case declares both tabs independently: `experiment.trk` uses `linked-mov`,
and `second.trk` uses `secondary-images`. Baseline loading copies the archive alone into a fresh directory,
so neighboring fixture files cannot satisfy the media load. Tracker must save every loaded tab and reopen
each in a fresh JVM. The movie uses explicitly pinned runtime dependencies; MoTrack gains no Java dependency.

The bare `TFrame` harness initializes the normal `ResourceLoader.setOSPCache` preference under each
subprocess's private home. Otherwise the pinned loader marks extracted MOV files for deletion on exit:
run 42567671197 opened/saved the MOV archive but its complete-media check failed after the JVM exited.
An independent headless resource check reproduced deletion without cache setup and exact-byte retention
with it. The all-tab reports require and record `private_persistent_osp_cache` for save and reopen;
every movie/image checksum and fresh-process reopen remains mandatory. No media copying or loader patch
is used, and the unsupported AVI archive remains excluded from accepted application compatibility.

Four native modes use that complete-tab path: `archive-movie`, `archive-movie-clip`,
`archive-movie-clip-single` and `paired-archive-movie`. The native probe builds the complete movie index,
edits mass and mark 1 with undo/redo, optionally selects frames 1/3 or frame 2, saves/reopens a native
copy and removes the original archive before standard export. The paired mode also interrupts after
the standard commit and recovers both outputs, checking retained movie flags and timestamps.

The independent ZIP/XML oracle permits only the selected experiment's requested edits; every other
compressed record, payload and metadata remains unchanged. Independent numerical and pixel expectations
apply to both loaded tabs, including the untouched 3.5 kg image experiment. After Tracker saves and
freshly reopens, the complete saved movie and every image reference must retain the pinned byte count
and SHA-256, including excluded frames. Bounded local archive references are allowed; missing/duplicate
members, changed bytes, path escapes and remote URLs fail. PR #139 at `f166ba9` passed all six checks in
[run 42568545597](https://github.com/mgradwohl/MoTrack/actions/runs/42568545597), including the isolated baseline
and all four edited all-tab modes, with 95.82% combined C++ line coverage. Broader archive containers,
variable timing, filters, broader schemas and the historical MOV/Open Recent report remain separate work.


### New portable MOV package acceptance

The independently authored `linked-mov` fixture also drives `packaged-movie`, `packaged-movie-clip`
and `packaged-movie-clip-single`. The native probe edits mass and mark 1, uses undo/redo, optionally
selects original frames 1/3 or frame 2, saves/reopens a native copy, and removes the original project.
It packages the complete MOV and then removes the external movie directory before returning.

The independent Python ZIP/XML/hash oracle requires exactly `experiment.trk` and `media/movie.mov`,
Java-compatible deflated entries, unchanged complete movie bytes and only the requested XML edits.
Tracker opens the actual `.trz`, saves through its normal application saver and reopens in a separate
process/private home. The normal persistent cache policy is required in both reports. Every source
movie byte must remain available after saving and again after fresh reopen, including excluded frames;
independent pixels, frame ordinals, timestamps, geometry, mass and untouched content remain checked.
Native reimport of Tracker's resave closes the loop. All three modes passed actual Tracker acceptance in
[PR #141](https://github.com/mgradwohl/MoTrack/pull/141) at reviewed revision `d0e1a66`, with all six checks
and **95.83% combined coverage (8931/9320)** in [CI 42583275559](https://github.com/mgradwohl/MoTrack/actions/runs/42583275559).

### Fixed movie calibration saving

`linked-movie-calibration`, `archive-movie-calibration`, `paired-archive-movie-calibration` and
`packaged-movie-calibration` reuse the pinned AVI/MOV sources and unchanged asset hashes. The native
probe edits mass/mark 1, then uses the real axes and distance commands at original frames 1 and 2.
Undo twice restores the previous project; redo twice restores the edited project. The commands move
the fixed frame-0 origin to (10,18), rotate it to 90 degrees, change nonuniform scales to (4,8), and
set the length label to `cm`. Native save/reopen and original-source removal precede standard output;
the paired archive mode interrupts and recovers both outputs, and packaging removes external media.

Independent expected coordinates use `X=(18-y)/8`, `Y=(10-x)/4`. Image marks (4,16), (8,12), (12,4)
must become (0.25,1.5), (0.75,0.5), (1.75,-0.5); probe point (13.5,17.25) must become
(0.09375,-0.875). XML comparison permits only the five coordinate values, length label and previously
specified mass/mark/path edits. Movie bytes, all frame timestamps, source-frame identities, axes display
settings and the second archive experiment remain independently checked. Negative tests corrupt origin,
rotation, scales, label or calculated positions, including the same corruption at every application stage.

All four modes passed Tracker load, save, fresh-process reopen and native reimport in
[PR #142](https://github.com/mgradwohl/MoTrack/pull/142), reviewed at `9c864e0`.
[CI 42591194102](https://github.com/mgradwohl/MoTrack/actions/runs/42591194102) passed all six checks with
**95.83% combined C++ coverage (8938/9327)**. That fixed-calibration slice does not establish varying
calibration acceptance, timing edits, filters or broader movie containers, and does not close MoTrack #78.

### Varying and partly fixed movie calibration

This extension brought the corpus to **44 pinned cases**. Seven `keyed-movie-0` through `keyed-movie-6` projects and
seven corresponding `archived-keyed-movie-*` experiments extend the original 30 cases without changing
their fixture bytes or expectations. Flag bits 1, 2 and 4 mean fixed origin, angle and scale respectively;
zero is fully varying and the remaining six cases cover every partly fixed combination. All-fixed
geometry retains the accepted cases above.

[KeyedMovieCalibrationFixture.java](../../tools/reference/KeyedMovieCalibrationFixture.java) reads the
pinned linked-MOV controls and uses Tracker 6.3.5's public coordinate setters and serializers. It writes
keys at original frames 0 and 2. The requested values are origin (2,20), angle 0, scales (2,4) at frame 0,
then origin (10,18), angle 90 degrees, scales (4,8) at frame 2. Fixed components take the last public
setter's value globally. Every original frame 0–3 has a point-mass mark at image position (4,16).
The movie is the unchanged **9799-byte** raw MOV with SHA-256
`0b00d3dff932ab23c1c4997045b0ef9542b05ce4da2e652fb5413fa4e1368832`.

The generator takes the existing linked-MOV directory and a fresh output directory. Its classpath is
the pinned Tracker JAR plus the two `reference_dependencies` listed in the manifest. Run it headlessly
with JDK 17 and `-Xmx256m`; the seven output directories contain `linked-movie.trk` and `constant-rate.mov`.
Compile the existing `ArchiveMovieFixture.java` with `javac -encoding UTF-8`, then use its `mov` mode
on each generated directory and the unchanged linked-image directory to produce the corresponding
two-tab archive. Separate generations in UTC and Pacific/Kiritimati were byte-identical for all projects,
movies and archives. Headless `TrackerReference.java` snapshots are committed separately; every baseline
world coordinate was also checked with independent quadrant arithmetic, without consulting MoTrack.

Four edited modes run for every flag combination:

- `linked-movie-keyed-calibration`
- `archive-movie-keyed-calibration`
- `paired-archive-movie-keyed-calibration`
- `packaged-movie-keyed-calibration`

The native probe changes mass to 5 and moves the existing frame-1 mark to (8,12), then performs three
reversible commands: calibrate an eight-pixel horizontal distance at frame 2 to one `cm`, set frame 2's
axes from (12,16) toward (20,16), and set frame 1's axes from (6,14) toward (6,22). The first command
sets scales to (8,16), globally only when scale is fixed. The axes commands set angles to 0 and −90
degrees. A new frame-1 coordinate key is created unless both origin and angle are fixed. Undoing all
three commands restores the exact previous project; redoing them restores the exact edited project.

The expected calibrated positions are specified independently:

| Flags (fixed components) | Frame 0 | Frame 1 | Frames 2 and 3 |
| --- | --- | --- | --- |
| 0 (none) | (1, 1) | (−0.5, 1) | (−1, 0) |
| 1 (origin) | (−1, −0.5) | (−0.5, 1) | (−0.25, −0.125) |
| 2 (angle) | (−1, 1) | (−0.5, 1) | (0, −1) |
| 3 (origin, angle) | (0.5, −1) | (−0.5, 1) | (0.125, −0.25) |
| 4 (scale) | (0.25, 0.25) | (−0.125, 0.25) | (−1, 0) |
| 5 (origin, scale) | (−0.25, −0.125) | (−0.125, 0.25) | (−0.25, −0.125) |
| 6 (angle, scale) | (−0.25, 0.25) | (−0.125, 0.25) | (0, −1) |

For scaled image deltas `u=(x−origin_x)/scale_x`, `v=(y−origin_y)/scale_y`, the independent inverse
uses `(u,−v)` at 0 degrees, `(−v,−u)` at 90 and `(v,u)` at −90. Both the original-frame marks and
the separate coordinate probes are checked. Fixed origin/angle raw records may differ before Java
normalizes them; full XML comparison uses explicit raw rows, while application snapshots use independently
specified effective values. Changing an existing mark's position preserves the source's empty manual
`keyFrames` array. It does not add a new frame or change that metadata.

Raw XML and loaded manual keys are different expectations. The pinned PointMass loader populates an
empty or absent key array from every non-null marked step. Its
[source branch](https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/PointMass.java#L2981)
and actual JAR bytecode agree. A bounded headless JDK 17 load/reserialize/reload of all seven original
fixtures independently confirms raw keys `[]` become `[0,1,2,3]` and remain so after reload.
[Initial PR #143 CI](https://github.com/mgradwohl/MoTrack/actions/runs/42598798607/job/129097892583)
confirmed that behavior in the real application and rejected the earlier empty-list session expectation.
The manifest now explicitly requires `[0,1,2,3]` for all 14 baseline and edited application cases,
while the full XML oracle still requires MoTrack to preserve the source's empty array. Negative tests
reject missing, extra, reordered or empty loaded manual keys even if every application stage agrees.

The XML oracle permits only the requested geometry, label, mass, mark and path edits. It retains the
typed-null coordinate padding at frame 3, the point-mass array extent, fixed flags, timing, selections
and all other content. Negative tests reject altered keys/flags/padding and consistently wrong positions
at every application stage. Native refusal tests preserve an existing destination for keys outside the
full movie, deleted original keys, changed fixed flags, singular/nonfinite transforms and malformed padding.

All 28 local native export/XML/media/reimport cases pass, including native close/reopen after source
removal, recovered paired saves, and package reopening without external movies. Core tests also combine
all seven calibrations with a strided clip without losing excluded marks. The desktop regression seeks
original frames 2 and 1, places axes and distance endpoints, saves after undo, redoes and saves again,
then reopens the native companion and saves the same calibration back to Tracker format.

All 14 new baselines and 28 edited modes passed actual Tracker load/save/fresh-process reopen
and native reimport in [PR #143](https://github.com/mgradwohl/MoTrack/pull/143), reviewed at `7e7ace4`.
[CI 42602902771](https://github.com/mgradwohl/MoTrack/actions/runs/42602902771) passed all six checks
with **95.83% combined C++ line coverage (8940/9329)**. Both archive experiments and every media byte must
survive, including the untouched image tab. These cases do not enable fixed-state toggles, key deletion,
moving reference frames, filters, numeric movie timing changes or broader movie containers.


### Movie track creation, naming and deletion

`MovieTracksFixture.java` adds a second independent mass to the pinned constant-rate MOV controls
using public Tracker 6.3.5 APIs. It runs headlessly, with a 256 MB heap and 45-second deadline;
UTC and Pacific/Kiritimati outputs are byte-identical. `movie-tracks` and `archived-movie-tracks`
bring the corpus to **46 pinned cases**, preserving all previous fixture bytes and expectations.
The archive contains the unmodified secondary image experiment and all nine original-style members.

The original selected `movie mass` is 2 kg with marks at frames 0 and 2. `other mass` is 3 kg with
frame-1 image (6,8), world (2,3), and frame-3 image (10,12), world (4,2). Expectations follow
X=(x-2)/2, Y=(20-y)/4. Empty raw manual-key arrays load as [0,2] and [1,3], respectively.
A description contains both names as ordinary prose and must survive every edit unchanged.

Every scenario first changes the first mass to 5 kg and adds frame-1 image (8,12), world (3,2).
Seven subsequent scenarios run through linked TRK, existing mixed-tab TRZ, interrupted/recovered
paired TRZ, and a new portable MOV package (28 modes):

- Rename either the selected or unselected source mass to `élève β & <B>`.
- Create a 4 kg mass `nouvelle β & <C>` at frames 0 and 3, image (8,4)/(16,8), world (3,4)/(7,3),
  plus an empty 1 kg mass. Independently checked defaults are red, visible, unlocked Diamond with trail.
- Delete the selected mass, unselected mass, or both; preserve the original identities of survivors.
- Replace the selected source mass with a new 7 kg track of the same name at frame 3, image (14,0),
  world (6,5). The deleted selection is cleared and cannot attach itself to the new identity.

The native probe undoes/redoes every authoring operation, saves/reopens a native companion, removes
the original project, then exports. Archive modes verify both experiments; paired mode recovers after
standard output commits; package mode removes all external movie copies. Whole-XML expectations
permit only the stated edits, complete movie hashes and untouched ZIP records are checked, and native
reimport must match independent values. Session checks require exact identities, manual keys,
selection, appearance, measurements, calibration, every movie frame/timestamp and fresh-JVM resave.
Negative oracle tests reject consistently wrong data at all three stages as well as individual losses.

All 28 export/oracle/reimport cases passed actual Tracker acceptance in
[PR #144](https://github.com/mgradwohl/MoTrack/pull/144) at reviewed head `951d92a`, with all six jobs
and 95.83% combined line coverage passing in [CI 42610128356](https://github.com/mgradwohl/MoTrack/actions/runs/42610128356). This is scoped phase-3 coverage for
[MoTrack #65](https://github.com/mgradwohl/MoTrack/issues/65), not reproduction of Tracker #10's
historical file/Open Recent problem, broader view preservation or full movie interchange.


### Media-backed independent vectors

`MediaVectorsFixture.java` authors three independent tracks through public Tracker 6.3.5 APIs over
frozen `linked-images`/`linked-mov` controls. It never opens Java video or a GUI on the authoring host.
Compile it and the existing `ArchiveImagesFixture`, `ArchiveMovieFixture` and `TrackerReference` with
the pinned JDK 17 (`javac -encoding UTF-8 -cp tracker-6.3.5.jar`). Run with `-Djava.awt.headless=true`,
`-Xmx256m`, a private home/temp directory and a 45-second deadline. Generator arguments are the source
fixture directory, a fresh output directory and `images` or `movie`. Package the unchanged secondary
image experiment using the existing archive generators. UTC and Pacific/Kiritimati generations match
byte-for-byte. The four acceptance cases start at **0 ms**; the optional final `negative-time` generator
argument retains the original **-250 ms** variant for explicit defect diagnostics. These six new cases
bring the corpus to **52 pinned cases**; all previous 46 cases are unchanged.

| Track | Original frames | Image tails | Image components | Calibrated components |
| --- | --- | --- | --- | --- |
| vector A | 0, 2 | (20,4), (16,4) | (3,4), (-4,-2) | (1.5,-1), (-2,0.5) |
| vector B | 1, 3 | (20,20), (30,20) | (-3,0), (0,0) | (-1.5,0), (0,0) |
| empty vector | none | none | none | none |

Expected geometry follows X=(x-2)/2, Y=(20-y)/4; translation-free components are (dx/2,-dy/4).
Each project retains the selected `vector A` and a description containing both names as ordinary text.
Each archive includes the untouched second image experiment, complete media and opaque support records.
Six independent scenarios exercise both media kinds through linked TRK, existing mixed-tab TRZ,
interrupted/recovered paired TRZ and new portable packages (48 modes):

- `samples`: replace A frame 0 with tail (0,0), components (4,4); delete its frame 2; add frame 3 with
  tail (0,12), components (4,4); add the empty track's first sample at frame 2, tail (32,0), components (-2,-4).
- `geometry`: move the origin to (10,18), rotate 90 degrees, use nonuniform scales (4,8) and label cm;
  trim to frames 1/3 with stride 2. Original image geometry remains. Live analysis includes only B at
  frames 1/3 at 0/250 ms, with components (0,0.75)/(0,0) and magnitudes 0.75/0; A frames 0/2 stay saved outside the clip.
- `empty`: remove all samples while retaining all three tracks and source null-array padding.
- `authoring`: rename selected A to `élève β & <B>`, delete B, create `nouvelle β & <C>` with frame-3
  tail (32,0)/components (-2,-4), and create `new empty vector`. New tracks are visible, unlocked,
  magenta BoldArrow with trails; original appearance remains unchanged.
- `replace`: rename unselected B, delete selected A, then create a new identity named `vector A` with
  frame-2 tail (32,0)/components (-2,-4). The deleted selection must stay cleared.
- `delete-all`: remove all three vectors while preserving axes, coordinates, media, timing and notes.

Every operation is undone/redone before native saving; the source project is removed before native
reopen/export. Complete XML expectations, untouched ZIP records and all media hashes are checked.
Portable exports remove original external copies. Session checks require normal first drawing,
independent image/calibrated components and magnitudes, identities/selection/appearance, all original
media frames/times, actual Tracker save/fresh-process reopen and native reimport. Archive sessions
visit and separately reopen both tabs. Negative oracle tests reject wrong values even when all three
application snapshots agree with each other. Existing snap, precision, frame, identity, schema and
atomic-replacement guards remain covered. All four baselines and 48 edited modes passed actual
Tracker application acceptance in [PR #145](https://github.com/mgradwohl/MoTrack/pull/145), reviewed at
`23b3a10`, with all six checks and 95.83% combined C++ line coverage passing in
[CI 42620528465](https://github.com/mgradwohl/MoTrack/actions/runs/42620528465).

The first application run at `a1a9ee3` exposed [#146](https://github.com/mgradwohl/MoTrack/issues/146):
Tracker 6.3.5's live vector datasets omit negative experiment times. The original image/MOV TRKs are
retained byte-for-byte as `negative-linked-images.trk` and `negative-linked-movie.trk`, with the original
correct expectations. A frame 0 at -250 ms should have components (1.5,-1), magnitude sqrt(3.25), and
B frame 1 at -125 ms should have components (-1.5,0), magnitude 1.5. Tracker omits both analysis rows;
A frame 2 at zero and B frame 3 at 125 ms remain. Raw samples survive load/save/reopen. The exact
negative-time rejection in `Vector.refreshData` was verified in the pinned JAR's bytecode, as well
as the recorded source candidate. The diagnostic requires this precise loss and all unaffected data,
labels its report `compatibility_accepted: false`, and is excluded from native-export acceptance.
The ordinary validator still rejects those missing rows. No helper filters or fabricates live data,
and no time origin is changed during a tested save. Full negative-time vector analysis parity remains
open in #146; the 48 acceptance modes use the separately generated zero-origin fixtures.


### Varying and partly fixed vector calibration

`KeyedVectorCalibrationFixture.java` applies public `ImageCoordSystem` setters to the frozen
positive image/MOV vector controls. Bits 1/2/4 fix origin/angle/scale; flags 0 through 6 cover all
seven nonconstant combinations. Compile/run with the same headless JDK 17, private directories,
256 MB heap and 45-second deadline described above. Arguments are the original vector fixture
directory, a fresh output directory and `images` or `movie`. The existing archive generators add
the unchanged secondary image experiment and opaque support records. All 63 generated files are
byte-identical under UTC and Pacific/Kiritimati. No MoTrack output supplies expected values.
These 28 cases bring the corpus to **80 pinned cases**, preserving the original 52 cases and metadata.

The initial PR #147 application run at `c7c18da` caught a harness-contract mismatch: the new manifest
listed four experiment-time observations, but `TrackerSessionReference.snapshot` deliberately returns
the first and last clip times. The manifest now requires those two endpoints; all four source-media
timestamps remain independently required in `session_media.frames`. No fixture, geometry, calibration,
timing value or helper behavior changed. Regression checks pin that distinction and reject corrupted
intermediate media timestamps. The captured first baseline retains every expected vector component
and calibration value through load/save/reopen; the final reviewed revision subsequently passed all acceptance cases, as recorded below.

Source keys are frame 0: origin (2,20), angle 0, scale (2,4); frame 2: origin (10,18), angle 90,
scale (4,8). Public fixed setters normalize the appropriate fields. Raw vectors remain exactly the
original three tracks. Independent expected components use dx/scaleX and dy/scaleY followed by
orthogonal rotation with the image Y direction reversed. Magnitude is the Euclidean norm. All four
original media times and complete frame hashes are retained; time origin remains zero.

One combined edit exercises each calibration through linked TRK, portable package, existing TRZ
and interrupted/recovered paired saving for both media kinds (56 modes): set distance at frame 2
to 1 cm for an 8-pixel horizontal segment; set frame-2 axes at (12,16), angle 0; set frame-1 axes
at (6,14), angle -90. Existing keys and fixed flags remain; a new frame-1 key appears except when
both origin and angle are fixed. Replace A0 with tail (0,0), components (4,4); delete A2; add A3
with tail (32,0), components (-2,-4). Vector B and the empty vector remain untouched.

| Flags | A0 components | A3 components | B1 components | B3 components |
| --- | --- | --- | --- | --- |
| 0, 1 | (2,-1) | (-0.25,0.25) | (0,-1.5) | (0,0) |
| 2, 3 | (1,2) | (-0.25,-0.25) | (0,-1.5) | (0,0) |
| 4, 5 | (0.5,-0.25) | (-0.25,0.25) | (0,-0.375) | (0,0) |
| 6 | (0.25,0.5) | (-0.25,-0.25) | (0,-0.375) | (0,0) |

Every edit is undone/redone; native saving and reopening occurs after original-project removal.
Whole-XML oracles retain coordinate/vector null padding, descriptions, units and all other records.
Archive checks retain both experiments and every untouched compressed record; packages remove their
external media. Negative tests reject wrong raw/calibrated geometry, flags, keys, padding, timing,
selection, media and consistently wrong application results. Native tests also combine strided clips
with saved outside-clip samples, reject tails at or within eight pixels of another frame's origin,
and require fixed origins to use the last loaded key.

All 56 local native exports, independent XML/media oracles and native reimports pass. All 14
headless reference imports match independent coordinate expectations. The 28 baseline application
sessions and 56 edited application modes passed actual Tracker load/draw/save/fresh-JVM reopen and native reimport at reviewed revision `dc8fed8` in [PR #147](https://github.com/mgradwohl/MoTrack/pull/147). All six checks passed with 95.86% combined C++ line coverage in [CI 42655960136](https://github.com/mgradwohl/MoTrack/actions/runs/42655960136). This is independent-vector coordinate saving,
not fixed-flag editing, key deletion, linked vectors, mixed-track snapping or moving reference frames.

### Saving both archive experiments

The existing independent `multitab-images` and mixed MOV/image `archived-movie` fixtures now enable
`archive-group-forward` and `archive-group-reverse`. No fixture bytes or original expectations change.
The first experiment changes its mass to 5 kg and adds frame 1 at image (8,12), world (3,2).
The second changes its independently authored mass to 7 kg and adds frame 1 at image (9,11),
world (3.5,2.25). Both retain the fixed origin (2,20) and scales (2,4).

The native probe uses ordinary edit commands with undo/redo, saves separate native companions,
relocates them into a Unicode directory, removes the original archive and original companion paths,
and reopens both companions. The reverse mode reverses the submitted document order. All edits
are then written in one standard archive operation. This verifies the writer's handling of independent
native reopenings, not shared group persistence/recovery.

The independent Python ZIP oracle patches each experiment separately and compares complete XML,
all media/opaque bytes, local compressed records, central metadata, physical order and archive comment.
The real Tracker harness must load the resulting archive, save both loaded tabs, freshly reopen each
saved experiment in a separate JVM, check its own expected mass/marks/world values/keyframes/media,
and reimport both into MoTrack. Unit tests reject wrong edits in either member and a completely
unedited second member. All four modes passed actual Tracker acceptance in merged #152 at `e73ea6f`,
with all six checks and 95.88% combined coverage in CI 42672882606 attempt 2. #154 preserves the same
237 edited-case inventory, including these four modes, with 95.89% combined coverage.

The current group-persistence extension retains this independent-companion route. Before releasing
the original owner it also writes one version-6 native group, relocates it, then removes the original
input and every separate companion. Reopening only that group must retain both persistent member IDs,
the original archive digest, one shared owner and both edited projects. Its standard export must be
byte-identical to the independent-companion export. All four extended native modes and their independent
XML/ZIP/media/reimport oracles passed. Merged #155 at `a672849` passed all six checks and review in
[CI 42737686781](https://github.com/mgradwohl/MoTrack/actions/runs/42737686781), with 95.94% combined
coverage and the same 237 edited actual-Tracker cases, including all four group modes.

The dependent paired-group extension keeps both preceding export checks and then interrupts
`writePairedArchiveGroup` after the standard output is current. It destroys the group/document owners
and removes the previous shared native file before explicit journal recovery. The recovered native
file must retain the group/member IDs, original payload digest, both edited models and one shared
owner; reverse mode also checks reversed member ordering. Recovered standard bytes must still equal
the independently verified export before the existing actual-Tracker acceptance stages run. Merged
#156 at `a8e6e83` passed all six checks and review in
[CI 42738323793](https://github.com/mgradwohl/MoTrack/actions/runs/42738323793), with 95.98% combined
coverage and all 237 edited actual-Tracker cases. The three known defects remained unaccepted.

The current live-group extension retains all those checks, then loads the recovered group into
`ArchiveGroupSession`. A frozen save completes after a new edit and must leave the group dirty;
undoing that edit must not clear the invalidated save point. Another paired save is interrupted,
registered and explicitly recovered. Recovery must leave both current save points invalid until a
fresh complete-group save succeeds. Reopened member IDs/models and final standard bytes must still
match the preceding independently verified exports before actual Tracker acceptance. All four extended
native modes, both reimports and independent XML/ZIP/media oracles pass locally, with identical results
in both orders. Merged #159 at `c72b6de` passed all six checks and review in
[CI 42745307223](https://github.com/mgradwohl/MoTrack/actions/runs/42745307223), with 96.07% combined
coverage (9537/9927), all 237 edited actual-Tracker cases and the three known defects still unaccepted.
No fixture bytes, original expectations or case-inventory entries changed.

The current workspace-routing extension performs the same live-group sequence through
`WorkspaceSession`. It switches/hides the other member while retaining the first member's tracking
token, requests complete-group saves from the hidden member, and routes interruption/recovery through
the source owner. All preceding independent-companion, source-removal and XML/media oracles remain.
All four extended native routes, both reimports, XML/ZIP/media oracles and byte equality pass locally.
All 10 Windows CTest groups pass serially with 96.11% coverage (9819/10216). PR #160 at reviewed head
`a8a7148` passed all six checks in [CI 42753586627](https://github.com/mgradwohl/MoTrack/actions/runs/42753586627),
with 96.18% combined coverage (9849/10240), all 237 edited Tracker cases including these four modes,
and three known Tracker defects still explicitly unaccepted. Desktop tab/job/close-discard integration
remains later work. See [workspace ownership](../../docs/workspace-sessions.md).
