# Sample experiments

These are real Tracker experiments by other people. To try one, choose **Open project** in MoTrack and open its `.trz`
file. Save your own work in another folder, so that the samples stay as they are.

**ComPADRE names the authors, rights holders and license of each experiment. These licenses are separate from
MoTrack's.** If one has the same kind of license as MoTrack, that is still a separate license for that experiment. Parts
by others are noted below where they are known. The authors have not reviewed or endorsed MoTrack. MoTrack only changed
the names of the `.trz` files. Their content is exactly as downloaded from [ComPADRE](https://www.compadre.org/osp/),
including the documents and videos. Whether something was changed before that is not known.

**The results that MoTrack shows for these experiments are not right yet.** Read
[what MoTrack shows](#what-motrack-shows) before you use a number.

## Ball released from a cart

| | |
| --- | --- |
| File | [`ball-released-from-cart.trz`](ball-released-from-cart.trz) (1,641,511 bytes) |
| Original title | Tracker analysis for a ball released from a cart's mast on a slope (Ball Released from Cart TRZ) |
| Author and rights holder | Shabtai Shpigler |
| Source | [ComPADRE item 16192](https://www.compadre.org/osp/items/detail.cfm?ID=16192), [download](https://www.compadre.org/osp/document/ServeFile.cfm?ID=16192&DocID=5568&TrackerSet=1) |
| License | [Creative Commons Attribution-ShareAlike 4.0](https://creativecommons.org/licenses/by-sa/4.0/) (CC BY-SA 4.0). See its [legal code](https://creativecommons.org/licenses/by-sa/4.0/legalcode), which includes a disclaimer of warranties |
| Changes by MoTrack | None, except for the file name |
| SHA-256 | `a696691252e037073dfe9c1aaa705b75ed682f69a88cb5f1ef0e2a21e964a6de` |

A ball is released from a mast on a cart that rolls down a slope. The video has 141 frames.

## Double pendulum

| | |
| --- | --- |
| File | [`double-pendulum.trz`](double-pendulum.trz) (2,542,779 bytes) |
| Original title | Double Pendulum Tracker Experiment (Double Pendulum TRZ) |
| Authors and rights holders | Andrzej Morawa and Karol Strama |
| Source | [ComPADRE item 15023](https://www.compadre.org/osp/items/detail.cfm?ID=15023), [download](https://www.compadre.org/osp/document/ServeFile.cfm?ID=15023&DocID=5060&TrackerSet=1) |
| License | [GNU General Public License, version 3](https://www.gnu.org/licenses/gpl-3.0.html), as named on ComPADRE. [`LICENSE`](../LICENSE) has its full text. If you share the file, share that text with it, and follow the license's other conditions |
| Copyright | Copyright Andrzej Morawa and Karol Strama (ComPADRE names them as the rights holders, without a year) |
| Warranty | None, as far as the law allows. See sections 15 and 16 of the license |
| Changes by MoTrack | None, except for the file name |
| SHA-256 | `625fc0f3fc863b9ec0aa02dc8dfc629c3d5a72b0ed638bb99ab41427c40ae9c2` |

Two connected boards swing as a double pendulum. The video has 1,402 frames. The archive also has the authors'
analysis as a PDF.

**Not included:** the PDF was made with Word, and its Word file is not in the archive or on the ComPADRE page. The video
may also have been cut from a longer recording. MoTrack does not have these sources. **Whether the license requires them
for sharing this file is an open question.** The PDF also contains embedded font data from Cambria, Cambria Math and
Calibri. These fonts are the work of others, and the authors' license does not cover them. **The maintainer knows about
the missing Word file, the open license question and the fonts, and included only this file as an exception. That does
not settle the open question, and it is no example for other files.**

## What MoTrack shows

MoTrack's importer opens both projects, with their video and two point masses each. **Both use a moving reference frame,
which MoTrack does not support yet.** Known limits include the following. Other parts may also be missing or different:

- **Moving reference frame ([#148](https://github.com/mgradwohl/MoTrack/issues/148)):** both projects measure motion
  relative to one of their point masses. MoTrack does not apply this. It does not use the saved calibration in these
  projects either, so it has no positions in real units. Its plots use pixels.
- **Saved frame duration ([#483](https://github.com/mgradwohl/MoTrack/issues/483)):** for movies, MoTrack's plots use
  the times from the movie file instead. In the ball experiment, 5 ms are saved, but the video plays with 40 ms for
  each frame. **So MoTrack's times are 8 times too long, and with the same positions, speeds are 1/8 and accelerations
  1/64 of the right values.** This was found by reading the code and the files, and was not checked in the window. In
  the pendulum experiment, the saved value is close to the video's.
- **Axes and tape measure:** the importer reports the saved axes (`CoordAxes`) and tape measure (`TapeMeasure`) as track
  types that it does not support yet.

**Compared with Tracker:** the [library census](../tests/corpus/library-census.json) compares positions calculated with
the saved coordinate system, **without the moving reference frame.** In both projects, it stopped at the first mark,
because MoTrack has no position in real units. **Results in the moving frame, times and speeds have not been compared
with Tracker.** The projects have not been checked in MoTrack's window.

## Adding a sample

The [library corpus](../tests/corpus/README.md) is separate, although these files are also in it. It downloads its files
only for tests and does not redistribute them. Being free to download is not enough to add a file here. Before adding
one:

- **Rights:** the license must allow it to be shared here. Check the source page, and look for parts by other people,
  such as pictures, music or game videos. If it is not clear, leave the file out. The double pendulum is an exception
  that the maintainer made for that file only. Never add a file without a rights statement.
- **Privacy:** look at every frame, picture and document, and listen to any sound. Leave the file out if it has
  recognizable people, contact details, locations or local paths.
- **Content:** keep the exact bytes. If something would have to be removed, leave the file out.
- **This page:** add the author, title, source, license with its version and link, changes, SHA-256, and what MoTrack
  cannot show.
