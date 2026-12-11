# Clips for failed reads

`tests/video_read_error_test.cpp` uses these clips to check that no picture is returned after reading a movie's file
fails ([#477](https://github.com/mgradwohl/MoTrack/issues/477)). They are not part of the
[format matrix](../media/README.md). The tests generate their other movies with the pinned FFmpeg, which has no
H.264 or HEVC encoder.

Every clip is synthetic: FFmpeg's `testsrc2` pattern, in two of them with noise. They contain no recorded material.

| Clip | Bytes | Contents | What it shows |
| --- | --- | --- | --- |
| `h264.ts` | 50,384 | H.264 in MPEG-TS, 128 × 96, 50 frames, no B-frames | The reader before #477 returned a wrong frame in 92 of 513 tests |
| `hevc.ts` | 67,116 | HEVC in MPEG-TS, 128 × 96, 50 frames, no B-frames | The same in 95 of 569 tests |
| `h264-bframes.ts` | 9,024 | H.264 in MPEG-TS, 128 × 96, 16 frames, with B-frames | At its end, the decoder still holds a frame, which must not be returned after a failed seek |

In the first two rows, reading one 188-byte packet failed, permanently or once (with the same result). There was one test
for each packet of the padded clip (see below) that is not read while it is opened, on Linux x86-64. These numbers are
not rates, and no clip stands for all movies of its format. **No field-coded H.264 clip is included.**

**Padding:** while it opens a transport stream, FFmpeg also reads about the last 250,000 bytes. It would read all of
these clips then, and no read could fail later. So the tests insert 1,700 null packets before the last picture of a
temporary copy. The larger two need their size so that some of their pictures are read after the opening and show the
error. Smaller versions (20 to 32 KB) were completely read while they were opened.

## How the clips were made

FFmpeg 8.0.1-3ubuntu2 with libx264 0.165.3222 and libx265 4.1, on Ubuntu 26.04 x86-64. With these versions, the same
commands gave identical files again on that computer. Other versions or computers can give different bytes, so
**the committed files are the fixtures.** If one is replaced, check that the tests fail without the rules of #477.

```bash
ffmpeg -f lavfi -i testsrc2=size=128x96:rate=25:duration=2,noise=alls=40:allf=t \
  -pix_fmt yuv420p -bitexact -map_metadata -1 -c:v libx264 -preset medium -qp 48 -g 8 -bf 0 \
  -x264-params slices=1:threads=1 h264.ts
ffmpeg -f lavfi -i testsrc2=size=128x96:rate=25:duration=2,noise=alls=40:allf=t \
  -pix_fmt yuv420p -bitexact -map_metadata -1 -c:v libx265 \
  -x265-params log-level=none:qp=42:keyint=8:bframes=0:pools=1:frame-threads=1 hevc.ts
ffmpeg -f lavfi -i testsrc2=size=128x96:rate=25:duration=0.64 \
  -pix_fmt yuv420p -bitexact -map_metadata -1 -c:v libx264 -preset medium -qp 40 -g 16 -bf 3 \
  -x264-params slices=1:threads=1:b-pyramid=normal:b-adapt=0 h264-bframes.ts
```

SHA-256:

```text
03058d7b872eb21be3480310d47affa28f8c72bfc5151026082b20da6b84256e  h264.ts
80899823b073fb1607617832010886d8930161f909e96aff30c5e22117488e93  hevc.ts
e9d7ff5185ae87aef672c4736d3623ee6accb689d46736c47616dbe9a5775150  h264-bframes.ts
```
