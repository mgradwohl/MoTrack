# Camera capture

**File → Capture from camera…** records a clip from a camera and opens it as a new movie
experiment (requirement R28 in the [migration plan](migration-plan.md#requirements-and-status-matrix)).
The [README](../README.md#record-a-clip-from-a-camera) describes the workflow. This page records how
capture is built, how its timing is kept, what each platform needs, how it differs from Tracker, and
how to check it with a real camera.

## Design

| Part | Responsibility |
| --- | --- |
| `CameraSource` (`src/camera_source.hpp`) | Camera list, formats, permission, start/stop. `QtCameraSource` uses Qt Multimedia's `QCamera`, `QMediaCaptureSession` and `QVideoSink`; tests use a fake that delivers frames from another thread. |
| `CapturePipeline` (`src/capture_pipeline.hpp`) | One worker thread converts the newest frame for preview and, while recording, writes every frame. Qt 6.8's backends deliver frames to the sink on the GUI thread; the sink only puts them in a locked queue of at most 8 frames, and the worker's signals reach the window on the GUI thread. |
| `CaptureEncoder` (`src/capture_encoder.hpp`) | Writes a QuickTime (`.mov`) file of Motion JPEG frames with MoTrack's own FFmpeg, one presentation time per frame. |
| `CaptureDialog` (`src/capture_dialog.hpp`) | Camera and format choice, preview, Record/Stop, elapsed time and frame count, automatic saving or **Save as…**, discard and close. |
| `CaptureFolder`, `LockedRecording` (`src/capture_folder.hpp`, `src/recording_folder.hpp`) | The folder in which one recording waits, its locks and its state. The only code that deletes a recording. |
| `RecordingSave` (`src/recording_save.hpp`) | Saves a recording and checks what is really at the target before MoTrack's copy goes. |
| `findRecordingLeftovers` (`src/recording_leftovers.hpp`) | Finds the recordings that an earlier run left behind. |
| `WorkspaceWindow` | Owns the capture window and opens the saved clip with `openMovie`, the same path as **Open video**. |

The recording waits in [MoTrack's own folder](#keeping-recordings). When it stops, MoTrack saves it automatically to the
captures folder and only then hands it to the workspace, so an experiment's movie is always the saved
file, never one that MoTrack later deletes:

- The captures folder is `MoTrack` inside `QStandardPaths::MoviesLocation` (`~/Movies` on macOS,
  `Videos` on Windows, the XDG videos folder on Linux), created when needed; if it cannot be created,
  `MoTrack` inside the Documents location.
- The name is `Capture yyyy-MM-dd HH-mm-ss.mov` in local time when the recording stopped, with
  ` (2)`, ` (3)` … added while the name is taken. An existing file is never replaced: within one volume
  the clip is hard-linked to its name (which fails if the name exists) and the old name removed. On
  another volume, or without hard links, it is copied on a worker thread to a hidden `.<name>.<uuid>.part` file beside the target, then placed the same way, so
  the final name never shows a partial file.
- If neither folder can be created, or saving there fails, the window says why and opens a Save dialog
  instead. **Ask where to save each recording** asks every time, for clips to be renamed or kept
  elsewhere; a file chosen there replaces an existing one only after the dialog confirms it. The option
  lasts while the window is open.

A camera that fails, stops delivering or disappears from the device list during a recording ends it,
and the frames so far are kept and saved. (V4L2 reports an unplugged camera only by its
disappearance.) If no frame arrives for 5 s, the window says so.

Because an experiment often cannot be repeated, closing never discards a recording silently. Before
the file exists (while recording or finishing), Esc, the title-bar close, **Close** and closing the
workspace ask whether to stop and keep the recording or discard it. Keeping it cancels the close: the
clip is saved and opened, and then the capture window closes (the workspace stays open). A clip that
waits for its location asks before it is discarded. A save in progress is never cancelled; closing
then waits for it, and destruction finishes it before returning. If the window is destroyed during a
recording, which cannot ask, MoTrack finishes the movie and keeps it.

Frame conversion, encoding, saving, searching and deleting run on workers, not on the GUI thread, and the
window waits for their signals.

Capture opens no network listener and uses no browser.

## Keeping recordings

**MoTrack deletes a finished recording only in two cases** ([#464](https://github.com/mgradwohl/MoTrack/issues/464)): it has
confirmed that the recording is saved somewhere else, or the student has confirmed a Discard. Closing or destroying the window,
an error, a failed save, a crash and the next start are no reason. This is what MoTrack does, not a promise that a recording is
kept: a drive can fail, and other programs can delete files.

### Where they wait

- **The recordings folder** is `MoTrack/recordings` in the user's local data folder: `%LOCALAPPDATA%` on Windows,
  `~/Library/Application Support` on macOS, and `~/.local/share` or `XDG_DATA_HOME` on Linux.
- **If it cannot be used,** MoTrack uses a folder `motrack-recordings-…` in the system's temporary folder, and the window says so
  before the recording starts. This is also so if the recordings folder is fine but MoTrack cannot write to it. The system can clear
  the temporary folder at any time. If that does not work either, no recording starts.
- `MoTrack`, `recordings` and the fallback must belong to the user, must not be links, and nobody else may write to them. MoTrack
  makes them with the rights 0700 (on Windows, with those of the folder above). It never changes or uses a folder that fails a check.
- **Each recording has a folder `motrack-recording-…`** with `capture.mov` and `state.json`. Its lock file is next to it. On Linux
  and macOS, MoTrack also locks the folder itself, because a lock file can be deleted there while it is held. So two running
  MoTracks never work on the same recording.

`state.json` says what has happened: recording, finishing, finished, saving (with the target), kept (a save that the drive could not
confirm), saved, discarded or removing. The last three also say which file was meant (its number, size and time of change). If
another file is there at the next start, or if the drive cannot say which file it is, MoTrack offers it and does not delete it. The
worker that writes the movie writes the state, so it is right even if the window is gone.

### Saving

A rename can report success and move nothing if both names lead to the same file
([#478](https://github.com/mgradwohl/MoTrack/issues/478)). So MoTrack opens the target without following links and checks that it
is really this recording, outside MoTrack's own recording folders, and synced to the drive. Only then does its own copy go.

- **If the target is not certainly the recording,** nothing is deleted and nothing opens. If MoTrack still has the recording, it can
  be saved again.
- **If only the drive cannot confirm that the file is stored,** the saved file opens, and MoTrack asks whether to keep its own copy.
  Deleting it needs a second confirmation. MoTrack then compares every byte of both files first.

### Leftovers

When the window opens, MoTrack looks for recordings that an earlier run left behind. It finishes removals that were already decided.
It also removes those that are certainly saved, empty ones, and those that its own state shows were never finished and that are
certainly no movie. **It asks about every other one:** **Save…**, **Discard…** (with a second question) or **Later**, which asks again
the next time the window opens. If writing a recording fails, what was written so far is offered at once in the same way. A recording that cannot be opened can still be saved as it is. If the recording is gone and its save cannot be
confirmed, MoTrack shows where it was being saved.

A recording is left alone, without a question, if another MoTrack has it, if its folder or lock cannot be checked, if its state is
from a newer version, or, without a lock file and a finished state, until it has not changed for 24 hours. The window says so and
names the folder if the drive is full (less than 64 KB), because no lock file can be written then, and if a lock cannot be checked.

### A full drive

An unfinished movie usually cannot be opened, so MoTrack finishes it while there is still space
([#475](https://github.com/mgradwohl/MoTrack/issues/475)):

- **Before a recording:** below 1 GB of free space, the window says that a long recording may end early, and below 300 MB, that only a
  short one is possible. Below 200 MB, no recording starts, and the window names the folder and the free space.
- **During a recording,** MoTrack checks the free space about once a second, and ends the recording below 150 MB. The reserve (see
  below) counts as free space. So each recording can have at least 50 MB, if no other program fills the drive. The window says
  why. The recording is finished and saved as usual, with every frame recorded up to then.
- **If the drive gets full anyway,** for example because of a quota or another program, MoTrack uses its reserve: 64 MB that it sets
  aside in the recording's folder before the first frame. When a write fails, it deletes the reserve, writes the same data again and
  finishes the movie. The reserve has to hold the few frames that are still being encoded, and the index with about 12 bytes for each
  frame (measured).

If that fails too, what was written so far is kept and [offered](#leftovers), but it can usually not be opened.

### Limits

- **The system can clear the fallback,** and on some Linux systems it is in memory. `XDG_DATA_HOME` can also lead to such a folder.
- **Unsaved recordings use space** until someone saves or discards them, and backups can include them.
- **A crash directly after a file was moved:** MoTrack then has no copy to compare, so it says that it could not confirm the save,
  even if it worked. The same happens if the student changed the saved file.
- **An unfinished movie usually cannot be opened,** for example after a power failure.
- **The check of the free space can wait for a slow drive.** During a recording, frames can be dropped then. They are counted as usual.
  When the window opens or a recording starts, the window can wait for it too.
- **The free space does not always tell the truth.** It may not know about quotas, and some drives do not report it. Some drives cannot
  set a reserve aside. Others, such as those with snapshots (APFS, Btrfs, ZFS), may not give its space back at once.
- **Between the last check and the deletion, another program can still change files** on Linux and macOS, where files are deleted by
  name. On Windows, MoTrack holds a saved copy so that nobody else can change it. A file that was moved or linked instead has the
  same content under its new name, and is not held.
- **MoTrack only checks the usual rights of the folders** on Linux and macOS, and not all access control lists.
- **The folders are opened and locked on the GUI thread** when the window opens or a recording starts. That can take a moment if the
  data folder is on a slow network drive.
- **If a drive changes a file's times when it is closed,** MoTrack reads the whole saved file again to check it. On a slow drive, the
  save then takes longer.
- **Some drives say that data is stored before it is.** Some cannot sync files at all; MoTrack then always asks about its copy.
- **If `state.json` cannot be written,** for example on a full disk, a recording that was saved or discarded can be offered again. If
  an old "recording" also cannot be removed, a finished movie that can no longer be opened counts as never finished.
- **Where folders cannot be locked,** such as on some network drives, MoTrack removes less on its own. Recordings from another
  computer with the same home folder are not offered, because their lock cannot be checked.
- **A damaged lock that cannot be repaired** hides its recording. The window names its folder.
- **On a full drive (less than 64 KB), earlier recordings are only named.** Until there is space, MoTrack neither offers them nor frees
  the space that it could, such as the reserve of a recording that crashed. If the drive also cannot lock folders, the window can
  name a recording that another MoTrack is using.
- **On a shared account,** the next student is offered the recordings of earlier ones: time, length and size, but no picture.

Paths can contain a student's name, so they are shown only in the window, never in logs.

## Timing

Each frame keeps the presentation time the platform's camera layer gives it, in microseconds: the
Media Foundation sample time on Windows and the V4L2 buffer time stamp on Linux (`QVideoFrame::startTime`),
and the AVFoundation sample buffer time on macOS. Qt 6.8 to 6.11's macOS backend puts the previous
frame's time in `startTime` and the frame's own in `endTime` (fixed for Qt 6.12 by qtmultimedia
`b423e7ee8f`; [#303](https://github.com/mgradwohl/MoTrack/issues/303)). MoTrack therefore reads
`endTime` there; reading `startTime` would shift every frame interval by one frame. The first recorded
frame is time zero; later frames keep their offsets from it, stored at the QuickTime track's 1/90000 s
timescale (an offset is rounded to the nearest 11.1 µs). The movie index then reports those offsets as
the experiment's frame times, so an uneven camera rate stays uneven in plots, tables and derivatives.
MoTrack never substitutes a nominal frame rate.

- A camera that supplies no frame times is timed by when each frame reached MoTrack (a monotonic
  clock), and the summary says so.
- A frame that does not advance past the previous one at the track timescale, or that lacks the clock
  the recording started with, is skipped and counted.
- When frames arrive faster than they can be written, the arriving frame is dropped and counted. The
  remaining frames keep their real times; the summary reports the number dropped.
- Frames lost before they reach MoTrack (in the driver or the camera's buffer pool) cannot be counted.
  Their trace is a long interval, so the summary reports intervals longer than 1.5 times the median,
  with the longest.

Frame dimensions are those of the first frame. A camera that changes its frame size during a recording
ends the clip at the last frame of the original size, since scaling would distort the geometry and any
calibration. Rotation and mirroring flags on camera frames are not applied; the clip is stored as the
camera delivers it.

## Recording format

Motion JPEG stores every frame independently, so each frame decodes on its own and seeking is exact.
MoTrack writes it with a fixed JPEG quantizer of 4, in full-range BT.601 4:2:0, which keeps flat colours
within a few levels of the source (`CaptureEncoder` tests). A camera frame in video range (16–235) is
expanded to that full range when it is recorded, so black is 0 and white 255 in the movie, whatever layout
the camera delivers ([#373](https://github.com/mgradwohl/MoTrack/issues/373)); recordings made before that
fix from YUV 4:2:0, NV12, NV21, YUYV or UYVY cameras stored the unexpanded levels and read about 16 for
black and 235 for white. The preview and the recorder each build one conversion context per camera layout,
size and range ([#369](https://github.com/mgradwohl/MoTrack/issues/369)). Expect a few megabytes per second at 720p30
and several times that at 1080p. A camera mode that delivers Motion JPEG itself is decoded and
re-encoded; passing its frames through unchanged is
[#304](https://github.com/mgradwohl/MoTrack/issues/304).

MoTrack records with its own FFmpeg rather than `QMediaRecorder`. In Qt 6.8.3, Qt's FFmpeg recorder
passes no bit rate or quantizer to FFmpeg's built-in encoders (Motion JPEG, MPEG-4 Part 2), so they run
at FFmpeg's 200 kb/s default, and its H.264 path depends on a hardware encoder on Linux (VA-API or
NVENC). Writing the movie in MoTrack keeps quality, container and timing the same on every platform and
lets tests record synthetic frames without a camera.

## Platform requirements

Qt 6.8 Multimedia uses its FFmpeg media backend by default on Windows, macOS and Linux
([`qplatformmediaintegration.cpp`](https://github.com/qt/qtmultimedia/blob/v6.8.3/src/multimedia/platform/qplatformmediaintegration.cpp)).
That backend reads cameras through each platform's native interface. MoTrack uses only the camera and
frames from it.

| | Windows x64 | macOS | Linux x64 |
| --- | --- | --- | --- |
| Camera interface | Media Foundation | AVFoundation (the macOS FFmpeg backend's camera) | V4L2 (`/dev/video*`; the user needs access, usually the `video` group) |
| Qt Multimedia | `qtmultimedia` add-on, installed by `tools/dev_sdk.py` (archives pinned in `tools/qt-archives.sha256`) and CI | same | same |
| Qt's bundled FFmpeg | FFmpeg 7.1 DLLs (`avcodec-61.dll` …) in Qt's `bin` | FFmpeg 7.1 dylibs in Qt's `lib` | FFmpeg 7.1 (`libavcodec.so.61` …) in Qt's `lib`, with Qt's VA-API stub libraries |
| MoTrack's FFmpeg (decoding, recording) | vcpkg FFmpeg 9 DLLs (`avcodec-63.dll` …) | vcpkg FFmpeg 9, linked statically | vcpkg FFmpeg 9 linked statically, or a system FFmpeg 6.1+ |
| System requirements | Camera allowed under Settings → Privacy & security → Camera | Camera permission (MoTrack asks on first use) | `libpulse0`, without which MoTrack does not start at all (Qt Multimedia links PulseAudio's client library); the camera backend loads `libEGL`, `libX11`, `libXext` and `libXrandr` |
| Staged app | `windeployqt` (through Qt's deployment script) copies the multimedia plugin and Qt's FFmpeg DLLs | `macdeployqt` copies `QtMultimedia.framework`, the multimedia plugins and Qt's FFmpeg dylibs; `Info.plist` has `NSCameraUsageDescription` | Qt's deployment script copies the multimedia plugin and its libraries into `lib` |

The two FFmpeg builds do not collide: their Windows DLL names differ, Qt's Linux libraries use
versioned symbols (`LIBAVCODEC_61`), MoTrack's static copies are not exported from its executable (a
Linux CI check runs `nm -D` on it), and macOS resolves each library by its own install name. A test
loads Qt's backend and decodes with MoTrack's FFmpeg in one process on all three platforms. One
combination would collide: a Linux build against a system FFmpeg 7.0 or 7.1, whose `libavcodec.so.61`
shares Qt's soname. Use the setup's FFmpeg 9 or the distribution's 6.1 instead. Qt's FFmpeg build is
LGPL; release notices for bundled libraries belong to the deferred release work (R27).

macOS refuses camera access to an app without a usage string. The staged bundle uses
[`cmake/MoTrackInfo.plist.in`](../cmake/MoTrackInfo.plist.in); developer builds, which are not bundles,
embed the same key in the executable's `__TEXT,__info_plist` section. Qt's camera permission plugin is
static and Qt links it only into bundle targets, so developer builds link it explicitly
(`QDarwinCameraPermissionPlugin`; without it, every permission check reports Denied). macOS CI checks
the plugin in both executables and the bundle's substituted usage string. Windows and Linux have no
permission prompt in Qt; a camera blocked by the system fails to start, and the window shows Qt's
message with a hint about privacy settings.

## Differences from Tracker

Tracker after 6.3.5 captures through **Video → Capture…** ([upstream delta U4](upstream-delta.md)):
it opens a capture page in the system browser and imports what the page records, either an MP4 (with its
encoded timing) or a stack of JPEG frames (written to temporary files and imported at the frame rate the
page sends), into the current tab. MoTrack deliberately differs:

| Tracker | MoTrack |
| --- | --- |
| A local server and a browser page | A native Qt window; no listener, browser or JavaScript |
| Video → Capture… loads into the current tab | File → Capture from camera… opens a new experiment, next to the other ways to open media; the current experiment is unchanged |
| Browser MP4 timing, or a JPEG stack at a requested frame rate | The camera's own frame times, never a requested rate |
| Captures open at once from files in the system temporary folder (an MP4 file or numbered JPEG files), which Tracker never moves or removes | Captures open at once too, after an automatic, collision-free save to `MoTrack` in the Videos folder (Movies on macOS); the experiment refers to that file, and MoTrack's own copy is removed after it has checked the saved one. **Ask where to save each recording** offers a Save dialog first |
| Camera choice and format belong to the browser | Camera and reported resolution/frame-rate choice in the window |

Reading the upstream source (at `34b1b503`) also shows defects that MoTrack's design avoids
([#262](https://github.com/mgradwohl/MoTrack/issues/262)):

- The image-stack path is built as `java.io.tmpdir + "capture-…"` without a separator; on Linux
  (`/tmp`) the frames are written as `/tmpcapture-…jpg`, outside the temporary folder
  ([tracker#87](https://github.com/OpenSourcePhysics/tracker/issues/87)).
- Captured files are never deleted
  ([tracker#88](https://github.com/OpenSourcePhysics/tracker/issues/88)).
- The requested frame rate is not checked. No functional defect that Tracker's own page can reach was found,
  so this was not filed.
- The security problems were reported privately to the Tracker developers. Their details are left out until
  the developers publish a fix or their own advisory.

## Checking with a real camera

Automated tests use a fake camera, so CI needs no hardware. Before marking R28 complete on a platform,
check a staged build with a real camera:

1. Run `build/stage/installed/bin/motrack` (`motrack.app` on macOS, `bin/motrack.exe` on Windows) and
   choose **File → Capture from camera…**. On macOS, accept the permission prompt; on Linux, confirm the
   user can open `/dev/video0`.
2. Confirm the camera list and the reported formats, then pick a format with a known rate. The preview
   should follow movement smoothly while the window stays responsive.
3. Record about five seconds of a ball toss or a phone stopwatch, press **Stop**, and read the summary:
   frame count, duration, average rate and any dropped frames.
4. Confirm a new experiment opens at once and that its movie is
   `Capture <date> <time>.mov` in `MoTrack` in the Videos folder (Movies on macOS). Step through frames
   and compare the frame times with the stopwatch; an uneven rate should appear as uneven times. Then
   tick **Ask where to save each recording**, record again and save under a chosen name.
5. Unplug the camera mid-recording: the window should end the recording, keep its frames and say so
   (on Linux within a moment of the device disappearing). Then try another application holding the
   camera, camera access turned off in the system privacy settings, and no camera attached. Each should
   show a message and leave the workspace unchanged, with no `motrack-recording-*` folder left in the
   [recordings folder](#where-they-wait) once the window closes.
6. Press Esc, **Close** and close the workspace during a recording; each should ask first. Keep the
   recording once (it should open, then the capture window closes), then discard it and confirm that its
   folder is removed. After a take is saved, closing should not ask.
7. On macOS, step through the first frames and confirm the first two frame times differ: Qt 6.8 to 6.11
   would otherwise give both the time zero ([#303](https://github.com/mgradwohl/MoTrack/issues/303)).
8. End MoTrack in the task manager during a save question, start it and open the window again: it should offer the
   recording. Save it, and confirm that it plays.
9. Optionally open the saved clip in Tracker to confirm it plays there.
