# MoTrack

MoTrack is a planned desktop application for measuring motion in video, plotting the results, and comparing measurements with mathematical models. It aims to bring workflows and existing experiments from [Open Source Physics Tracker](https://github.com/OpenSourcePhysics/tracker) to a C++ application for Windows, macOS, and Linux.

## Project status

MoTrack is in early development. The desktop prototype opens local movies directly, records new clips from a camera, or imports Tracker `.trk` files with attached local movies and image sequences. It displays point-mass marks on the frame and in a table, draws imported Tracker vectors as arrows, imports saved image calibration, supports distance calibration and manual marking with undo, plots position and velocity, and exports the selected clip's measurements to CSV. See the [migration plan](docs/migration-plan.md) for scope and acceptance criteria.

**Planned change:** MoTrack will keep opening Tracker files, but will save only its own `.motrack` files. This version can still save Tracker files. Saving them will be removed only after `.motrack` can replace it, also for moving an experiment with its video and for saving several experiments ([steps](docs/migration-plan.md#saving-and-tracker-files)).

## Development

The [full-port plan](docs/migration-plan.md) records requirements, current completion status, proposed
architecture, implementation dependencies, and the tests required before claiming Tracker parity.

- C++23 and CMake, with Clang/LLVM on Windows, macOS, and Linux.
- Qt 6 Widgets for the desktop interface, Qt Multimedia for cameras, FFmpeg for video decoding and recording, and libarchive for Tracker experiment archives.
- GoogleTest and CTest, with a 90% minimum line coverage gate for handwritten production C++ from the first code change.
- [TaskSmack](https://github.com/mgradwohl/tasksmack) is the reference for build presets, test organization, and LLVM coverage reporting.
- See [Contributing](CONTRIBUTING.md) for coding conventions and LLVM checks.

The project targets desktop workflows. Browser support is out of scope.

The application runs without Java or Swift installed. It uses native Qt, FFmpeg, libarchive, and
operating-system libraries. Java is used only in development tests against the original Tracker;
it is not shipped with MoTrack or used to read and write experiments.

### Build the prototype

Run the setup script after cloning. It installs the [pinned toolchain](CONTRIBUTING.md#pinned-toolchain) that CI uses (LLVM 23, with Apple Clang as the macOS compiler) through the platform package manager, installs Qt, FFmpeg, and libarchive in the checkout's ignored `.dev-tools` directory ([shared with its worktrees](CONTRIBUTING.md#developer-setup)), checks the result, and builds and tests the app. Add `-DryRun` or `--dry-run` to see what it would install first.

**Windows x64** (PowerShell 7 with WinGet available)

Windows includes only Windows PowerShell 5.1. If `pwsh` is not installed, install PowerShell 7 first, then run setup from a new PowerShell 7 window:

```powershell
winget install --id Microsoft.PowerShell --exact --source winget
```

```powershell
.\tools\setup-dev.ps1 -Build
```

**Ubuntu 24.04 x64 or macOS** (Bash, with Homebrew on macOS)

```sh
./tools/setup-dev.sh --build
```

On Linux, MoTrack needs the PulseAudio client library (`libpulse0`, which setup installs) to start at
all, because Qt Multimedia links it.

Run `build/dev/motrack` (`motrack.exe` on Windows) from an [activated developer shell](CONTRIBUTING.md#developer-setup) and open `tests/fixtures/image-sequence.trk` or `tests/fixtures/movie.trk` from the File menu. Use the controls below the image to play, pause, or step through the clip. The interface follows the system's [preferred languages](#languages). Numbers are shown with the decimal mark of your regional format settings; Tracker instead follows the interface language chosen in it, or its own decimal-separator preference, so with German regional formats and Tracker set to English, MoTrack shows `0,75` where Tracker shows `0.75`. Saved files and CSV exports always use `.`.

[Supported movie formats](docs/media-formats.md) lists the containers and codecs MoTrack opens, each verified with a test clip, the ones it does not open, and the known defects. MoTrack decodes with its own FFmpeg, so the list does not depend on the codecs installed on the computer. A movie file that ends early, because a copy or download was interrupted or a recording stopped, opens with the frames that are complete. MoTrack leaves out a damaged or incomplete last frame, and a note in the status bar says that the video seems to be cut short; point to it to see why and how many frames were left out. Some cuts leave no trace, so a movie without the note can still be incomplete ([details](docs/media-formats.md#files-that-were-cut-short)).

Directly opened movies use quarter-turn rotation and reflection metadata. Tracker project imports retain their encoded frame coordinates.

Movie frames are converted to RGB with the colour range and YCbCr matrix (BT.601, BT.709, BT.2020, FCC or SMPTE 240M) that each frame declares. A YUV frame that declares no range is treated as limited range, and one that declares no matrix, or a matrix FFmpeg cannot convert such as YCgCo, as BT.601. BT.2020 constant-luminance frames use the BT.2020 non-constant-luminance matrix, and no HDR (PQ or HLG) transfer function is applied. The conversion decides the colours shown and the pixels that AutoTracker matches.

This differs from Tracker on purpose ([#261](https://github.com/mgradwohl/MoTrack/issues/261)). Tracker 6.3.5 converts every movie frame with BT.601 and ignores the frame's colour tags. It treats a frame as full range only when FFmpeg decodes it to a JPEG-range (yuvj) pixel format, as for Motion JPEG and 8-bit full-range H.264. Movies without a matrix tag, in limited range or decoded to yuvj, therefore use the same matrix and range in both applications, though not identical pixels: Tracker scales into BGR24 with FFmpeg's area filter, MoTrack into RGBA with its bilinear filter. Two kinds of movie convert differently: movies tagged BT.709, BT.2020, FCC or SMPTE 240M, and full-range movies that decode to other formats (10-bit, NV12, or full-range VP9 and AV1). For them MoTrack shows different colours, AutoTracker's matches can differ from Tracker's, and the RGB-region sampling kernels (not yet available in the workspace) measure different values than Tracker would. The workspace does not yet indicate this ([#379](https://github.com/mgradwohl/MoTrack/issues/379)).

Use File → Open images to start from an image sequence. Enter its frame rate when known, or enter zero to analyze by frame number.

Choose a point mass in the [track list](#track-list) or the toolbar, or create one in the Tracks menu. Shift-click an image to mark the selected point mass and advance one clip step. Shift+Enter repeats the previous mark. The Tracks menu also lets you rename a point mass, set its mass, delete it, or remove its mark on the current frame; renaming and setting the mass take you to the [inspector](#inspector). Within an experiment, every track needs its own name, as in Tracker: a name that any other track has is refused, including one of a vector, a measuring tool or a track MoTrack cannot edit. A name is also refused when Tracker files cannot store it: one that contains a comma, a semicolon, `]]>` or a control or invisible formatting character, that is exactly `null`, or that is longer than 4096 characters. The same rules apply to vectors and to MoTrack-only documents. A refused name stays in the inspector with the reason, which names the rule it breaks, so you can correct it. A file that already has tracks with the same name still opens. Use File → Export measurements to save the current marks as CSV, or File → Export plot data to save the selected series with its frame numbers, times when available, and units. Use File → Save MoTrack copy as to keep the current tracks, calibration, and media references in a `.motrack` project. Keep externally linked media in place when reopening it.

Open a Tracker `.trz` experiment archive from the same project chooser. Every experiment gets a tab, and each can be edited independently. Unopened tabs create their full editor only when selected. Saving the archive includes all member edits and retains its media and unknown files. A `.motrack` copy embeds the complete archive, so it can reopen after the original archive is removed. MoTrack never extracts archive members with unsafe names, such as the absolute `C:/Users/…` files some Tracker 6.1 exports contain, and the status bar reports them. Saved `.trz` files leave out the ones that only duplicate another member and keep the rest unchanged; their names can show the original author's folder or user name. Unlike Tracker, MoTrack refuses an archive whose project name is unsafe, and does not open a project that uses an unsafe-named file. macOS `__MACOSX` files are not shown as experiments. A project that cannot be read is reported while the others open, and the **Experiments** menu lists it with the reason ([details](docs/native-format.md#unsafe-and-non-project-archive-members)).

A point-mass step that a Tracker file saves without a usable position, such as `NaN`, opens as a frame without a mark, as in Tracker, and the status bar says how many such steps were ignored ([#229](https://github.com/mgradwohl/MoTrack/issues/229)). One case differs from Tracker: Tracker keeps a step saved with an infinite coordinate, which MoTrack cannot show, so it ignores that step too.

Tracker `.zip` experiments, such as those in the Tracker Home Library and ComPADRE, open exactly like a `.trz`, with the same member rules. A `.zip` that holds no Tracker project is refused with a message, as in Tracker. Three cases differ from Tracker: a `.zip` of numbered images opens as a video in Tracker, which MoTrack cannot yet do ([#347](https://github.com/mgradwohl/MoTrack/issues/347)), so extract the images and use **Open images…**; a `.zip` that holds both a project and numbered images at its top level opens as the experiment in MoTrack and as the image video in Tracker; and `.jar` archives are not opened. Like Tracker, MoTrack never writes into the `.zip`. The first **Save** asks for a `.trz` Tracker archive, offering the `.zip`'s name in the same folder (or the next free name, such as `Lab (2).trz`, when that archive or its companion already exists), and writes it with its `.motrack` companion. Later saves update that pair ([details](docs/native-format.md#live-archive-group-records-and-checkpoints)).

Projects, videos, and image sequences open in the same workspace. Switch or reorder tabs without resetting their playheads or undo histories. The tab × and **Hide experiment view** hide a view and retain its edits; reopen it from **Experiments**. **Close project…** closes the entire source, including hidden archive members, after Save/Discard/Cancel. Closing the window resolves every project before releasing any. **Save all projects** saves each modified source once, including hidden experiments. Failed or canceled saves retain the unsaved records. If two modified copies share a save destination, save one under a different filename before using Save All or saving both during close. Cross-tab import remains unfinished.

Open a Tracker **tabset** (a `.trk` that lists other files) from the same project chooser to open every listed
experiment, archive, video or image in order, each as its own project. Files are found next to the tabset first,
then in the working directory, then at their recorded absolute path, so a copied folder keeps working. MoTrack asks
you to locate a missing file, opens each file once even when Tracker listed an archive once per experiment, and
lists anything it could not open. An entry that names one experiment inside an archive (`lab.trz!/run.trk`, as a
published tabset does) opens just that experiment, as Tracker does: the archive's other experiments stay hidden in
**Experiments**, and edits save back into the archive. **File → Save tabset as…** writes a tabset that Tracker can open, offering the
tabset you opened last and always ending in `.trk`; saving over a tabset changes only the entries that changed and
keeps those whose files did not open, and keeps an archive experiment's entry in that form. It lists each project's saved Tracker file, or an unchanged single video or
image, in tab order; a `.zip` experiment is listed as the `.zip` until it is saved as a `.trz`. A project with
unsaved changes is saved first or, if you choose not to, listed as last saved; a failed or canceled save writes no
tabset. MoTrack-only copies, image sequences and changed raw media are listed as not included until saved as
Tracker projects. Saving waits until every file has finished opening.

**File → Revert experiment…** discards changes in the selected experiment after confirmation, returning
to its last saved state (or its opened state before the first save). It clears that experiment's undo
history and resets its view to the first clip step; other experiments keep their edits and histories.
A pending save, unresolved recovery or divergent Tracker/native pair prevents reverting until a fresh
paired save establishes a common state. Cancel keeps the current editor and edits. Revert does not
reload externally changed files.

### Try a sample experiment

[`samples/`](samples/README.md) has real Tracker experiments to open with **Open project**. Each one has its own author
and license, which that page lists. **It also says which of their results are not right in MoTrack yet.**

### Open files from the desktop

Pass files on the command line (`motrack "My experiment.trk" clip.mov`), drop them anywhere on the
workspace window, including an open experiment, or open them from Finder on macOS. `.trk`, `.trz`,
`.zip` and `.motrack` files open as projects, image files as one-image sequences with unknown timing, and
anything else as a video. Files open one at a time in the given order, each in its own tab; the last
one is selected. Paths may contain spaces and any Unicode characters, and Windows paths may exceed
260 characters. Missing, unsupported and failed files, folders and web links are listed together
afterward, and the others still open. **Cancel selected open** stops the remaining requested files.
Dropping a file never moves or deletes it. A file that is already open, including by another
spelling of its name or as the file it was last saved to, is selected rather than opened a second time.
**Open project…** and **Open video…** in the menu check the same way, and the status bar says the
file is already open. Files chosen in the menu open one at a time after any requested files, and wait
while a save, revert or close question is shown. Until one starts opening it is listed as
"Checking…", and **Cancel selected open** removes it; canceling a requested file leaves it queued.
**Open images…** always starts a new image-sequence experiment with the timing you choose.

Unlike Tracker, a single video dropped on an experiment opens in a new tab instead of replacing that
experiment's video ([#257](https://github.com/mgradwohl/MoTrack/issues/257)), and an image opens alone
instead of offering its numbered sequence ([#256](https://github.com/mgradwohl/MoTrack/issues/256));
use **Open images…** for a sequence. MoTrack has no single-instance mode, as in Tracker: on Windows and
Linux each double-clicked file starts another MoTrack window, while macOS sends it to the running one.
Separate windows never share edits. If a project file was changed, deleted or cannot be read since a window opened or
last saved it, **Save** asks first and replaces nothing without your answer
([how it asks](#save-a-tracker-project-and-its-motrack-companion), [#255](https://github.com/mgradwohl/MoTrack/issues/255)).

Choose Tracks → New vector to create an independent vector track, or select an imported vector in the toolbar. Shift-click the tail, then Shift-click the tip to create or replace its arrow on the current frame and advance one clip step. Escape cancels a pending tail; switching frames, tracks, or tools also cancels it. Shift+Enter copies the preceding arrow to the current frame. Rename track, Delete track, Delete mark on this frame, and Undo/Redo work with vectors as well as point masses. Vector tails and components are saved in image pixels and survive reopening a `.motrack` project. Motion plots and measurement CSV export still cover point masses; dependent vector sums are not yet supported.

New Tracker imports also keep their original XML inside the saved `.motrack` file, including settings MoTrack cannot yet edit. Supported imported projects can also be saved back to standard Tracker files as described below; full interchange coverage remains unfinished. Standalone movies and images still use external files. Older native projects still open; archive-backed ones need their original `.trz` until resaved with this version. A project saved by this version uses native format version 7, which earlier MoTrack versions refuse to open; the Tracker file saved beside it stays readable everywhere. Data discarded by earlier versions cannot be recovered. See [native document compatibility](docs/native-format.md#version-7).

A `.motrack` project that has lost saved data, or whose checksum no longer matches, still opens when MoTrack can do so without guessing. The status bar says so, and **Show lost data…** lists what was lost. A track that lost data it needs is hidden, shown as "(data lost)", and cannot be edited, but what remains of it stays in the file. MoTrack never saves over a file in which it found damage: **Save** asks for a new name. Tracker export, tabsets and measurement CSV files leave such a project or its hidden tracks out, and say so. A project that cannot be opened without what it lost is refused with that list, and its file is not changed. MoTrack cannot restore lost data ([details](docs/native-format.md#missing-data)).

### Track list

The list at the side of each experiment and the toolbar's track box show the same tracks and share one selection. **View → Tracks** shows or hides the list. Point masses, vectors and the other tracks come first, then the axes and the calibration and measuring tools. Each experiment keeps its own selection, which isn't saved. Opening a file selects the track that was selected when Tracker saved it. If the file names none, MoTrack selects the first point mass or vector.

MoTrack keeps tracks it cannot edit yet, such as a center of mass, the axes or a tape measure. You can select them, but not rename, mark, plot, track or delete them. Commands for editing them are disabled, or the status bar says why nothing happened. Point to a track in the list to see its Tracker class, why it can't be edited, and whether it uses a deleted track, which prevents saving Tracker files.

After you delete the selected track, nothing is selected, so the next Shift-click cannot mark its neighbor. Undoing a deletion or redoing a creation selects that track. Any other undo or redo keeps your selection, and the status bar names the track that changed. If a track or the experiment changes while a dialog, menu, vector or AutoTracker match is waiting, the result is not applied to another track. Usually the status bar says why; opening another experiment just ends a waiting vector or AutoTracker run.

### Inspector

The inspector, below the track list, shows the selected track. **View → Inspector** shows or hides it. Under **Track** you can change a point mass's name and mass, or a vector's name. Type the new value and press Enter, or move to another field; Escape puts back the current value. A value that can't be used stays with a warning under the field that says why, and nothing changes until you correct it. Numbers can be typed in your regional format or with a decimal point, and may end with the field's own unit, such as `2.5 kg`. A mass that the file doesn't save shows Tracker's default, marked "(default)"; it is only saved after you change it. Each change is one step of **Edit → Undo**, which names it, such as "Undo Mass of Ball". While a field holds text you haven't committed, Ctrl+Z undoes your typing; otherwise it undoes the last change to the experiment.

**Frame** shows the selected track's mark or vector at the displayed frame, in image pixels from the top left and, once the experiment has a coordinate system, in its length unit with y upwards, read-only: change marks on the video. For a track MoTrack can't edit yet, the inspector shows its Tracker class and name and the tracks it uses; click one to select it. A track it uses that was deleted is marked "(deleted)".

**Tracks → Rename track…** and **Set mass…**, F2 in the list and the items of a track's right-click menu select that track and put the cursor in its inspector field. Where each of Tracker's track commands is in MoTrack is listed in [Tracker commands in MoTrack](docs/tracker-commands.md).

These differences from Tracker are intentional:

- A docked list and inspector replace Tracker's floating track control, its track bar's fields and the Set Name dialog. It can be moved to another side of the window, but it doesn't float. Right-clicking a track opens its menu without selecting the track.
- The list shows created point masses before created vectors. Tracker lists both in the order you created them.
- Undoing a deletion restores the same track in its old place, with its links to other tracks. Tracker adds a new copy at the end of its list ([#287](https://github.com/mgradwohl/MoTrack/issues/287)). MoTrack also selects the restored track.
- When a file names no selected track, MoTrack selects one; Tracker selects none.
- Like Tracker's Select menu, the list leaves out perspective tracks. MoTrack keeps them in the file. If the saved selection is one, MoTrack selects the first point mass or vector instead.
- A file can turn off some of Tracker's features, and Tracker then leaves the axes or calibration tools for those features out of its menu. MoTrack doesn't read that setting, so it still lists them.
- An empty name, or a mass below 1E-30, is refused with a message. Tracker ignores an empty name, and raises a typed mass below 1E-30, including a negative one, to 1E-30. A mass typed with another unit, such as `2 g` when masses are in kg, is refused; Tracker asks whether to change the mass unit.
- Every change in the inspector can be undone, including a mass. Tracker doesn't undo a mass change.

### Record a clip from a camera

Choose **File → Capture from camera…** to record a new movie experiment. Pick the camera and, where it
reports them, a resolution and frame-rate range (**Camera default** lets the camera choose). **Record**
starts and **Stop** ends a recording while the window previews the camera and shows the elapsed time
and frame count. After **Stop**, the clip is saved as a QuickTime `.mov` file named
`Capture <date> <time>.mov` in a `MoTrack` folder inside your Videos folder (Movies on macOS; Documents
if that folder cannot be used), then opens at once as a new experiment, as **Open video** does. The window
stays open for the next take. To rename or move a clip, tick **Ask where to save each recording**,
which offers **Save as…** before the clip opens. If the captures folder cannot be created or written,
MoTrack says so and asks where to save instead; **Discard recording** then drops the clip.

Closing the capture window or the workspace during a recording asks whether to stop and keep the clip
(it is saved and opened, then the window closes) or to discard it. A clip waiting for a location asks
before it is discarded. If the camera stops, disconnects or changes its frame size during a recording,
the frames recorded so far are kept and saved. A failed recording or a camera error leaves the
workspace unchanged.

Each frame keeps the time the camera gave it, so an uneven camera rate shows as uneven frame times;
MoTrack never assigns a nominal frame rate. A camera without frame times is timed by when frames reach
MoTrack, and the summary says so, along with any frames dropped because they arrived faster than they
could be recorded and any unusually long frame intervals. Clips are Motion JPEG, every frame stored
separately at a fixed high quality.

macOS asks for camera permission the first time (change it later in System Settings → Privacy &
Security → Camera). On Windows, a camera turned off under Settings → Privacy & security → Camera fails
to start with a message. On Linux, capture needs access to `/dev/video*`. Capture uses no
network connection or browser, unlike Tracker's **Video → Capture…**, and opens a new experiment instead
of replacing the current tab's video. [Camera capture](docs/camera-capture.md) covers timing, platform
backends and the other differences from Tracker.

### Save a Tracker project and its MoTrack companion

For a supported imported experiment, choose **File → Save Tracker project…**. Save a supported linked-movie, local-image or
media-free project as `.trk`, or a supported imported image/MOV archive as `.trz`. MoTrack also writes a sibling
`.motrack` file with the same name. Tracker opens the standard file directly. Existing archives retain
all experiment edits and supporting files, including members whose views are hidden.

For a standard Tracker input, ordinary **Save** updates that standard file and its MoTrack companion. **Save Tracker project…** can choose a different standard destination.
A `.zip` experiment is never replaced: its first **Save** asks for a `.trz` instead, as described above.
**Save MoTrack copy as…** remains available; once paired saving is in use, a native-only copy does not
clear outstanding Tracker changes. After reopening a native-only copy, choose **Save Tracker project…**
to select a standard destination again. MoTrack asks before replacing an unrelated existing companion.

Saving shows a cancelable progress window. The files are replaced separately, with the Tracker file
first. If interruption leaves one file unfinished, the next save offers to finish the recorded save and
then write your current edits. Changes made by another program are preserved and reported as a
conflict. Recovery never marks newer edits saved without writing them to both files.

If a project file is not as the window last opened or saved it, Save asks before it replaces anything:

- **Changed by another window or program:** **Replace** loses those changes, and **Save as…** keeps both.
- **Deleted or moved:** **Save** writes it there again.
- **Cannot be read:** **Try again** checks it once more. MoTrack never replaces such a file, but **Save as…** works.

**Cancel** writes nothing, and the window keeps its changes.

This workflow currently covers audited media-free and local-image experiments, plus complete-group
updates to existing image/MOV archives. The movie writer supports mass, mark and clip-range edits in
audited constant-rate imports after timestamp indexing; its edited-file Tracker save/reopen acceptance
has passed for the pinned linked four-frame AVI and mixed-tab MOV archive cases. Later revisions require
their own CI and review. Archived AVI output is refused because pinned Tracker cannot reopen it;
the original case and compatibility restriction are tracked in [#140](https://github.com/mgradwohl/MoTrack/issues/140).
Existing fixed, varying or partly fixed movie calibration can retain axes, distance-scale and length-label
edits through linked saves, MOV archives and paired saving, while preserving its existing fixed settings.
Movie timing, calibration fixed-state changes and track-identity edits, broader movie containers, filters and broader settings remain unfinished. An unsupported export is refused; save a MoTrack copy to retain work.
Image experiments can retain Clip Settings changes to the starting frame, ending frame and frame
interval in linked `.trk` files, existing image archives and portable image exports. All source images
and marks remain available, including those outside the selected clip; image timing stays unchanged.
Audited linked movies and archived MOV files also retain Clip Settings range and interval edits after indexing. The complete
movie and all measurements stay available; source frame numbers and numeric timing are unchanged.
The [format guide](docs/native-format.md) records the exact supported edits and compatibility evidence.

### Export a portable experiment

For a supported imported image or indexed constant-rate MOV experiment, choose **File → Export portable archive…**
and save as `.trz`. MoTrack copies the experiment and its complete linked media without conversion into
one file that can be moved and opened in Tracker. The current project keeps its original save destinations, unsaved edits and undo
history; exporting a copy does not replace ordinary Save or create a companion automatically.

Export runs in the background with a Cancel button. Missing media files are named in the error message,
and failures or cancellation before replacement keep an existing archive intact. This command currently
supports audited local-image schemas and linked MOV mass/mark/clip-range and existing calibration edits described in the
[format guide](docs/native-format.md#creating-a-portable-movie-archive). The entire movie is retained, including
frames outside the selected clip. Other movie containers, arbitrary supporting documents and newly created
standalone media projects remain unfinished.

### Analyze motion

Choose position, velocity, speed, acceleration, momentum, or kinetic energy above the plot. Set the selected point mass’s value in the Tracks menu. Select a plotted point to jump to its video frame. Enable Linear fit to see the slope, intercept, and R² for the plotted samples. R² is the squared correlation coefficient of the plotted samples. For ordinary data, it shows the same six digits as Tracker's Data Tool. It is also correct for values that are very large, very small or far from zero, where Tracker's can be missing or wrong ([details](docs/data-analysis-kernels.md#corrected-correlation)). It needs at least three samples and a quantity that varies. Position uses the frame number when the project has no known timebase. Derived quantities use frame timestamps or saved image-sequence timing, and are left blank at the clip edges and across gaps in the marks. Velocity and acceleration use Tracker's default Finite Difference algorithm: velocity from the neighbouring steps, and acceleration from Tracker's five-point estimate, so acceleration is blank within two steps of a clip edge or gap. A movie's frame times are only as precise as its timestamps (its time base, for example 1 ms in Matroska/WebM files). Frame times that are evenly spaced within that precision get Tracker's results, so constant-rate video with coarse timestamps shows no false acceleration. A file can declare a finer time base than its timestamps have: MKV or WebM remuxed to MP4 without re-encoding (for example by OBS) declares 1/16000 s while its timestamps stay whole milliseconds. When every timestamp of a movie is a whole millisecond, MoTrack therefore treats them as precise to 1 ms, like the original file ([#335](https://github.com/mgradwohl/MoTrack/issues/335)). In such a movie a frame up to 1 ms early or late can't be told from rounding. Other coarse clocks in a finer time base aren't detected, so their rounding still counts as uneven timing. Where frame times are unevenly spaced beyond it (variable-frame-rate video), MoTrack differs from Tracker on purpose. Velocity comes from the neighboring frames and acceleration from a five-point fit that both use the actual times. Tracker's formulas assume even spacing and would show acceleration for steady motion there ([#87](https://github.com/mgradwohl/MoTrack/issues/87); see [motion kernels](docs/motion-kernels.md#workspace-measurements)). Imported movies are indexed in the background and keep Tracker’s saved clip start time. If a Tracker project saves another time between frames than its movie has, for example for a high-speed camera, MoTrack stretches the movie's times by the same factor as Tracker ([#483](https://github.com/mgradwohl/MoTrack/issues/483); [details](docs/motion-kernels.md#workspace-measurements)). Playback keeps the movie's own speed.

Use Clip Settings to choose the starting frame, ending frame, and frame interval for an experiment. Existing marks keep their original frame numbers when the clip changes.

To start AutoTracker, return to a frame with a marked point mass and choose AutoTracker. It follows a small textured patch on later frames, stops at existing marks, and asks for a new manual mark when the match becomes uncertain.

To set a known distance, select Calibration Stick, click two distinct points in the displayed image, and enter their distance and unit. Undo restores the previous scale and unit.

Use Set Axes to place the coordinate origin and choose the positive x direction. The existing distance scale is preserved. Toggle the overlay from the View menu.

Use Tools → Measure distance or Measure angle to make a measurement on the current frame. The tools use calibrated coordinates when available and otherwise measure in image pixels.

Zoom from the View menu or hold Ctrl while scrolling over the video. Drag with the middle mouse button or hold Alt while dragging to pan. Fit video to view resets the display.

### Languages

MoTrack offers every interface language that Tracker offers: Arabic, Catalan, Chinese (Simplified and
Traditional), Czech, Danish, Dutch, English, Finnish, French, German, Greek, Hebrew, Hungarian, Indonesian,
Italian, Japanese, Korean, Latvian, Malay, Polish, Portuguese (Portugal and Brazil), Russian, Slovak, Slovenian,
Spanish, Swedish, Thai, Turkish, Ukrainian and Vietnamese. It uses the first language in the system's list that
it supports (Chinese for Hong Kong and Macao shows Traditional, for Singapore Simplified) and otherwise shows
English. Arabic and Hebrew use a right-to-left layout.

Terms such as point mass, calibration stick and clip settings reuse Tracker's own translations. Most other
text is machine-translated and has not yet been reviewed by native speakers; corrections are welcome (see
[Contributing](CONTRIBUTING.md#translations)). Unlike Tracker, MoTrack does not yet have a language preference
of its own; change the system language to switch.

Numbers follow the system's regional format, not the interface language: the marks table, plot axis labels and
frame number use its decimal mark, digits and minus sign without digit grouping, as Tracker's tables do, and
read-outs such as the linear fit and measured distances group digits. Saved projects, companions and CSV exports
always use classic numbers, with a `.` decimal mark and no grouping.

Number fields (mass, calibration distance, frame rate) accept the regional form, with its decimal mark and
optionally its digit grouping (groups of three; a space or apostrophe separator may be typed with an ordinary
space or `'`), and the classic form. A field refuses, and its OK button stays disabled with a note saying why:

- text with a single `.` or `,` that is not the regional decimal mark, followed by exactly three digits, since it
  could be grouping or a decimal mark: with German, Spanish, Italian or French formats `1.234`, `2.500`, `0.125`
  and `1.234e3`, and with English formats `1,234` and `0,125`. Type them without grouping, with the regional
  decimal mark: `1234` or `1,234` with German formats, `1234` or `0.125` with English ones. Other classic values,
  such as `2.5` or `29.97`, are accepted everywhere;
- text that is not a number in either form, such as `1,5` with English formats or `1,234.5` with German ones.

### Stage a local desktop build

From the activated developer shell, run:

```sh
cmake --preset stage
cmake --build --preset stage
cmake --install build/stage --prefix "$PWD/build/stage/installed"
```

Launch `motrack.app` from the install directory on macOS or run `bin/motrack` (`bin/motrack.exe` on Windows). This is a local deployment for development and smoke testing.

The staged build declares MoTrack's file types; no installer registers them yet (deferred with
release packaging, R27):

- **macOS:** the bundle declares `.motrack` as its own type, Tracker `.trk`/`.trz` with ordinary editor rank
  (an installed Tracker that claims them as their owner stays the default) and videos and images for
  Open With and Dock drops only. macOS registers the bundle once Finder has shown or launched it. To make
  MoTrack the default for Tracker files, choose **Get Info → Open with → MoTrack → Change All…**.
- **Linux:** register the staged desktop entry and MIME types for the current user, then choose MoTrack
  in the file manager's **Open With** dialog. Delete the two files and rerun both update commands to undo it.

  ```sh
  install -Dm644 build/stage/installed/share/applications/com.github.mgradwohl.motrack.desktop -t ~/.local/share/applications
  install -Dm644 build/stage/installed/share/mime/packages/com.github.mgradwohl.motrack.xml -t ~/.local/share/mime/packages
  update-mime-database ~/.local/share/mime
  update-desktop-database ~/.local/share/applications
  ```
- **Windows:** right-click a `.trk`, `.trz` or `.motrack` file, choose **Open with → Choose another app**,
  browse to the staged `bin\motrack.exe` and select **Always**. Windows then quotes each path, so spaces
  and Unicode names are passed intact.

MoTrack does not declare or claim `.zip` files on any platform, because most ZIP files are not Tracker experiments.
Open a `.zip` experiment with **Open project…**, by dropping it on the window or from the command line.

## License

MoTrack is licensed under the GNU General Public License, version 3 or later. See [LICENSE](LICENSE). Dependencies and any materials reused from Tracker retain their applicable notices and terms.
