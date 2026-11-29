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

## Files that were cut short

A movie file can stop early: a copy or download was interrupted, or a camera lost power. FFmpeg reads most such
files as shorter movies. Its decoders can also repeat an earlier picture, return a damaged one, or return a frame
whose predecessor is missing. MoTrack opens the file and keeps only frames that are whole and directly follow one
another ([#415](https://github.com/mgradwohl/MoTrack/issues/415)). `MovieIndex::cut` then says why the movie counts
as cut short, how many frames were kept, and how many more FFmpeg passed on. The workspace does not show this yet.

**Frames are never compared.** A recording of a still scene has equal frames, and all of them are kept. Damage
before the end changes nothing.

### How the end is read

- **The last packet waits.** Each video packet is decoded only once a later one has been read. At the end of the
  file, the last one is not decoded at all when it is incomplete, or when it cannot be shown to be whole. It
  cannot then affect another frame. No frame is decoded twice, and the container checks below read only the
  container's structure. A reader checks it once, when it first reaches the end.
- **Where the container checks start.** MP4, AVI and ASF are checked from the start of the file, and MPEG streams
  only in their last 256 KB. Matroska and Flash Video are checked from the last key frame on. Every reader reads
  that frame on its way to the end, so the index and every other reader start at the same place. FFmpeg's index of
  a file can have later places, but not in every reader: it reads a Matroska file's own index only when it first
  seeks. If a reader reaches the end without reading the last key frame, as when a seek leads to no frame, it
  returns no frames, and checks again when it next reaches the end after reading that frame.
- **The container checks have a limit.** Nothing can cancel them, so each stops after 262,144 reads of the file,
  about one for each part it follows. It then shows nothing, as when the file cannot be read, so **a cut in a file
  with more parts than that may not be reported**. Nor does it show that the last frame is not whole, so one that
  FFmpeg does not mark can be shown. The limit covers 36 hours of fragmented MP4 with one-second fragments of two
  boxes, but only 72 minutes when each of 30 frames a second is a fragment of its own. `FileBytes` in
  `src/video_reader_detail.hpp` gives more examples, worked out and not measured. The check of a program stream
  reads its last 256 KB at once, and looks at each place in them at most once. The limit does not cover the check
  of an MP4's index, which reads nothing more from the file: it looks once at each entry that FFmpeg has loaded.
- **An incomplete packet is marked by FFmpeg** (`AV_PKT_FLAG_CORRUPT`) when the file ends before the data it asked
  for. FFmpeg splits MPEG-1 video in QuickTime into pictures itself, and so marks the picture before the incomplete
  one; MoTrack then leaves out the last one. In a transport stream, FFmpeg also marks a packet where data was lost.
  If that is the last packet, it is incomplete in the same way and is left out. Marks before the end change nothing.
- **Frames held back for reordering.** With B-frames, a frame can be stored before frames that are shown before it.
  The decoder returns it only at the end of the file, and frames before it may be missing. In a cut movie it is kept
  only if its own timestamp is exactly where the frame before it ends. So **up to as many good frames as the decoder
  holds back can be left out** (one for MPEG-1, MPEG-2 and MPEG-4 Part 2): when they have no timestamp of their own,
  as in AVI and in many program streams, or when their times do not follow exactly, as where Matroska rounds them
  to milliseconds, or after a frame with repeated fields whose duration leaves them out or is rounded down. If that
  leaves no frame, the movie is refused.
- **A decoder's error report** (`decode_error_flags`, `AV_FRAME_FLAG_CORRUPT`) counts only for the last packet of a
  transport or program stream, where the container does not give the size of a frame. The frame before it must be
  undamaged: some streams make FFmpeg report errors in every frame. A last packet that the decoder rejects there is
  left out too. Before #415, the whole movie was refused.
- **No error report does not prove that a frame is whole.** Cinepak reported nothing for a cut frame. In program
  stream clips cut inside a picture, some MPEG-1 and MPEG-2 pictures were decoded wrong with no error. In FFmpeg's
  source, the HEVC decoder marks a frame only for missing references, and the H.264 decoder may read up to four
  bytes past the end of its data before it reports an error. So where the file is known to be cut, the container
  must show that the last frame is whole.

### What each container shows

| Container | What shows that the file was cut short | What is not shown |
| --- | --- | --- |
| MP4, MOV, 3GP with the index first | The index gives a frame's place beyond the end of the file | |
| Fragmented MP4 | The same for the frames of a fragment that was started. Also, the file ends inside `moof`, `styp`, `sidx`, `prft` or `emsg`, which start a fragment | A cut between two fragments, or in the first four bytes of the next one. FFmpeg refuses some cuts inside `moof` |
| Matroska, WebM | The segment's size, or an element beyond the end of the file. FFmpeg passes on no part of an incomplete frame | If neither the segment nor its last cluster has a size: a cut between two blocks. With a size, a cut directly after the last cluster or in the first bytes after it is reported, although no frame may be missing |
| AVI (and OpenDML) | The size of a list of frames, or an incomplete frame. The file counts as complete if it has exactly as many frames as its header promises | Without sizes (they are 0, or 2 GB or more), a cut between two frames. Between two OpenDML lists |
| ASF, Windows Media | The size of the data object. A live broadcast gives none; there, a data packet at the end of the file that starts normally but is incomplete. **FFmpeg shortens the last frame without marking it**, so it is left out unless the file ends between two data packets | In a live broadcast, a cut between two data packets |
| Flash Video | An incomplete frame. The file ends inside a tag, whose stream ID must be 0, or inside the length after it. A header that is itself cut must have at least two bytes, a type of 8, 9 or 18, a length below 1 MiB and no other stream ID | A cut between a tag's data and the length after it, after that length, or one byte later. A cut in the header of a tag that is encrypted or has 1 MiB or more |
| Transport stream (packets of 188, 192 or 204 bytes) | The file ends inside a packet, or the last picture is shorter than its PES header says. **The last frame is kept** only if its last packet is filled up with padding, as at the end of a picture | A cut between two packets, unless the picture gives its length, the decoder reports damage in it, or (MPEG-1 and MPEG-2) a frame is missing, as below |
| Program stream (`.mpg`, `.vob`) | The file ends inside a pack, a system header or a packet. A picture can go on in the next packet, so **the last picture is left out** even if it happens to be whole | A cut between two packets, with the same exceptions, except that a picture gives no length |
| Ogg, RealMedia, MXF, YUV4MPEG | Only an incomplete frame that FFmpeg marks. Not tested | Anything else |

- **A missing frame at a fixed frame rate.** This applies only to MPEG-1 and MPEG-2 in transport and program
  streams. They show frames at a fixed rate. If a frame was stored after a held-back frame but is shown before it,
  and leaves room for at least one more of its own duration between them, a frame is missing there. This also finds
  a cut between two packets, with no other sign of it. It is not found if the file stops directly after a frame
  that was stored before its B-frames, because nothing stored later is left to compare with. Other codecs allow any
  interval, so a gap means nothing for them.
  - **MPEG-2 can repeat a frame's fields** to show it for longer, as films often do. In these streams, FFmpeg works
    out a frame's duration from the video itself and includes the repeats, unless the stream gives no valid frame
    rate. Other containers give the duration themselves, and it may leave them out (in Matroska and MP4, for
    example), so a gap there does not show that a frame is missing.
  - After a frame with repeated fields, the reader allows for them twice, in case its duration leaves them out. So
    only a longer gap counts there, and a missing frame may not be found.
- **Cuts that lose no frames.** A cut in what follows the frames loses none of them and is not reported: an AVI's
  index, a Matroska file's index or tags, an ASF file's index, or a fragmented MP4's `mfra` box.
- **Other data after a complete movie** is not taken for part of it, unless it starts like the next part of the
  container. One or two bytes can be enough for that, such as 9 and 0 after a Flash movie. FFmpeg does not check a
  Flash tag's stream ID, so it can return such data as an incomplete last frame. It can also do that with the end of
  a tag's header that lacks only its last byte. Unless the header is whole and its stream ID is 0, the reader
  ignores such a frame, and only the check in the table above decides whether the file was cut short.
- **What can still be wrong.** A file that is cut where nothing shows it, as the last column of the table says, is
  read as a complete movie, with no report:
  - In a transport or program stream, its last frame can still be damaged if the decoder reports nothing.
  - With B-frames, the last frames can still be out of place: frames before them are missing, so their frame
    numbers are wrong. A frame with its own timestamp has the right time. One without, as in AVI, has a
    [derived time](#frames-without-a-timestamp) that is wrong too. For MPEG-1 and MPEG-2 in a transport or program
    stream, this can only happen if the file stops directly after a frame stored before its B-frames, if the
    timestamps that show the gap are missing, or if the gap follows a frame with repeated fields.
- **After a seek** to the last frame of a cut movie, the reader may not return it, because nothing then shows what
  comes before it. The movie worker then reads from the first frame.
- **When two readers agree.** A frame that the index has is also returned when it is read after the frame before
  it. Every reader decides from the same last packets, the same container check and the frame directly before. They
  can differ only in these cases. A reader that differs may end before such a frame, or return one that the index
  does not have:
  - The file changes, or only one of them fails to read it. A check that cannot read the file shows nothing.
  - A frame has no timestamp or duration in the file. FFmpeg then works them out from the frames that it has read,
    so they can be different after a seek.

Tests: `DecideEnd.*` for the rules on their own; `ContainerParts.*` and `ProgramStreamTail.*` for the work that a
container check may do and for a Flash file's last bytes; `MediaMatrix.KeepsOnlyTheWholeFrames*`, `FindsACut*`,
`LeavesOut*`, `OpensA*`, `ReportsNoCut*`, `ReportsNoMissingFrame*`, `ReportsTheCut*`, `TakesNoOtherData*`,
`ChecksTheEnd*`, `KeepsIdenticalFrames*` and `NeverShowsAWrongFrame*` for movies. The tests that expect a certain
number of frames from a cut movie read it in order, without converting its pictures, by the index, and after a seek
to each frame of the whole movie. `NeverShowsAWrongFrame*` cuts every clip at 16 lengths and reads it in order and
by the index. In both, every frame must be equal to the same frame of the whole movie. No program stream with
repeated fields is tested. Only `DecideEnd.*` tests the longer gap after a frame with repeated fields: in a
transport stream, its duration already includes them.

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

A file with its index first ("fast start", as files prepared for the web have it) is different. Cut short, it
keeps its index and opens with [its whole frames](#files-that-were-cut-short).
`MediaMatrix.OpensAnMp4WithItsIndexBeforeItsFrames` makes such files from two clips.

**What the user sees.** Whatever the reason, the workspace reports `Could not open: The movie could not be
indexed.` (read from the code, not checked in the running application). The reader knows more ("The file has no
supported video stream", "Could not recognize the movie format") but the index drops it
([#416](https://github.com/mgradwohl/MoTrack/issues/416)). In the tested cases nothing crashes or hangs. To
use an unsupported movie, convert it to H.264 in MP4 with another program.

## Known defects

| Issue | What happens |
| --- | --- |
| [#415](https://github.com/mgradwohl/MoTrack/issues/415) | The workspace gives no warning when a movie file was [cut short](#files-that-were-cut-short). The reader keeps only the whole frames and reports the cut. |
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
