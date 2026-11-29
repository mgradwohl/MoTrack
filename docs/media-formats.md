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
| AVI | MPEG-4 Part 2, 8-bit 4:2:0, **B-frames** (DivX and Xvid) | Constant 30 fps | 1/30 s | **Fails: opens with every frame but no frame times** ([#414](https://github.com/mgradwohl/MoTrack/issues/414)) | `mpeg4-avi-bframes.avi` |
| AVI | MS-MPEG-4 version 3, 8-bit 4:2:0 | Constant 15 fps | 1/15 s → 1/15 s | Supported | `msmpeg4v3-avi.avi` |
| ASF (`.wmv`) | Windows Media Video 8, 8-bit 4:2:0 | Constant 25 fps | 1 ms → 1 ms | Supported | `wmv2-asf.wmv` |
| Flash Video | Sorenson Spark, 8-bit 4:2:0 | Constant 25 fps | 1 ms → 1 ms | Supported | `flv1-flv.flv` |
| 3GP | H.263, 8-bit 4:2:0, 128 × 96 | Constant 15 fps | 1/15360 s → 1/15360 s | Supported | `h263-3gp.3gp` |
| MPEG program stream (`.mpg`, `.vob`) | MPEG-2, 8-bit 4:2:0, **B-frames** | Constant 25 fps | 1/90000 s | **Fails: every frame but no frame times** ([#414](https://github.com/mgradwohl/MoTrack/issues/414)) | `mpeg2-ps-bframes.mpg` |
| MPEG-1 system stream (`.mpg`) | MPEG-1, 8-bit 4:2:0 | Constant 30000/1001 fps | 1/90000 s | **Fails: every frame but no frame times** ([#414](https://github.com/mgradwohl/MoTrack/issues/414)) | `mpeg1-ps-ntsc.mpg` |
| MPEG transport stream | MPEG-2, 8-bit 4:2:0, **B-frames** | Constant 25 fps, first frame at 0.7 s | 1/90000 s → 1 ms | Supported | `mpeg2-ts-bframes.ts` |
| QuickTime | ProRes 422 Proxy, **10-bit** 4:2:2, tagged BT.709 | Constant 24 fps | 1/24000 s → 1/24000 s | Supported | `prores-mov-10bit.mov` |
| Matroska | FFV1, 8-bit RGB, lossless | Constant 50 fps | 1 ms → 1 ms | Supported, pixels exact | `ffv1-mkv-bgr0.mkv` |
| AVI | Uncompressed 8-bit BGR, rows stored bottom-up, 32 × 24, 4 frames | Constant 10 fps | 1/10 s → 1/10 s | Supported, pixels exact, right way up | `rawvideo-avi-bgr24.avi` |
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
- that a frame found by seeking to its time is that frame. In the two transport-stream clips most seeks do
  not land on the frame; the movie worker's code then decodes from the start, which this test does not cover.

The three "Fails" rows have the same checks for frames and pictures, which pass; their timing test is disabled
with the issue number.

`tests/fixtures/vfr.mp4` (H.264 with a B-frame and an AAC track, variable timing) and the Tracker corpus's
`constant-rate.avi` and `constant-rate.mov` are older clips with their own tests in
`tests/video_reader_test.cpp`.

## Not verified

These are in the build or in the reader's code, but no clip checks them. Treat them as likely to open, not as
supported.

- **Decoders without a clip.** The pinned FFmpeg has no encoder for VP8 and VP9 (WebM), Theora (Ogg), Windows
  Media Video 9 and VC-1, Sorenson Video 3, Indeo 3 and 5, or VVC, so no clip could be generated. Its DV and
  DNxHD encoders need frames too large for a fixture (a DV frame is 120 kB), and Apple Graphics (SMC) and
  Microsoft RLE need a palette, which the generator does not paint. The test
  `MediaMatrix.BuildHasTheDemuxersAndDecodersTheMatrixNames` only confirms that the build has these decoders
  and the verified ones. The build has 245 video decoders; this page names only the common ones.
- **Variants of verified codecs:** 10-bit HEVC (HDR phone clips), 10-bit or 4:2:2 H.264, interlaced video,
  non-square pixels, B-frames in HEVC, and realistic picture sizes (the clips are at most 192 × 144).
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
| An MP4, QuickTime or 3GP file cut short | Its index is at the end of the file | `MediaMatrix.RefusesAnMp4OrQuickTimeMovieCutShort`: six clips, each cut to 50%, 75% and 90% |

**What the user sees.** Whatever the reason, the workspace reports `Could not open: The movie could not be
indexed.` (read from the code, not checked in the running application). The reader knows more ("The file has no
supported video stream", "Could not recognize the movie format") but the index drops it
([#416](https://github.com/mgradwohl/MoTrack/issues/416)). In the tested cases nothing crashes or hangs. To
use an unsupported movie, convert it to H.264 in MP4 with another program.

## Known defects

| Issue | What happens |
| --- | --- |
| [#414](https://github.com/mgradwohl/MoTrack/issues/414) | A movie whose last frame has no timestamp opens with every frame but no frame times, so it has no time axis. Seen with MPEG-4 B-frames in AVI and with MPEG-1 and MPEG-2 program streams. |
| [#415](https://github.com/mgradwohl/MoTrack/issues/415) | A file cut short in Matroska, MPEG-TS, Flash Video, AVI or fragmented MP4 can open as a shorter movie with no warning. Its last frame can repeat an earlier picture (Flash Video, AVI), and an MPEG-2 transport stream lost a frame from the middle. |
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
- The three defects above.
- A test that a failed open leaves the current document usable and the window responsive.
