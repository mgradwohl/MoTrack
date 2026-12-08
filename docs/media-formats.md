# Supported movie formats

MoTrack decodes movies with its own pinned FFmpeg (n9.0.2, built by `tools/media_sdk.py`), not with the
operating system's codecs. This page records which containers and codecs that build opens correctly, which
it does not, and how that was established ([#73](https://github.com/mgradwohl/MoTrack/issues/73), requirement
R05). "Correctly" means every frame, in order, with the right picture, time and orientation.

**Status (2026-11-28):** established on Windows x64. macOS and Linux run the same tests in CI against the same
FFmpeg version; nothing here has been checked on a clean machine with a packaged build. See
[what remains](#what-remains).

## Verified combinations

Each row is one clip in [`tests/fixtures/media`](../tests/fixtures/media/README.md), pinned by SHA-256 and read
by `tests/media_matrix_test.cpp`. The clips are synthetic: every picture encodes its own frame number and
which way up it is, so a wrong, dropped, repeated or reordered frame fails the test. Unless a row says
otherwise the clip has 8 frames of 64 × 48 pixels and no rotation.

"Tick → precision" is the stream's time base and the precision MoTrack reports for the frame times
(`FrameTimeBase`). The precision is the tick, or 1 ms when the tick is finer than 1 ms and every frame is a
whole number of milliseconds after the first ([#335](https://github.com/mgradwohl/MoTrack/issues/335)).
MoTrack keeps times in whole nanoseconds.

| Container | Codec and pixel format | Frame times | Tick → precision | Result | Clip |
| --- | --- | --- | --- | --- | --- |
| MP4 | H.264, 8-bit 4:2:0 | Constant 30000/1001 fps | 1/30000 s → 1/30000 s | Supported | `h264-mp4-ntsc.mp4` |
| QuickTime | H.264, 8-bit 4:2:0 | **Variable**: 0, 20, 40, 61, 80, 100, 121, 140 ticks | 1/600 s → 1/600 s | Supported. Quarter turn clockwise in the track header: shown 48 × 64 | `h264-mov-portrait-vfr.mov` |
| MP4 | H.264 High, 8-bit 4:2:0, **B-frames** (decoded in the order 0 3 1 2 6 4 5 7) | Constant 25 fps | 1/90000 s → 1 ms | Supported | `h264-mp4-bframes.mp4` |
| Matroska | H.264, 8-bit 4:2:0 | 30 fps rounded by the container to 0, 33, 67, 100, 133, 167, 200, 233 ms | 1 ms → 1 ms | Supported | `h264-mkv.mkv` |
| Fragmented MP4 | H.264, 8-bit 4:2:0 | Constant 30 fps | 1/15360 s → 1/15360 s | Supported. Three-quarter turn: shown 48 × 64 | `h264-mp4-fragmented.mp4` |
| MPEG transport stream | H.264, 8-bit 4:2:0 | Constant 30000/1001 fps, first frame at 1.4 s | 1/90000 s → 1/90000 s | Supported. Times count from the first frame | `h264-ts.ts` |
| AVI | H.264, 8-bit 4:2:0 | Constant 30 fps | 1/30 s → 1/30 s | Supported | `h264-avi.avi` |
| MP4 | HEVC, 8-bit 4:2:0, 192 × 144 | Constant 30 fps | 1/600 s → 1/600 s | Supported | `hevc-mp4.mp4` |
| QuickTime | Motion JPEG, full-range 8-bit 4:2:0, as MoTrack records it | **Variable**: 0, 3000, 6300, 8910, 12645, 15000, 18300, 21000 ticks | 1/90000 s → 1/90000 s | Supported | `mjpeg-mov-capture.mov` |
| AVI | Motion JPEG, full-range 8-bit 4:2:2 | Constant 25 fps | 1/25 s → 1/25 s | Supported | `mjpeg-avi.avi` |
| QuickTime | Motion JPEG, full-range 8-bit 4:2:0 | Constant 30 fps | 1/600 s → 1/600 s | Supported. Half turn | `mjpeg-mov-half-turn.mov` |
| MP4 | MPEG-4 Part 2, 8-bit 4:2:0, **B-frames** | Constant 25 fps | 1/12800 s → 1 ms | Supported | `mpeg4-mp4-bframes.mp4` |
| MP4 | MPEG-4 Part 2, 8-bit 4:2:0 | Whole milliseconds in 1/16000 s ticks, as a remux from Matroska leaves them | 1/16000 s → 1 ms | Supported | `mpeg4-mp4-millisecond-times.mp4` |
| AVI | MPEG-4 Part 2, 8-bit 4:2:0 | Constant 24 fps | 1/24 s → 1/24 s | Supported | `mpeg4-avi.avi` |
| AVI | MPEG-4 Part 2, 8-bit 4:2:0, **B-frames**, one frame in each chunk | Constant 30 fps | 1/30 s → 1/30 s | Supported. The last frame has no timestamp of its own; its time is [the end of the frame before it](#frames-without-a-timestamp) | `mpeg4-avi-bframes.avi` |
| AVI | MS-MPEG-4 version 3, 8-bit 4:2:0 | Constant 15 fps | 1/15 s → 1/15 s | Supported | `msmpeg4v3-avi.avi` |
| ASF (`.wmv`) | Windows Media Video 8, 8-bit 4:2:0 | Constant 25 fps | 1 ms → 1 ms | Supported | `wmv2-asf.wmv` |
| Flash Video | Sorenson Spark, 8-bit 4:2:0 | Constant 25 fps | 1 ms → 1 ms | Supported | `flv1-flv.flv` |
| 3GP | H.263, 8-bit 4:2:0, 128 × 96 | Constant 15 fps | 1/15360 s → 1/15360 s | Supported | `h263-3gp.3gp` |
| MPEG program stream (`.mpg`, `.vob`), all eight pictures in one PES packet with one timestamp | MPEG-2, 8-bit 4:2:0, **B-frames** | Constant 25 fps | 1/90000 s → 1 ms | Supported. The last frame has no timestamp of its own; its time is [the end of the frame before it](#frames-without-a-timestamp) | `mpeg2-ps-bframes.mpg` |
| MPEG-1 system stream (`.mpg`), all eight pictures in one PES packet with one timestamp | MPEG-1, 8-bit 4:2:0 | Constant 30000/1001 fps | 1/90000 s → 1/90000 s | Supported. The last frame has no timestamp of its own; its time is [the end of the frame before it](#frames-without-a-timestamp) | `mpeg1-ps-ntsc.mpg` |
| MPEG program stream in PES packets smaller than a picture: seven of the eight pictures, the last among them, have their own timestamp | MPEG-2, 8-bit 4:2:0, **B-frames**, 128 × 96 | Constant 25 fps | 1/90000 s → 1 ms | Supported | `mpeg2-ps-bframes-stamped.mpg` |
| MPEG-1 system stream in PES packets smaller than a picture: every picture has its own timestamp | MPEG-1, 8-bit 4:2:0, 128 × 96 | Constant 30000/1001 fps | 1/90000 s → 1/90000 s | Supported | `mpeg1-ps-ntsc-stamped.mpg` |
| MPEG transport stream | MPEG-2, 8-bit 4:2:0, **B-frames** | Constant 25 fps, first frame at 0.7 s | 1/90000 s → 1 ms | Supported | `mpeg2-ts-bframes.ts` |
| QuickTime | ProRes 422 Proxy, **10-bit** 4:2:2, tagged BT.709 | Constant 24 fps | 1/24000 s → 1/24000 s | Supported | `prores-mov-10bit.mov` |
| Matroska | FFV1, 8-bit RGB, lossless | Constant 50 fps | 1 ms → 1 ms | Supported, pixels exact | `ffv1-mkv-bgr0.mkv` |
| AVI | Uncompressed 8-bit BGR, rows stored top-down (a negative height in the header, as FFmpeg writes it), 32 × 24, 4 frames | Constant 10 fps | 1/10 s → 1/10 s | Supported, pixels exact | `rawvideo-avi-bgr24.avi` |
| AVI | Uncompressed 8-bit BGR, rows stored **bottom-up** (a positive height, as Windows software writes it), 32 × 24, 4 frames | Constant 10 fps | 1/10 s → 1/10 s | Supported, pixels exact, right way up | `rawvideo-avi-bgr24-bottom-up.avi` |
| QuickTime | Animation (QuickTime RLE), 8-bit RGB, lossless | Constant 15 fps | 1/600 s → 1/600 s | Supported, pixels exact | `qtrle-mov.mov` |
| AVI | Cinepak, 8-bit RGB | Constant 15 fps | 1/15 s → 1/15 s | Supported | `cinepak-avi.avi` |
| QuickTime | Sorenson Video 1, 8-bit 4:1:0 | Constant 15 fps | 1/600 s → 1/600 s | Supported | `svq1-mov.mov` |
| QuickTime | Apple Video (RPZA), 15-bit RGB | Constant 10 fps | 1/600 s → 1/600 s | Supported | `rpza-mov.mov` |
| AVI | Microsoft Video 1, 15-bit RGB | Constant 15 fps | 1/15 s → 1/15 s | Supported | `msvideo1-avi.avi` |
| AVI | HuffYUV, 8-bit 4:2:2, 32 × 24 | Constant 20 fps | 1/20 s → 1/20 s | Supported | `huffyuv-avi.avi` |
| AVI | MS-MPEG-4 version 2, 8-bit 4:2:0 | Constant 12 fps | 1/12 s → 1/12 s | Supported | `msmpeg4v2-avi.avi` |
| ASF (`.wmv`) | Windows Media Video 7, 8-bit 4:2:0 | 30 fps rounded by the container to 0, 33, 67, 100, 133, 167, 200, 233 ms | 1 ms → 1 ms | Supported | `wmv1-asf.wmv` |

For every "Supported" row the tests check:

- the frame count, and that the pictures come in the order 0, 1, 2, … whatever order they were encoded in;
- each frame's timestamp in ticks and in nanoseconds, and the index's frame times, time base and precision;
- each picture: the mean colour of each of its twelve blocks is within 8 levels (of 255) of the authored
  colour for lossy codecs (20 for the two 15-bit codecs, whose own levels are 8 apart and are widened to
  8 bits differently by different converters), and equal for lossless ones;
- the displayed size and orientation, and that a Tracker project's encoded orientation leaves the stored
  picture unturned;
- that seeking to the first frame's time finds that frame, and that any frame found by seeking to its time
  is that frame. Two clips are excepted from the first: in the MPEG-2 clips with B-frames in a transport stream
  and in the stamped program stream, no seek lands on a frame the reader can show. In the H.264 transport
  stream only the seeks to its two key frames land. Where a seek does not land, the movie worker's code decodes
  from the first frame instead, which this test does not cover
  ([#434](https://github.com/mgradwohl/MoTrack/issues/434) is about its cost).

Three rows have a last frame without a timestamp of its own: the AVI with B-frames, and the two program
streams that are a single pack whose one PES packet holds all eight pictures, so that only the first picture is
stamped. Their tests check the frame times against the generator's frame rate, and that only the last time is
derived. The two stamped program streams show that a stream whose last picture has its own timestamp needs no
derived time.

`tests/fixtures/vfr.mp4` (H.264 with a B-frame and an AAC track, variable timing) and the Tracker corpus's
`constant-rate.avi` and `constant-rate.mov` are older clips with their own tests in
`tests/video_reader_test.cpp`.

## Frames without a timestamp

FFmpeg's decoders stamp most frames with a presentation time. They leave a frame unstamped when its packet
carried no presentation time and no later packet lends it a decoding time. That is the last frame of a B-frame
codec in AVI, which stores no presentation times, and of an MPEG program stream whose last picture has no
timestamp of its own: the decoder returns that frame only when it is flushed. It is also any frame whose
timestamp is missing from a transport stream.

MoTrack times such a frame from the frame before it ([#414](https://github.com/mgradwohl/MoTrack/issues/414)):

- **The rule.** The frame is shown when the previous frame ends: at the previous frame's timestamp plus the
  previous frame's duration, in whole ticks of the stream's time base. The duration is the one the container or
  the codec's headers give that frame: one tick of an AVI's frame rate, the frame period of an MPEG sequence
  header.
- **Where it applies.** Only where the stream has just shown that duration to be exact: the previous frame must
  itself have started exactly where its own predecessor ended. A frame the decoder does stamp always keeps the
  decoder's timestamp, so no other movie's times change.
- **A later timestamp must confirm it.** If the decoder stamps the next frame, that frame must start exactly
  where the derived times directly before it end. If it does not, as where frames are missing, nothing says on
  which side of the gap those frames are shown. The index then withdraws their times and lists them as untimed.
  It does the same when the next frame has no time. A match checks where the run of derived times ends; the
  spacing inside the run rests on the frames' durations.
- **At the end of the movie only one derived time is kept.** Nothing after it can check a time there. An error,
  from frames missing after the last timestamp or from rounded durations, would grow with every further frame.
  So if the last two or more frames have no timestamp, all of them are untimed. One is what a decoder leaves
  unstamped when it is flushed, as in the three clips above. **That one time can still be wrong if frames are
  missing just before the last frame**, and nothing in the file shows it.
- **Otherwise the frame is untimed.** No frame rate is assumed, and a frame is never timed from a later one.
  The first frame of a movie, a frame with only one frame before it, and a frame after one that has no duration
  or did not start on the cadence stay without a time.
- **Precision.** A derived time is a whole number of ticks like every other, so the time base and the reported
  precision are the stream's. The index counts derived times (`MovieIndex::derivedTimes`) and the reader marks
  them (`MovieFrame::timeDerived`); the workspace does not show which times are derived.
- **An untimed frame** is listed by the index (`MovieIndex::untimedFrames`), which keeps the times of the
  other frames (`knownTimes`). A document holds a time for every frame or for none, so a movie with an untimed
  frame still opens without a time axis, as before: plots use the frame number, velocity and the other derived
  quantities are empty, playback steps every 40 ms, and saving as a Tracker file is refused. Using the known
  times of such a movie needs a change to the document model.

Tests: `PresentationClock.*` and `MovieIndexBuilder.*` for the rules on their own, and `MediaMatrix.Times*`,
`MediaMatrix.Withdraws*`, `MediaMatrix.Leaves*` and `MediaMatrix.Reports*` for the three clips and for a
transport stream with the timestamp of its first, a middle, its last or every frame removed, with two in a row
removed, with a gap after the frame whose timestamp is removed, and with its last two or five timestamps removed.

Tracker 6.3.5 has no such case, for a different reason: it takes each frame time from the packet's decoding
timestamp in reading order, not from the decoded picture, and it drops the frames a decoder returns only when
flushed ([Tracker #77](https://github.com/OpenSourcePhysics/tracker/issues/77)), which MoTrack keeps. For the
constant-rate clips here both give the same intervals. This is read from Tracker's source; Tracker was not run
on the clips.

## When a movie's file cannot be read

A read can fail while a movie is played, for example on a failing drive, a USB stick that loses its connection or a
network drive. FFmpeg can go on after that. It can decode a packet that the failure cut short into a wrong picture, or
continue at a later place, so that frames get wrong numbers
([#477](https://github.com/mgradwohl/MoTrack/issues/477)). It does not always mark such a packet as corrupt. So the
reader does not rely on FFmpeg to report the failure:

- **The first failed read or seek that Qt reports is final for its reader,** except for the cases below. It reads
  nothing more. Every later call fails with `VideoReadError`, also after a seek and when the file could be read again.
  Frames that the decoder still holds are not returned. A file that ends before the size it had when it was opened
  counts as a failed read.
- **Some seeks and positions do not count,** because a demuxer can ask for them without a failure, from damaged data for
  example:
  - a seek to a negative position
  - a seek to 2^44 bytes (16 TiB) or more that the file system refuses
  - a seek to 2^32 - 1 bytes (about 4 GiB) or more that the file system refuses, but only if the file was smaller than
    that when it was opened, and is not known to have reached that size. The size from the opening must be above 0. The
    present size can only make such a seek a failure. **If the file has grown past this size and the system still
    reports the old one, a real failure is hidden. FFmpeg can then read on from the old place, which can give wrong
    frame numbers or times and a wrong index.**
  - a read from 2^44 bytes (16 TiB) on. It is the end, and the file is not touched.
- **Below 2^44 bytes, every read that Qt reports as failed counts, whatever size the file has or reports.** The file can
  grow after it was opened, and the reader goes on into the new data. Qt can return an old size when the system cannot
  give the new one, so no size decides which of these errors counts. Only an early end is found with a size, the one
  from the opening.
- **FFmpeg gets the present size of the file, but at least the one from the opening.** It uses it to check if it can skip
  data. This decides nothing about failures, **but an old size can change what FFmpeg reads. In a file that has grown,
  that can give wrong frame numbers or times and a wrong index, without a failed read.**
- **A file of 16 TiB or more is not opened,** and a read whose end reaches this position is a failure.
- **These limits come from a few file systems.** On the ext4 drive in the tests, the first refused seek was to
  2^44 - 4,095 bytes. Other settings can have other limits. The limit of 2^32 - 1 is for FAT32 and was not tested there.
  If a file system refuses other seeks or reads, a movie with damaged data can have missing pictures. On that ext4
  drive, this includes the last 4,095 positions before 2^44, if the movie had at least 2^32 - 1 bytes when it was
  opened.
- **If a read fails after some bytes,** Qt can return them without the error. In the tests on Linux, the next read then
  went on at the right byte or failed, so no data was skipped. Other systems and drivers were not tested for this.
- **An index after a failed read is empty.** A failed read is never the end of the movie.
- **The movie worker shows no picture and does not try again for that request.** The next request opens the file again,
  so the right picture comes back once the file can be read. The window then says "This video frame could not be
  decoded.", nothing can be marked on it, and playback and AutoTracker stop there.
- **The worker also compares times.** It only shows a frame that was requested with a time if the reader gives it
  exactly that time, also when it reads in order. After a seek, a frame's own time can be missing or different, if it
  follows from the frames before it ([above](#frames-without-a-timestamp)). Then the worker reads from the start once.
  That can take long in a large movie. It can be cancelled. A time that never matches can cause it again for each
  request.
- **A file that grows past an end that a read found** ([#482](https://github.com/mgradwohl/MoTrack/issues/482)). A
  demuxer that read up to the end can hold a packet that the end cut short, without marking it. FFmpeg's ASF demuxer
  (`.wmv`) decoded wrong pictures from it once the file had grown, with the right numbers and times. Opening reads up to
  the end of a short file (in the tests, below about 1 MB), so this happened in a file that grew between opening and the
  first frame. The reader records the first place where a read found the end. **Before and after each packet it reads,
  it checks if the file is larger, or if a read has returned bytes behind that place.** Then, before the first frame or
  seek and at a seek, it opens the movie again, at most 8 times for a file that keeps growing. **After a frame or a
  seek, it gives `VideoReadError`,** because it cannot go on at the same place. The worker then shows no picture, and
  the next request opens the movie again. If the file system still reports the old size, only the bytes show the growth:
  the picture at the old end can still be wrong, and reading then ends with `VideoReadError`. The tests cover ASF, with
  an old size too, with growth between reads and during a read. The other formats were tested only before this rule, and
  no wrong picture was found in them then.

**What this does not cover:**

- **Damaged data without a failed read.** If the drive returns wrong bytes as if they were right, or a file was
  damaged before, FFmpeg can still decode a wrong picture. MoTrack has no checksum for linked movies.
- **A file that is changed while it is open, or is still being written or copied.** New bytes of the same or a larger
  size are not a failed read, except after an end that a read found (above). If the file grows, a read that fails in the
  new data still counts. **But the end can be the end of what was written so far. Then the last picture can be damaged,
  some formats can give wrong frame numbers or times, and the index can be too short, all without a failed read.** A
  copy that already has its final size, but not all of its data, can also give wrong pictures. A picture that was
  already shown can stay in the cache. Open a movie only when it is complete.
- **Movies without frame times, and neighboring frames with the same time**
  ([#463](https://github.com/mgradwohl/MoTrack/issues/463)). There, a time cannot show which frame it is. The worker
  depends on counting. Without a time, it only counts from the start of the file, with a reader that had no failed
  read.
- **Good frames can be missing.** FFmpeg reads ahead, and after a failure, frames from before it are not returned
  either.

`tests/video_read_error_test.cpp` makes reads fail at many places, permanently and once. It also makes a short read
report an error, ends the file early and makes seeks fail, in the reader, the index, the worker and the window. In the
reader, the index and the worker, it also makes reads fail behind the size that the file had when it was opened, also
when the file keeps reporting that old size. It
generates MPEG-4 Part 2 in AVI, Matroska, QuickTime and MP4, and MPEG-2 in a transport stream. It also has small
[H.264 and HEVC transport streams](../tests/fixtures/read-errors/README.md). These failures are simulated. Real drives
and networks, field-coded video and other formats are not part of these tests.

## Not verified

These are in the build or in the reader's code, but no clip checks them. Treat them as likely to open, not as
supported.

- **Decoders without a clip.** The pinned FFmpeg has no encoder for VP8 and VP9 (WebM), Theora (Ogg), Windows
  Media Video 9 and VC-1, Sorenson Video 3, Indeo 3 and 5, or VVC, so no clip could be generated. Its DV and
  DNxHD encoders need frames too large for a fixture (a DV frame is 120 kB), and Apple Graphics (SMC) and
  Microsoft RLE need a palette, which the generator does not paint. These names come from the pinned build's
  own decoder list (the generator's report). No test asserts them, because MoTrack can also be built against a
  system FFmpeg from 6.1, which lacks some: `MediaMatrix.BuildHasTheDemuxersAndDecodersOfTheSupportedRows`
  checks only the containers and decoders of the supported rows. The pinned build has 245 video decoders; this
  page names only the common ones.
- **Variants of verified codecs:** 10-bit HEVC (HDR phone clips), 10-bit or 4:2:2 H.264, interlaced video,
  non-square pixels, B-frames in HEVC, and realistic picture sizes (the clips are at most 192 × 144). Also
  MPEG-4 B-frames in AVI in the packed form that DivX and Xvid usually write, with a P-frame and a B-frame in
  one chunk: the clip has one frame in each chunk, as FFmpeg writes it, and FFmpeg cannot write the packed form.
- **Containers the reader accepts but no clip uses:** Ogg, RealMedia, MXF and YUV4MPEG.
- **Other orientation metadata.** The reader applies quarter turns and reflections from a QuickTime or MP4 track
  header. Clips cover the three turns. Reflections, rotation stored in Matroska and rotation by other angles
  (which the code ignores) have no clip.
- **Real recordings.** Every clip is synthetic. No phone or camera file is in the matrix, and the failing sample
  behind [Tracker #61](https://github.com/OpenSourcePhysics/tracker/issues/61) was never supplied.

## Not supported

| Format | Why | Evidence |
| --- | --- | --- |
| PNG pictures in a QuickTime movie | The build has no zlib, so it has no PNG decoder | `png-mov-unsupported.mov` is refused before anything is decoded |
| Other codecs and files that need zlib: TechSmith Screen Capture (Camtasia `tscc`), Flash Screen Video, DOSBox ZMBV, animated PNG, QuickTime movies with a compressed header (`cmov`) | Same | FFmpeg's build configuration (`--disable-zlib`); no clip |
| AV1 | The build has neither libdav1d nor libaom. FFmpeg's own AV1 decoder works only through a hardware decoder, and MoTrack sets none up | Build configuration; no clip could be made, so the exact failure is not verified |
| Animated GIF, raw DV (`.dv`), SWF, NUT, IVF, and bare video streams without a container (`.h264`, `.m2v`, `.mjpeg`) | The reader accepts only the containers listed below | A BMP picture named `.mp4` is refused; the other formats follow from the same list and have no clip |
| Text, pictures, empty files and other files that are not movies | | `MediaMatrix.RefusesFilesThatAreNotMovies` |
| Playlists and network locations | The reader opens one local file and nothing it refers to | `VideoReader.DoesNotOpenSecondaryInputsFromAPlaylist` |
| An MP4, QuickTime or 3GP file cut short, when its index is at the end of the file, as cameras and FFmpeg write it | The index is lost | `MediaMatrix.RefusesAnMp4OrQuickTimeMovieCutShort`: six clips, each cut to 50%, 75% and 90%. Every possible length of `h264-mp4-ntsc.mp4`, `mpeg4-mp4-bframes.mp4` and `mjpeg-mov-capture.mov` was also tried once by hand: none opened as a shorter movie |

A file with its index first ("fast start", as files prepared for the web have it) is different. Cut short,
it keeps its index, and MoTrack can open it as a shorter movie
([#415](https://github.com/mgradwohl/MoTrack/issues/415)): an H.264 clip did so only when cut exactly between
two frames and was refused otherwise, and a Motion JPEG clip did so over wide ranges of lengths.
`MediaMatrix.OpensAnMp4WithItsIndexBeforeItsFrames` makes such files from two clips.

**What the user sees.** Whatever the reason, the workspace reports `Could not open: The movie could not be
indexed.` (read from the code, not checked in the running application). The reader knows more ("The file has no
supported video stream", "Could not recognize the movie format") but the index drops it
([#416](https://github.com/mgradwohl/MoTrack/issues/416)). In the tested cases nothing crashes or hangs. To
use an unsupported movie, convert it to H.264 in MP4 with another program.

## Known defects

| Issue | What happens |
| --- | --- |
| [#415](https://github.com/mgradwohl/MoTrack/issues/415) | A file cut short in Matroska, MPEG-TS, Flash Video, AVI, fragmented MP4, or MP4 and QuickTime with the index first can open as a shorter movie with no warning. Its last frame can repeat an earlier picture (Flash Video, AVI, H.264 in MPEG-TS), and an MPEG-2 transport stream lost a frame from the middle. |
| [#416](https://github.com/mgradwohl/MoTrack/issues/416) | The message for a movie that cannot be opened does not say why. |

## What the pinned build contains

`tools/media_sdk.py` builds vcpkg's `ffmpeg[core,avcodec,avformat,swscale]`. That gives FFmpeg's own decoders
and demuxers and no external codec library: no libx264, libx265, libvpx, libdav1d, libaom, libopenh264 or
libtheora, and no zlib, bzip2 or lzma. The licence is LGPL 2.1 or later. On Windows the build also wraps the
operating system's Media Foundation encoders, which is how the H.264 and HEVC clips were made; MoTrack does
not use them to decode.

The reader accepts these containers and no others (`format_whitelist` in `src/video_reader.cpp`): QuickTime
and MP4 with their relatives (M4V, 3GP, 3G2), Matroska and WebM, AVI, ASF, Flash Video, MPEG program streams,
MPEG transport streams, Ogg, RealMedia, MXF and YUV4MPEG. A file's name does not matter; its contents do.

To see everything a build contains, generate the report described in the
[fixture notes](../tests/fixtures/media/README.md#how-the-clips-were-produced): it lists the configuration and
every video decoder, encoder and demuxer. A build against a system FFmpeg (see
[CONTRIBUTING](../CONTRIBUTING.md#developer-setup)) can contain more or less than the pinned one; this page
describes the pinned one.

## How the matrix was established

1. The build configuration was read from vcpkg's FFmpeg build tree, and the built libraries were asked for
   their decoders, encoders and demuxers (`av_codec_iterate`, `av_demuxer_iterate`).
2. A generator in `tests/media_matrix_test.cpp` wrote one small clip per combination with the encoders that
   exist on the machine. The [fixture notes](../tests/fixtures/media/README.md) give the tools, versions and
   command.
3. Each row's expected frame count, times, time base, precision and orientation were written down from the
   clip's recipe and its container's rules (for example, Matroska stores whole milliseconds), not copied from
   what MoTrack reported. Where MoTrack disagreed, the row is marked as failing and has an issue.
4. Each clip was also cut short at several lengths to see what the reader does with a damaged file.

## Adding a format

1. Add a recipe to `recipes()` and generate the clip ([fixture notes](../tests/fixtures/media/README.md#regenerating)).
   Keep it to a few frames and a few kilobytes.
2. Copy the clip into `tests/fixtures/media` and add its line to `SHA256SUMS`.
3. Add its row to `clips()` with expectations derived from the recipe, then run `ctest -R "^video_reader$"`.
4. Add the row to the table above. If MoTrack gets it wrong, file an issue, mark the row as failing and
   disable only the failing check, with the issue number.

## What remains

For [#73](https://github.com/mgradwohl/MoTrack/issues/73):

- macOS and Linux results come only from CI; nobody has looked at the three platforms side by side.
- Packaged builds on clean machines without development SDKs, on all three platforms.
- Real phone and camera recordings, and clips for the [unverified](#not-verified) decoders and variants. That
  needs an encoder this machine does not have (for example an FFmpeg command-line build with libvpx and an
  AV1 encoder) or redistributable sample files.
- The two defects above.
- A test that a failed open leaves the current document usable and the window responsive.
