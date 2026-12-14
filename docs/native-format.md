# Native document compatibility

Desktop sessions retain resolved local media locations separately from serialized references when opening a project. Native Save As and linked-image standard export can therefore rebase those locations even after the original project and its empty directory are removed. These runtime bindings are rebuilt on open and are not serialized; changing a media source must rebuild them. Native saving rejects an unresolved local rebase before replacing the destination.

Successful native saves also adopt the worker snapshot's refreshed physical locations. Restoring media
through a temporary alias and later removing that alias therefore preserves subsequent saves and
undo/redo. The active image reader adopts the same locations without resetting frame navigation.
Failed writes and replaced-document completions do not adopt those runtime bindings. A temporarily
missing image with an unrecognized suffix retains its known reader; later saves retry image detection
even when an earlier open could not create a reader. A successful save redraws the current image and
restores clip controls without moving the playhead; single-image recovery needs no navigation event.
This redraw preserves AutoTracker timers and pending matches and does not start a duplicate match.
An empty location captured from an unresolved media alias is retried against the source path after
repair; nonempty physical bindings retain their original base when the source directory is removed.

When both a native destination and a linked media file are absent in the same physical directory,
save preflight compares their original basenames inside one private temporary child directory.
It uses the inherited filesystem naming policy without creating either requested file or globally
folding names. Keeping the basenames unchanged avoids exceeding the filename limit with a UUID prefix.
The probe and directory are removed before writing or on failure; existing-file identity checks remain
in place. If verification cannot be completed, saving stops before replacing the destination.
[Windows inherits the parent case-sensitivity flag for new directories](https://devblogs.microsoft.com/commandline/improved-per-directory-case-sensitivity-support-in-wsl/#case-sensitivity-inheritance);
[Linux ext4 likewise inherits its casefold flag](https://github.com/torvalds/linux/blob/master/fs/ext4/ext4.h).

On Windows, existing-file identity queries that fail with ordinary paths retry using canonical
[extended-length paths](https://learn.microsoft.com/windows/win32/fileio/maximum-file-path-limitation).
This preserves overwrite protection when Qt can open a long media pathname that the standard-library
query cannot otherwise inspect. Canonicalization precedes the prefix so dot/parent path handling is
not changed by Win32's extended-path rules. Long existing-media aliases and long missing-media names
are covered alongside case and Unicode variants; both failure and success leave no probe artifacts.

MoTrack saves bounded JSON metadata with `format: "MoTrack"`. Every save writes [version 7](#version-7), which
stores the typed document; the reader accepts versions 1 through 5 and 7 as standalone documents, version-6 and
version-7 archive groups, and refuses any other version. Archive-backed documents use the native ZIP container
described below; other documents remain plain JSON. The sections up to [Version 7](#version-7) describe the reduced
model that versions 1–5 store and that the reader still opens: its measurement, calibration, clip, media-reference
and movie-time fields retain their version-1 meanings.

An engaged frame duration must be finite and strictly positive before the shared encoder creates JSON.
Explicit absence remains valid and is different from an invalid numeric duration. NaN, either infinity,
zero and negative durations are rejected without replacing an existing standalone or group file.
The standalone regression reproduced silent duration loss/unreadable output before this guard;
the group decoder already rejected the invalid in-memory values. See [#157](https://github.com/mgradwohl/MoTrack/issues/157).

## Unit labels

The optional `timeUnit` string records the experiment's analysis-time label, independently of clip
start/duration and decoded movie timestamps. A label edit does not convert numerical times, rates,
momentum or energy. Plot labels and the timed CSV header use that label (the default remains `time_s`).

When older native metadata omits `timeUnit`, the reader recovers it from the preserved Tracker XML,
if present, or uses `s`. Later explicit native edits take precedence over the original source value.
The standard writer patches `time_unit` without changing the clip or measurement data. The bounded
label codec refuses unsupported labels before replacing a destination. This adds an optional metadata
field to version 5; it does not add a persistent undo log or a desktop units editor.

Import applies Tracker's loader defaults for values a file does not save ([#214](https://github.com/mgradwohl/MoTrack/issues/214)):
`m` without `length_unit`, and a 100 ms frame duration for a media-free source without a clip control. Native
files written before that stored an empty length label or no duration for such sources, so the reader takes
the defaults from the preserved source. Calibration refuses a unit label that standard export cannot store,
including an empty one, so no edit produces those values now; an empty unit typed into an earlier MoTrack
also reopens as `m`. Standard export keeps the absent properties absent unless they are edited.

## Track identities

Versions 3 through 5 store an `id` on every editable point mass and independent vector and a document-wide
`nextTrackId` counter. These are canonical positive decimal strings, preserving the full unsigned
64-bit range without JSON floating-point rounding. IDs are unique across both track types, scoped to
one document, and independent of names and list positions. Zero is reserved for uninitialized records.
Import assigns IDs; creation allocates a fresh ID; rename, mark edits, deletion/undo and creation/redo
retain the original identity. The allocation counter never rewinds, including after undo or deletion,
so newly created tracks cannot reuse an earlier identity. Undoing creation therefore keeps the document
modified until the advanced counter is saved, and closing still offers Save. An exhausted counter disables creation.

Native reads and writes reject zero/duplicate IDs and a counter not greater than every live ID. Writes
validate before replacing the existing file. Versions 1 and 2 receive fresh identities during migration;
subsequent saves retain them and the counter, including after the highest-ID track is deleted.
This migration does not infer associations with original Tracker XML from names or current list order.

Edit commands resolve the selected list position to an ID when recorded. Undo/redo look up that ID,
including when removing a created track or reapplying a deletion. No list position is recorded: the
list follows the export order, so a restored track returns to its place in it. Missing, duplicate, wrong-type or colliding identities reject the operation
without advancing history or the revision. A history belongs to one live document and is cleared on
replacement. Native files retain project data and IDs, not a serialized undo log.

`DocumentSession` owns the complete editable `WorkspaceDocument`, its `TrackEdits`, the source path
and the current native save target. It has no widget or decoder dependency. Each replacement gets a
fresh identity object; save checkpoints retain that identity and the history revision. A completion
from another session or a replaced document cannot change the current target or mark it clean, even
when the two histories have the same revision. Failed writes preserve the old checkpoint. Native and
paired workers share a completion order; an older callback cannot replace a newer destination, media
bindings or saved checkpoint. The latest completed write of an outdated revision keeps its destination
but invalidates the checkpoint until the latest state is saved.
Native session saves use `writeNativeDocument`, which holds the shared paired-destination lock from
replacement through completion stamping. The low-level `writeWorkspaceDocument` storage API returns
no session token. This prevents a delayed stamp from making an older on-disk snapshot appear current.

Workers receive an owned document snapshot, including shared archive ownership, rather than access
to the live session. Replacing the session clears only its own history and data; a pending snapshot
can finish without retaining a widget or losing its extracted media. Session state is GUI-thread owned.
The desktop uses a [tabbed workspace](workspace-sessions.md#desktop-workspace-shell) with retained
document/group records, shared bounded media services and independent editor/playback state.
The shell coordinates whole-source saving and close decisions; persisted layouts remain unfinished.

## Tracker import source

Versions 2 through 5 require `trackerSource`, either `null` for a document without preserved source or an object
with `xmlBase64`. This is canonical Base64 of the **original XML bytes**, not Unicode text reserialized
from a DOM. The original encoding declaration, whitespace, comments, unknown objects, properties and
references survive exactly. The source is the immutable import baseline; the editable project fields
hold subsequent MoTrack changes. Do not export this baseline as if it contained those edits.

`readTrackerProject` reads and parses a single file snapshot. `importTrackerDocument` carries both
the reduced editable model and `TrackerSource` into the workspace. Saving and reopening a native
document retains both independently, including after the original standalone `.trk` is removed.
Opening a different project replaces the source; opening standalone media clears it only after the
new media successfully opens. Failed and canceled opens leave the existing document intact.

Source XML is limited to 32 MiB, including when read from the native envelope. The native document
metadata limit remains 128 MiB, and its objects and arrays, the outermost and a group's own included, can be nested
at most 128 deep (`MAX_WORKSPACE_JSON_DEPTH`; paired-save recovery records too). That depth is checked without
recursion before Qt parses the text, because Qt's recursive parser can overflow a worker thread's stack
([#441](https://github.com/mgradwohl/MoTrack/issues/441)). The reader checks the encoded length before decoding, requires strict canonical
Base64, and validates decoded XML with the same bounded Tracker parser used for import: OSP's line-oriented
reader ([`motrack_osp`](osp-xmlcontrol.md#tracker-import-and-export)), which requires UTF-8 and treats a document
type as inert text, as Tracker does. The writer validates source data before opening its atomic replacement file, so
an invalid or oversized envelope cannot overwrite an existing valid native document.

Desktop saves validate and serialize an owned document snapshot on a single save worker. The GUI
continues painting and processing worker completions while user input is deferred. Prepared project
and movie opens wait until saving finishes, then recheck cancellation before applying their results.
Overlapping saves and closing during a save are rejected. A revision check prevents a background edit or replacement
document from being marked saved by an older snapshot; the caller must save the latest state again.
A successful stale save invalidates the old saved checkpoint, so undo cannot falsely label the old
file contents clean. It keeps the successfully written destination for the next save. A failed write
or a save completing after a document replacement does not change the active document's checkpoint.

## Original object associations

Version 4 adds `trackerSource.bindings`: `null` when associations are unknown, or an array when they
were recorded at import. An empty array means the source has no editable point masses or independent
vectors. Each record contains a decimal-string `trackId`, integer `sourceIndex`, and `kind` (`pointMass`
or `vector`). The index is the zero-based ordinal among **all direct property children** of the original
`tracks` property, including unknown objects and empty entries. It is not a track name, current list
position, or the numeric text inside an OSP property name such as `[10]`.

Every originally editable object has exactly one binding. Bindings remain in the immutable source
envelope after deletion; a future writer can distinguish a deleted imported object from a newly created
track. Rename, reorder, undo/redo, native reopen and removal of the standalone source file leave these
associations intact. Unknown objects remain byte-preserved in XML and are not given editable bindings.

Validation reparses the baseline and checks complete, unique object positions, matching original/live
types, unique IDs, and IDs below the saved allocation counter. A deleted object's ID must remain reserved.
Malformed associations fail before an existing native file is replaced.

Opening reads the preserved source with the current reader (`motrack_osp`, since B1). Associations written
before B1 hold ordinals from MoTrack's former DOM reader; where OSP's line reader sees other track objects
(for example after a blank line inside `tracks`, or the compact layouts of the old test fixtures), they no
longer match. Such stale associations are dropped on open rather than guessed: the measurements and source
stay, the window shows a persistent note, and standard export is refused until the original Tracker file is
imported again. Associations that contradict the native document itself (unreserved, duplicate or
wrong-kind IDs) still fail. A preserved source that the current reader cannot parse fails to open with a message
saying so, and the native file is left unchanged. One it parses but refuses to import, such as a source Tracker cannot
load either ([#315](https://github.com/mgradwohl/MoTrack/issues/315)), opens native-only: every stored value is kept
as saved, the associations are dropped, the earlier `trackerReading` is kept, standard export refuses, and the window
names the reason on every open. A native save keeps the source bytes, which then only have to parse.

**No command writes these Tracker files any more** ([#469](https://github.com/mgradwohl/MoTrack/issues/469)); #470 deletes
the code. Every standard output below (linked `.trk`, existing and portable archives, paired saves) composes its edits from
the typed document through the field descriptors (`composeTrackerExport`, since B2.4b, [PR #437](https://github.com/mgradwohl/MoTrack/pull/437)) and then runs the
admission checks, the last being a typed reimport of the output. The earlier composition, which diffed the reduced
model against a fresh import of the source (B1), no longer writes anything. It still words the refusal of a document
without known associations. #470 deletes both. The accepted edits, the refusals and their messages, and the exported
bytes are unchanged.

### Tracker reading revisions

Typed values are stored as MoTrack read the preserved source. The optional version-5 integer `trackerReading`
names that reader's revision. It is the version-5 predecessor of native version 7's `readerRevision`, with the
same meaning and numbering ([tracker document](tracker-document.md#3-native-version-7)), so B2.5's reader of
version-5 bodies takes `trackerReading` as their reader revision.

| `trackerReading` | Reader |
| --- | --- |
| 0, or absent | Before #313/#314: track frames at their saved indices and no calibration for duplicate coordinate keys. Every file written before this field. |
| 1 | Revision 0 plus Tracker 6.3.5's frame shift and last-wins duplicate coordinate keys (below). Written only by development builds of #330. |
| 2 | Revision 1 plus track `framedata` read as Java assigns array slots (below). Written by #330 and later builds before #315. |
| 3 | Revision 2 plus a saved `mass_unit` shown as saved, an empty one included (below). Written since #315. |

A higher revision than the build knows is refused with a message naming a newer MoTrack, and the file is not changed.
The current revision applies Tracker 6.3.5's loader:

- **Frame shift.** A saved `VideoClip` `frameshift` stays only in the preserved XML; native marks, vector samples and
  the clip's first frame hold the frames Tracker shows. Tracker subtracts the shift from the start frame (never below
  0) and removes that many leading slots from each track's `framedata` when the array's Java length (last index + 1)
  is above 1: saved index *n* becomes frame *n* − shift, lower indices and arrays no longer than the shift load nothing,
  and a lone `[0]` stays. Coordinate keys and a negative shift's track frames do not move. Unreadable or other-typed
  shifts are ignored, as Java's `getInt` makes them. Without a saved `startframe` (which Tracker always writes), Java's
  wrapping arithmetic and clamp put the clip at its last frame; MoTrack deliberately keeps frame 0. A track array whose
  last index Java cannot read stays unshifted, as before #313. [MoTrack #327](https://github.com/mgradwohl/MoTrack/issues/327)
  records how this differs from the property's pre-2016 meaning.
- **Duplicate coordinate keys.** The last `[n]` element wins, a null one included, as OSP's array loader assigns slots.
  Revision 0 stored no calibration for such a source.
- **Track slots (part of #315).** Point-mass and vector `framedata` follow the same rule, so a null `[n]` after an
  element `[n]` removes that sample.
- **Mass unit (#315).** `TrackerPanel.Loader` assigns a saved `mass_unit` as it is, so an empty one shows no unit;
  revisions 0–2 showed `kg`. A label saved with another property type is null in Java, which hides every unit label;
  MoTrack shows it empty, as it does such a `length_unit`. `VideoPanel.setTimeUnit` ignores an empty `time_unit`, so
  that label keeps `s` in every revision; its trimming and digit rule is [#356](https://github.com/mgradwohl/MoTrack/issues/356).
- **Arrays Tracker cannot load (#315).** OSP's array loader resolves the `class` attribute before reading anything,
  and each Tracker loader casts the result to its own type, so an array (or the `tracks` list) needs exactly the class
  Tracker saves; an indexed array is also sized by its last element's index. A missing, unresolvable, non-array or
  other class, or an index that is unreadable or beyond the last element's, makes Tracker open the file without any
  of its tracks (a point mass's `framedata` or `keyFrames`, a vector's `framedata`, the `tracks` list) or fail to
  open it (the calibration's `framedata`, an image sequence's `paths` when the video saves no string `path`, or a
  `tracks` list of another collection class). Import refuses such a file in every revision, naming the array and the
  class Tracker saves. When the video does save a `path`, as Tracker's saver always does, `ImageVideoType` catches
  the failure and opens the numbered images that start at `path`; MoTrack does not reproduce that reading yet
  ([#370](https://github.com/mgradwohl/MoTrack/issues/370)) and refuses the file with that explanation. Revisions 0–2 read such track and image arrays in file or index order and
  such a calibration as none.
- **Untyped tracks (deliberate difference).** Only the arrays of the objects MoTrack reads are examined. An unusable
  array of an untyped track (for example a tape measure's `framedata`) also makes Tracker open the file without any
  of its tracks, and a resave then writes the file without them; MoTrack preserves that track unread and shows the
  others.

Opening a file of an earlier revision compares its stored values with that revision's and the current reading of the
preserved source and takes the current reading's values, all or nothing, when both conditions hold where the
readings differ:

- **Frames:** the clip's first frame and every bound track's samples still equal the earlier reading exactly,
  every track is bound and none was created or deleted, and no stored sample is dropped (by the shift or by Java's
  slots) or moved off its clip step. A clip start held at frame 0 and a negative shift both move samples off their
  steps, so such documents are not migrated.
- **Calibration:** the earlier reading and the stored document both have none.
- **Mass unit:** the stored label equals the earlier reading's (`kg` for an empty or unreadable saved label) or already the
  current one. Another stored label, such as `g` set on an empty one, may be an edit or an edit of a misreading, so it keeps
  the whole document outdated as every other conflict does; native version 7's per-field `base` values will tell the two
  apart ([tracker document](tracker-document.md#3-native-version-7)).

A native file cannot tell an edit from an unedited earlier value, so anything else keeps every stored value: nothing
is shifted, dropped or overwritten. The source associations are then dropped as for stale bindings, so
standard export refuses, and the window shows a persistent note. The document keeps its earlier `trackerReading`, so
every later open explains it again; importing the original Tracker file again gives Tracker's values. When a
migration changes measurements, the window says so until another project opens; a native save records the
current revision, and the document is never migrated again, edited or not.

Standard export keeps the `frameshift` property and the saved indices. With a positive shift it refuses changed or
new marks and vector samples, which the frame writers would place at other frames
([#328](https://github.com/mgradwohl/MoTrack/issues/328)). Mass, unit, name and calibration edits keep their saved
indices. An edited calibration with duplicate keys is refused, because the key writer needs one element per index.

Versions 2/3 retain their XML
when migrated but get `bindings: null`; version 3 retains its existing IDs, while versions 1/2 receive
new ones. Matching names or order cannot prove historical identity after earlier edits, so migration
does not invent associations. Future additions to binding kinds require an explicit schema migration.

## Complete original archive payload

Version 5 adds a native ZIP container for archive-backed documents, with exactly two regular entries:

- `project.json`: the editable native model and preserved XML/associations, limited to 128 MiB.
- `tracker/source.trz`: the exact original compressed archive bytes, limited to 544 MiB.

The writer stores both entries without another compression pass, streams the payload in 64 KiB blocks,
and atomically replaces the destination only after the container is complete. The reader rejects extra
or duplicate entries, links, encryption, malformed/truncated storage and declared/actual size violations.
The outer file is bounded to the two payload limits plus 8 MiB of ZIP overhead. The retained Tracker archive
still passes the [member-name](#unsafe-and-non-project-archive-members), 4096-member and 512 MiB
expanded-content checks before use.

On import, the archive adapter first copies the input to an owned, bounded snapshot and extracts from
that snapshot. The model, original XML and archive payload therefore come from the same copied bytes.
All tabs, embedded media and unknown members remain byte-for-byte preserved, including after the
original `.trz` is replaced or removed. An archive member named `source.trz` cannot collide with the
snapshot because extraction and source storage use separate temporary directories. Shared ownership
keeps both alive while an open/save worker or document uses them; the final owner removes the temporary files.
Copying and extraction honor cancellation. Native reopen creates its own independent archive owner.

Native archive saves resolve the destination and reject files inside either owned temporary directory,
including existing attachments and new paths. Directory identity checks cover aliases and the actual
filesystem's case rules. An external save cannot become a temporary attachment that disappears when
the archive owner closes. The original source-file alias guard and payload digest check remain in place.
This protection applies to both the document-storage API and the session save API; it does not change
the version-5 file format. See [#153](https://github.com/mgradwohl/MoTrack/issues/153).

Version-5 metadata requires `embeddedArchive` to agree with the actual container. `archiveMember` is
the selected original `.trk` path or `null` when that association is unknown. A known member must exist,
and any preserved source XML must exactly match that original member. Native media references are
already relative to the archive root, even when the original selected tab lives in a nested directory.
The edited model remains separate from the unchanged original payload; the payload is not an edited export.

Versions 1–4 remain readable as plain JSON. Their external `archive` reference is opened by the desktop
loader and embedded on the next successful native save, provided the referenced archive is available.
Older files did not record the selected archive member, so migration keeps it unknown rather than
guessing from names or XML. Embedded and external archive sources cannot coexist in one document.
Standalone media outside an archive still uses external references; version 5 does not copy all local
movies or image sequences into the native document.

### Unsafe and non-project archive members

Real Tracker archives contain names that must never be extracted: OSP `JarTool.compress` writes absolute
names such as `C:/Users/<author>/Desktop/.../videos/a.mp4` in Tracker 6.1.x exports, and macOS Finder
adds `Icon\r` files. A name is unsafe when it is absolute or has a drive-letter/UNC prefix, contains `\`,
`:` or another reserved character, has an empty, `.`, `..` or trailing-dot/space segment, contains a control
character, a replacement character (U+FFFD) or a reserved device name, exceeds 512 characters, or has a segment
that does not stay the same when it is stored as UTF-8 and read back. A name
that is not UTF-8 at all is a different case: it refuses the archive, as it does in Tracker
([member-name encoding](#member-name-encoding)). As Windows archivers expect, libarchive first
reads a name whose only separators are `\` with `/` separators; the writer uses the same spelling. The
reader disables libarchive's macOS-only `__MACOSX` handling, so every platform sees the same entries.

- An unsafe member is never extracted, listed as a project or used to resolve media, and the rest of the
  archive opens. Its bytes are only hashed, within the 512 MiB expanded-content limit. An unsafe `.trk` name
  rejects the archive with an explicit message. A project whose media reference names an unsafe member
  (relative, `!/`-qualified or absolute) opens no tab and is reported with that reason; the archive is
  refused only when no project remains. Tracker would list that tab or read that member from the ZIP;
  MoTrack refuses rather than extract it. Other absolute and URL references stay missing as before and are
  never opened from disk.
- Duplicate detection compares every name, skipped or not, after `\`→`/`, removing empty and `.` segments,
  resolving `..`, Unicode NFC and case folding. The comparison is the same on every platform and keeps a
  leading `//` distinct from `/`. So `./videos/a.mp4` beside `videos/a.mp4` still rejects the archive.
  Link, special-entry, encryption and member-count checks apply before a name is skipped.
- `.trk` members that are AppleDouble files (magic `0x00051607`, or a `._` name under `__MACOSX/`) are Finder
  metadata, not projects. A project that fails to import opens no tab; the other experiments open, where
  Tracker shows a failed tab. The status bar names the first such project and a count, and the
  Experiments menu lists each one with its reason while the archive stays open. Both kinds stay
  extracted and byte-for-byte in saved archives.
- Standard `.trz` saves omit only exact copies of an extracted member with the same file name: the
  JarTool duplicate movies, which Tracker never uses and its own re-export does not copy. Every other
  unsafe member is copied byte-for-byte, still unextracted. That includes Finder `Icon\r` files, whose
  `._Icon\r` forks hold the folder-icon resource, and the absolute `_info.html` page in three ComPADRE
  archives, which has no relative copy and which Tracker's Library Browser finds by file name. Kept names
  can show the original author's user and folder names; the open and save notices say so, and
  [#299](https://github.com/mgradwohl/MoTrack/issues/299) tracks an option to drop or rename them. The
  immutable source snapshot, and so every native `.motrack`, keeps all original bytes. The writer
  verifies that only the duplicates disappear, that the rest are skipped again on reopen, and that every
  extracted member except the edited projects has its original bytes
  ([#212](https://github.com/mgradwohl/MoTrack/issues/212)).

## Version-1 migration and remaining work

Version 1 did not retain source XML. Reading it produces no source envelope; saving it emits version 7
with `baseline: null`. Migration preserves its editable data but cannot recover content previously
discarded. Earlier MoTrack builds cannot open the version a later build saves: builds that accept versions 1
through 4 refuse version 5, and builds before version 7 refuse version 7 ([compatibility](#compatibility)).

Only the selected archive tab is editable today. Multi-document controllers, multi-tab editing,
and standard-file writers remain unfinished. An unknown object retained in this
envelope is not an implemented track type.

Edited projects containing `VectorSum` are rejected before replacing a standard-file destination,
including when all independent member samples have been removed. The pinned Tracker 6.3.5 reference
fails to initialize these member names and loses them on its own resave; see the
[explicit known-issue corpus case](../tests/corpus/README.md#vector-sum-reference). Native documents
still retain the exact original source. An unchanged standard-file copy remains byte-for-byte and does
not repair this upstream behavior.

The internal standard writer can patch point-mass mass values, mark positions/additions/deletions,
independent-vector tails/components/additions/deletions, clip range/constant timing, length/mass/time-unit labels,
audited track names, and supported fixed/partly fixed/fully varying coordinate-system keys in media-free projects after a native reopen.
Clip edits retain all measurements, including frames outside the clip.
Vector exports reject nonfinite endpoints and components that Tracker's endpoint subtraction would
change beyond the reference tolerance (absolute `1e-10` image pixels or relative `1e-12`).
Tracker also automatically snaps newly loaded arrows on their first draw. Changed files containing
vector samples require a validated calibration beginning at frame 0, plain Arrow/BoldArrow footprints, no point-mass
or unsupported vector providers, and at most 4096 samples. Vector frame indices (including retained
null XML entries) cannot exceed 500000, and the sum of dense frame-array lengths across vectors cannot
exceed 500001 slots; this bounds Tracker's allocation for sparse high-frame samples. Tails within 8 image pixels of any effective origin or
any other sample's tip are rejected before output replacement; the comparison includes other frames
because trails can expose them. This conservative bound avoids silently introducing links or moving
geometry. Full dependent-vector/display semantics must replace these restrictions before full parity.
It requires known source associations, preserves unknown XML objects/properties and
normalizes changed output to a matching UTF-8 declaration. Unchanged output is byte-exact. It rejects
every other changed domain field before opening its atomic replacement file, including media-based
timing, moving reference frames, fixed-flag changes and referenced-track deletions. Range exports require a known `VideoClip` without
video, frame-shift or saved-video-frame-count properties. They reject missing/invalid counts, endpoints
beyond Tracker 6.3.5's media-free frame 500000 limit, and overflow in its temporary frame-count arithmetic.
The media-free rendering entry point rejects media references; the adapters described below handle
audited relocation and packaging. Changed/new marks become manual keyframes; unchanged automatic marks
retain their original key status. Deleting the last manual key while leaving automatic marks is rejected,
because Tracker treats an empty key list as all remaining marks being manual. Unknown properties on
retained frame objects survive; deleting a mark removes its frame object. Rewritten frame arrays omit
structural blank lines because the OSP array reader stops at them. Empty key lists use Tracker's
empty array container, and adding a first mark after Java has resaved that container is reference-tested.
Explicitly preserved frame-array whitespace and comments that would stop OSP's reader cause rejection.
This path is exercised by the reference corpus.
Vector cases also clear every sample and add the first sample after Java resaves the empty vector.
The shared frame writer retains unknown properties on existing frames, validates finite positions/components,
and preserves original frame numbers; vector samples do not acquire point-mass keyframe lists.
Rendering by itself does not mark the native document saved. The session/desktop adapters described
below provide per-output checkpoints, paired saving, media relocation and audited `.trz` packaging;
broader edit/dependency schemas remain phase-3 work.

See the [full-port implementation order](migration-plan.md#implementation-order-and-exit-gates) and
[saving rules](migration-plan.md#saving-and-tracker-files). Tests exercise
[native validation and migration](../tests/workspace_document_test.cpp) and
[normal desktop import/edit/save/reopen](../tests/workspace_test.cpp).

Fixed calibration export requires one original and edited key at frame 0, all three fixed flags, an
unlocked `ImageCoordSystem`, finite values, nonzero scales, a finite nonzero scale product and finite
inverse-transform coefficients/translation. Validation follows Tracker's normalized trigonometry and
Java affine inversion arithmetic (including diagonal/shear special cases), rejects intermediate
overflow/underflow, and compares the resulting coefficients with the native inverse within the corpus
tolerance before opening an output file. Evaluated world coordinates must also agree at the origin,
the independent corpus probe, every point-mass mark and every vector endpoint; coefficient agreement
alone cannot detect cancellation near zero. Translation-free vector components must also agree, and
Tracker's squared-component magnitude calculation must remain finite. Component checks use Tracker's
reconstructed `(tail + component) - tail` values, so scale amplification cannot hide behind the image-pixel
tolerance. Changed vector files receive these checks even when the calibration itself is unchanged;
keyed and partly fixed vector cases use the same per-frame checks plus the all-origin snapping audit
described below. Angles stay in the native editor's -180 to 180 degree range.
Unknown fields and measured image positions are retained. Creating/removing a coordinate system,
changing fixed flags and moving reference frames require later reference cases.
The vector snapping guard also runs after calibration changes, preventing an origin move from silently
reattaching a previously independent vector when Tracker opens the export.

The same writer supports adding/editing keys in existing, unlocked partly fixed or fully varying
coordinate systems, starting at frame 0, including audited independent vectors. The fixed flags must remain
unchanged. Fixed origin/angle use the last loaded key and fixed scale uses the first; validation uses
that effective calibration at each original frame. Each key's inverse,
origin and independent coordinate probe are validated; retained marks use the active key at their own
original frame number. Unchanged keys are validated too, preventing a different edit from hiding an
unstable transform. New/retained calibration frame indices, including null source placeholders, are
bounded at 500000 for OSP's dense arrays. Partly fixed and varying systems bound coordinate-setter work at 1000000 dense frame slots, including
the clip, marks, vector samples and retained coordinate/vector XML padding. Every changed calibrated export applies this budget
to the final document, even when calibration is unchanged or all vectors are deleted. Removed samples no longer count,
but retained null XML padding still does. Each varying setter counts its remaining frame range; fixed-origin/angle setters count
the entire dense range because OSP applies those changes globally.
This rejects excessive work before opening a file, without running a stress test. Updates preserve unknown key fields and untouched keys.
The existing distance/axes commands own these changes with undo/redo and native save/reopen. Removing
keys, changing fixed flags and moving reference frames remain unsupported;
failed validation leaves an existing destination unchanged.

Length- and mass-unit labels can be exported independently or with other supported edits. The current
calibration command owns the length label and scale together; a separate reversible command owns the
project-wide mass label. Changing only a label never converts numerical scale or mass values, matching
Tracker's unit setters. Both commands participate in saved/dirty history and undo/redo; existing native
files already store both labels, so no format version change is needed. Labels must be nonempty,
trimmed, valid UTF-8 and at most 256 UTF-16
code units; Unicode control/format characters and decimal digits are rejected by code point,
including C1 controls and supplementary digits. Supplementary letters remain valid labels.
String labels are written as OSP writes them, with CDATA only for quotes, angle brackets and ampersands,
because its string reader does not decode XML entities. OSP reads markup inside a value literally, so a
source label such as `m<!-- note -->` is that label and an edit replaces it; QDom-era refusals of such
edits are gone. The CDATA terminator in a label is rejected before replacing a destination. Time labels follow the
same rules; the full units UI and unit defaults remain separate work. The corpus explicitly checks imported labels,
Java's independently recorded default for an omitted label, and labels after Java resave/native reimport.

Constant media-free clip timing can now be edited through history using the existing frame-duration
and start-time fields, both in milliseconds. No native format version change is required. Undo restores
the prior optional duration exactly. Standard export requires the audited StepperClipControl subset
and finite increasing times at original frames. Edits, undo/redo and standard export share a provider
guard: only point masses, independent vectors and retained axes/protractors are accepted. A refused
edit leaves the project, saved/dirty state and both history directions unchanged. Decoded media timing, model/data time sources and
desktop timing controls remain separate work. The corpus guide documents the independent negative-origin
and nonzero-first-frame/stride acceptance cases.

Time origins must also preserve adjacent intervals within relative `1e-9` in both milliseconds and
seconds, preventing large offsets from materially distorting consumers that subtract absolute times.
Native constant-time derivatives use original-frame differences and duration directly, so imported
large origins cannot invent acceleration. Range changes and timing history validate the complete
candidate span; undo can restore original absent or legacy timing/ranges when the corresponding
range/timebase is unchanged. Range-only export applies the same timing checks before replacing a file.

New independent point masses can be appended to an audited media-free source after native save/reopen.
Original bindings stay unchanged in the native envelope. Each export maps newly allocated IDs to fresh
source objects, so repeated exports do not duplicate tracks and reordered native lists cannot change
original relationships. Original data dependencies must remain valid. The source must use the audited
mass/vector/axes/unattached-protractor/view schema with unique names and resolved links; an unresolved
name could otherwise become a new dependency merely by adding a track. New names obey the rename codec.

New objects explicitly start visible, with trails, unlocked, a red Diamond footprint, mass and manual
marks, written in `PointMass.Loader`'s order (`mass`, `name`, `color`, `footprint`, `visible`, `trail`, then
`framedata` and `keyFrames`; Tracker omits `locked` while false). These are documented interchange defaults until native per-track appearance is implemented;
no unknown original track style is cloned. Sparse new marks retain original frame numbers, bounded at
500000 and one million aggregate dense frame slots across all emitted masses. Every edited export
counts retained arrays and null placeholders as well as new marks, so standard reimport and later
marking cannot reset the budget. Recognized inherited mass arrays on retained objects such as
`CenterOfMass` also count, even though they are not natively editable. Creation and rename validate
the final schema after all metadata/sample patches, preventing an export that would exceed the next
identity edit's entry/depth limits. A present but unusable source calibration refuses creation; absent
coordinates retain the existing media-free behavior. The source schema audit permits
the same frame range specifically for point-mass `framedata`, so later creation after standard reimport
does not impose a smaller index limit. Generic array indices, aggregate entry counts and nesting limits
remain bounded separately. The native source XML stays
unchanged. Deleting data-referenced tracks, dependent creation, media-backed creation, desktop
standard saving and paired-output transactions remain separate work. The corpus has independent empty
and marked creation cases, including actual Tracker appearance, keys and scientific coordinates.
Mark-only edits apply the same coordinate checks after standard reimport and native save/reopen.
Creating an empty mass first cannot bypass affine-precision or present-but-unusable-calibration checks
when marking that existing mass later. Mark-only exports check the full retained/edited mass sample set.

New independent vectors use the same audited identity/schema/name handling, with explicit visible,
unlocked magenta BoldArrow defaults and no point-mass key list. Creation requires a source containing
only independent vectors and coordinate axes. Empty and sparse/zero-vector cases have independent
application oracles. All existing snapping, endpoint reconstruction, calibrated-coordinate and dense
allocation checks still apply, including other frames' visible tips. Adding an empty vector does not
authorize dropping data-referenced tracks, changing dependent links or weakening the measured-vector guards.
The source audit also admits the writer's original-frame index range for vector `framedata`; a native
regression exports and reimports a mark at frame 10000, then creates and exports another vector. Other
array indices and aggregate schema/allocation limits remain unchanged.
Membership comparisons use sorted IDs; surviving source-order IDs are remapped explicitly before final reparse.

Unreferenced original point masses and independent vectors may also be removed from an audited source.
The source envelope and its original bindings remain intact in `.motrack`; each export removes only
bound objects absent from the live document. A dataset-owner or dependent reference to any removed
identity refuses export, even if a new track reuses the old name. Stored data ownership and dependent
links are never silently redirected. Unknown schemas, missing/ambiguous references and dependent-track sources
remain excluded from membership edits.

Deletion compacts IDs assigned during standard reimport, so the writer rebuilds their native mapping
in surviving XML order before appending new objects. Equal-count delete/create operations compare
identities, not sizes. Existing-name updates happen before node deletion to preserve original source
paths. An unreferenced name can be reused by a surviving renamed track after that audit. Original
objects and their content remain unchanged except for explicitly supported edits; only collection
whitespace is normalized for OSP. Plot-owner/guest cleanup is specified below; table-column/format ownership is specified below. Dataset-owner and dependent-link cleanup still require separate policies and application acceptance.

Tracks referenced only by panel, plot and table selections can be deleted with explicit cleanup.
The panel selection is cleared. Each affected plot/table selects the first remaining viewable track
in source order, using its current renamed name; axes are excluded, retained protractors are eligible,
and newly appended tracks follow original survivors. With no eligible track, affected selections are
cleared. Existing empty packed slots and unaffected selections remain unchanged. This follows the
pinned 6.3.5 `TrackerPanel.removeTrack`, `TrackChooserTView.refresh` and panel serializer bytecode.
Live-name patches run before selection cleanup and source-node removal, preserving original ordinal
paths. The unchanged native source envelope allows undo to restore the original relationships.
Independent application cases require removal of selected mass B (fallback mass A) and both masses
(fallback protractor A), retaining the custom protractor table columns/formats and calibrated content.

Deleted custom plot owners remove their entire `PlotTrackView`; deleted comparison guests remove
only their ordered string cells, compacting surviving indices and omitting an empty guest property.
Remaining axes, lines/points settings, plot order and numeric guest-index order are retained, even
when source array cells appear out of order in XML. Source reference nodes
are collected before any removal, so deletion cannot shift a later collection ordinal onto a different
view. Live-name changes precede this cleanup; reusing a deleted name never transfers its plot data.
Only modified arrays/collections have whitespace normalized for OSP, with a newline before every
surviving child and after the last child. These separators are required by OSP's line-oriented reader
even though general XML parsers accept children on the container's line. Seven native deletion subsets
cover renamed survivors, native close/reopen, repeated export and replacement-name isolation.
Three independent corpus cases remove the owner, a guest present on both plots, or the first guest
in an ordered pair. This slice merged after its Linux actual-Tracker acceptance passed in CI.

Custom table ownership is cleaned up by original identity, independently of view selection. A deleted
column owner removes its entire `String[]` row from `track_columns`; a deleted format owner removes
its whole `String[][]` group from `column_formats`. Every row in a format group must already name the
same unambiguous owner. Multiple reference rows therefore identify one removal target, deduplicated
by original path before mutation. Surviving row/group indices are compacted, empty properties omitted,
and OSP property line separators restored. Remaining columns, formats and owner order are retained.
If cleanup leaves a custom table with no properties, its saved view slot and any empty enclosing
view arrays are omitted, matching Tracker's saver. Retained view indices are roles and are not
renumbered. An empty `TableTView` would pass a missing selected name to the pinned loader's
null-unsafe `getTrackByName`; removing the empty custom state preserves the selected table-pane type.
This also covers selection-only tables and already empty column/format arrays when the last
viewable track is removed. Native cases retain unrelated plot slots in the same and another chooser
and verify their role indices. Selection fallback still preserves a table when a viewable track remains.
Original source bindings and undo history remain intact; replacement tracks cannot inherit deleted
owners' settings. Dataset-index owners and scientific dependencies remain excluded.

Four independent application cases remove the first, selected or last owner, or all owners from
`table-default-format-owners.trk`. This separate fixture uses three explicit-frame column sets and
only Tracker's default frame/step/time formats. Seven native subsets additionally exercise renamed
survivors, name reuse and native save/reopen. All four cases passed actual Tracker resave,
fresh reopen and native reimport at `7586d95`, Linux job 128722151613 in
[run 42477554192](https://github.com/mgradwohl/MoTrack/actions/runs/42477554192), merged as PR #118.
The all-owner case includes the corrected empty-table loader failure above. The reference
harness expands panes through public divider actions, visits custom tables and restores their
selection; this does not establish immediate unvisited-resave fidelity.

Four earlier variants remain checksum-pinned failures under [MoTrack #64](https://github.com/mgradwohl/MoTrack/issues/64).
The original subset/default-column cases were loaded with a pane that Swing considered showing but
Tracker considered collapsed. Expanding it populated columns in the explicit-frame legacy case,
but formats, order and selection were lost. Adding modern per-track format records and packed
selections retained the selected owner but still lost custom patterns and order in run 42468681114.
Its original strict session oracle remains in `table-owners-rejected-session.json`, exercised by
Python corruption tests; its losses are not accepted as the new expected result.

Changed exports conservatively refuse the observed `t,x`, `t,x,y`, `t,y,x` and `t,y,x,frame` rows,
and custom point-mass numeric patterns in either legacy tables or per-track records. Only default
frame/step `0`, time `0.000`, or an empty table override are accepted. Dense, unique per-track
variable/pattern grammar remains audited before use, including mass-only edits. This does not claim
broader column combinations are verified. All failures leave an existing destination untouched.

Native saving and unchanged byte-preserving rendering retain every failing variant. Removing all
affected owners removes their unsafe rows; deleting one cannot waive checks on survivors. Numeric
format editing, custom order, broader pattern grammars and full view parity remain unfinished.

### Linked-media standard output

The internal [writeTrackerDocument adapter](../src/tracker_writer.hpp) receives an immutable document
snapshot, its current media project location and the chosen standard destination. Current native
media references are relative to the current document, while preserved source XML retains its
original spellings. The adapter resolves current paths and prepares destination-relative references
without inferring the original directory or modifying the source envelope. A removed original XML
file is therefore unnecessary once the native document has been reopened.

The first supported media schema is a standalone, unfiltered ImageVideo containing independent point
masses and coordinate axes. Clip start, step size and step count can change within the original image
inventory, including a single-frame clip. Source frame count/order, interval and time origin must be
retained; numeric timing edits, movie state and unaudited fields are refused by this image adapter.
Independent vectors use the additional audit described below; archives use the separate archive adapter. A native
decoded-frame count is accepted only when it equals the complete image list and is treated as derived
metadata. An optional saved video_framecount must also match. Source path and paths fields must agree.

Range edits patch only VideoClip's startframe, stepsize and stepcount. Original frame numbers, every
image reference and all measurements remain, including marks and images outside the selected range.
No media is cut, reordered or encoded. Native and desktop paired-save tests cover undo/redo, native
reopen and source removal. Independent corpus cases check strided and single-frame linked clips,
an edited existing image archive and a new portable image package; actual Tracker application
load/resave/fresh-reopen acceptance for these new range cases remains pending.

Every linked file must be readable before output is prepared. The adapter rebases known path fields,
uses OSP-safe CDATA, validates the complete edited project by reparsing, and writes through QSaveFile.
The reader and exporter share physical project/media path resolution: existing directory and source-file
aliases are resolved before computing relative links, including POSIX symlink components followed by `..`.
The destination's parent must exist; a symbolic-link output file is refused. Generated links pass the
same local-reference checks as inputs, so a parent folder containing `!/` cannot create an unreadable
archive-style reference. Reopening each generated reference must resolve to the same original image.
Native desktop Save uses the same physical-directory rebasing and verifies each generated reference
before writing. Its atomic native writer follows project-file aliases, including a link whose target
has not been created yet; the saved references are relative to that target's physical directory. The media
overwrite guard uses the resolved target's filename as well as its directory, so a dangling alias cannot
replace a retained missing image or falsely reject a distinct image with the alias's basename. Media
references also follow dangling file aliases, including aliases restored after open; cyclic aliases are
refused. Canonicalization errors, including cyclic directory aliases, return an unresolved path rather
than accepting an unchecked spelling. Retained absolute media locations refresh their physical identity
before overwrite checks.
Cyclic aliases and links that would be interpreted as archive references fail without changing an
existing destination or the session's saved state. POSIX desktop regressions reopen through both the
alias and physical path and compare decoded image pixels; CI runs these on Linux and macOS. Standalone
movie imports retain the opened absolute media path so a differently named file alias rebases to
the real movie. Single-image detection also accepts decoded image headers when the physical file
has an unrecognized suffix; native save/reopen must not reinterpret that image as a movie.

It rejects an output that aliases linked media and leaves an existing destination intact on preflight
or rendering failure. This links existing files; it neither copies media nor marks a session saved.
The filesystem preflight establishes availability, not general codec validation or protection from
later external media changes. Long-running save work belongs on the existing worker boundary.

Native regressions cover relocation, Unicode/ampersand paths, history, native close/reopen, source
removal, repeat export/reimport and failed writes. The independent corpus adds a mass and mark edit
after relocating all four images; its full-XML and byte oracles permit only the requested edits/paths,
and the actual Tracker application must preserve all decoded pixels/times and calibrated measurements
through save and fresh reopen. This slice merged after its Linux actual-Tracker acceptance passed in CI.

Movie engines, filters and archive members need their own audited path/timing contracts. The scoped
movie/archive adapters below feed the paired-save transaction and desktop Save workflow. This does
not establish full R03 completion.

### Selected-member Tracker archive output

The internal archive document adapter exports supported edits to one original `.trk` member after
native close/reopen, including after the original `.trz` is removed. It verifies that the source
XML still matches that member and that current media references resolve to the original embedded
files. Each referenced extracted file must also match the SHA-256 digest captured while reading
its original archive member; missing or same-path replaced files are rejected before destination
replacement. Selected XML and media must also resolve within the physical extraction root captured
at import; identical-byte external file/parent-directory aliases cannot redirect exported links.
The references rebuilt from the extracted files are resolved back through the original archive
inventory and must name the same media members, so even an in-root rename/alias is refused and cannot
produce links to files absent from the output ZIP.
Digest checks use bounded blocks, honor cancellation and avoid rereading duplicate
references. Native save/reopen recreates these digests from the owned archive bytes. An immutable
copy validates the ImageVideo or audited XuggleVideo paths, and each is written back exactly as the
source XML spells it (see [member names](#member-names-and-unicode-normalization)); external/replaced media,
filters and numeric timing edits remain refused. Archived movies currently require a `.mov` member and the complete constant-rate native
index and retain the standalone movie adapter's edit restrictions. Supported clip range/stride edits
retain the complete original media inventory and measurements. The source envelope and owned
original archive bytes are unchanged. The [paired-save adapter](paired-saving.md) and desktop standard
Save use this writer; their current-revision CI and review gates remain separate from archive acceptance.

#### Member names and Unicode normalization

A ZIP stores each member name as bytes, and Tracker uses them as they are: `java.util.zip` does not
normalize Unicode, and OSP's
[`ResourceLoader.findZipEntry`](https://github.com/OpenSourcePhysics/osp/blob/d49c6ecf41f48dc53fa85af1806241b46f7a90b4/src/org/opensourcephysics/tools/ResourceLoader.java#L1382-L1398)
looks a media reference up by exact name. A member stored decomposed (NFD: `e` + U+0301, as macOS spells
file names) is a different name to Tracker than the precomposed one (NFC: U+00E9), and only a reference
with the same spelling finds it. libarchive normalizes the names it returns, to NFD on macOS and to NFC
elsewhere, so the stored form does not reach MoTrack
([#308](https://github.com/mgradwohl/MoTrack/issues/308)).

- **Identity.** MoTrack names a member by the NFC form of its name (`archiveMemberKey`) on every
  platform: project lists, digests, extraction paths, lookups, duplicate detection, the writer's matching,
  group membership and native companions. A media reference, companion or tabset entry in another form
  finds the same member. Two stored names with one identity refuse the archive as ambiguous.
- **Stored names never change.** A save copies every name's bytes, and writes each media reference back
  exactly as the source XML spells it; archived media cannot be replaced, so no reference needs a new
  spelling. Saving without an edit changes no name and no reference, and Tracker finds the same media
  after a save as before it.
- **Difference from Tracker.** MoTrack also opens media whose reference differs from the stored name only
  in normalization, which Tracker reports as missing. The saved file keeps that reference unchanged.
- MoTrack's own archive writers (image and movie packages, `.motrack` bundles) store only ASCII member
  names. libarchive on macOS stores a non-ASCII name decomposed whatever form it is given, so a future
  writer of non-ASCII names must check the stored bytes against the references it writes.

`NonAsciiRoundTrip.ArchiveSavesKeepStoredNamesAndReferencesInEitherNormalizationForm`,
`TrackerArchive.IdentifiesMembersByNfcWhicheverFormIsStored` and
`TrackerArchiveWriter.ReplacesADecomposedMemberWithoutRenamingAnyMember` build archives record by record
with NFC and NFD names and references, so every platform runs the same cases.

#### Member-name encoding

`java.util.zip` decodes every member name as strict UTF-8, whether or not the name's UTF-8 flag
(general-purpose bit 11) is set, and throws on a malformed name, so Tracker cannot open such an archive
([`ZipInputStream.readLOC`](https://github.com/openjdk/jdk17u/blob/jdk-17.0.21-ga/src/java.base/share/classes/java/util/zip/ZipInputStream.java#L299-L302),
[`UTF8ZipCoder`](https://github.com/openjdk/jdk17u/blob/jdk-17.0.21-ga/src/java.base/share/classes/java/util/zip/ZipCoder.java#L197-L200);
[#275](https://github.com/mgradwohl/MoTrack/issues/275)). MoTrack does the same on every platform, code
page and locale:

- The reader sets libarchive's `zip:hdrcharset=UTF-8`, so a flagged and an unflagged name decode alike.
  Info-ZIP and older archivers write UTF-8 names without the flag.
- A name that is not UTF-8 (a legacy code page, a truncated or overlong sequence, a lone surrogate, a
  value beyond U+10FFFF, a CESU-8 surrogate pair) refuses the archive with a message saying so and that
  Tracker cannot open it either. MoTrack decodes each stored name strictly where it can read the records
  (see below), and also refuses a name for which libarchive reports a header warning.
  An opt-in legacy code-page import is a deferred proposal
  ([#305](https://github.com/mgradwohl/MoTrack/issues/305)).
- A name holding U+FFFD stored as valid UTF-8 (`EF BF BD`) is not malformed, and Tracker opens the
  archive. Such names come from tools that already replaced bytes they could not decode. MoTrack treats
  the name as [unsafe](#unsafe-and-non-project-archive-members): the member is skipped, reported and
  kept when saving, and a project with such a name refuses the archive.
- Saving into an archive keeps every name's bytes and its flag, set or clear. The writer accepts any
  name that is valid UTF-8.
- Tracker reads each name from the member's local record. MoTrack reads those records too, in libarchive's
  order, and uses a stored name only where it explains libarchive's name
  ([#378](https://github.com/mgradwohl/MoTrack/issues/378)): a name that libarchive cut at a NUL keeps the
  NUL, which makes the member [unsafe](#unsafe-and-non-project-archive-members), and a name that libarchive
  took from an Info-ZIP Unicode Path extra field (`0x7075`) is the stored one, with `/` for `\` as libarchive
  reads it. MoTrack finds the records with libarchive's checks of the end records. Other differences keep
  libarchive's name, such as a final `/` for a folder and `/` for `\` in an MS-DOS name without `/` (Java
  keeps the `\`). Where MoTrack cannot read the records as libarchive does, it keeps libarchive's names. A
  name that starts with U+FEFF loses it, as before ([#442](https://github.com/mgradwohl/MoTrack/issues/442)).

The writer supports bounded, single-disk classic ZIP archives with stored or deflated members. It
uses the [ZIP format specification](https://pkware.cachefly.net/webdocs/casestudies/APPNOTE.TXT)
(local headers, descriptors, central records and end record) to replace only the selected payload
with stored UTF-8 XML and a recomputed CRC32. Untouched compressed local records remain byte-identical;
central records retain their metadata with adjusted offsets. Entry/archive comments, member order,
Unicode names and supporting files survive; only [duplicate unsafe-named copies](#unsafe-and-non-project-archive-members) are omitted. The edited member retains timestamps, attributes and
supported timestamp/Unix-identity/Unicode-name extra fields. Unknown extra fields on that edited
member are refused; untouched members' extra fields remain opaque.

The macOS reference archive exposed libarchive's UTF-8-to-C-locale filename conversion failure
(run 42473238462, job 128714134485). On POSIX systems the reader now scopes a UTF-8 character
locale to the archive call, using `newlocale`/`uselocale` and restoring the caller's thread locale
on success or failure. It never changes the global locale or accepts lossy conversion warnings.
Windows retains the existing wide-path API. Native regression coverage opens the Unicode-member
fixture under an explicit C thread locale and verifies successful extraction and locale restoration.
See the [Apple thread-locale contract](https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man3/uselocale.3.html).
The POSIX regression requires macOS/Linux CI; local Windows checks cannot establish that result.

The limits are 544 MiB compressed, 512 MiB extracted, 4096 members, 8 MiB central metadata and
32 MiB selected XML. Copying uses 64 KiB blocks and cancellation checks. ZIP64, encryption, split
archives, signatures, ambiguous/noncontiguous layouts and member names that are not UTF-8 are refused. A private
staged archive is reopened with the existing validated reader and its selected XML/inventory checked
before an atomic destination replacement. Cancellation, source mismatch, missing media, corrupt ZIP
metadata or a failed destination leaves the existing destination intact. Output cannot replace the
owned source snapshot or extracted files, including their physical spelling through a symbolic-link
temporary-directory ancestor. Archive output-file aliases (including dangling links) are refused.

The compressed source also has an immutable SHA-256 digest captured during the original bounded
snapshot. Standard export copies it into a private working file while hashing the exact copied bytes,
requires the import digest, and performs all ZIP edits from that verified copy. Native bundle saving
hashes the actual bytes fed to its ZIP writer and checks the same digest before committing. Replacing
the writable owned source with a different valid archive, even with identical project XML and member
names, therefore cannot silently change embedded pixels or supporting content in either saved format.
A regression proves both existing destinations survive such a replacement and saving resumes only
after restoring the original bytes.

Native tests cover first/middle/last member replacement, other tabs, opaque binary/support files,
Unicode names, Java deflation/descriptors/comments, native reopen, history, repeated export and
failure/cancellation. The corpus independently checks edited XML, every untouched payload/compressed
record and central metadata. The baseline and edited archive passed actual Tracker `.trz` loading,
resave, fresh-process reopen and native reimport at `fec0e7a`, Linux job 128733094094 in
[run 42481133737](https://github.com/mgradwohl/MoTrack/actions/runs/42481133737), including every
independent pixel/time/geometry expectation. The destination/member-alias guards also passed at `6e35268`, Linux job 128744838260 in
[run 42484998884](https://github.com/mgradwohl/MoTrack/actions/runs/42484998884). The immutable-source
digest and later guards passed all six checks at `875c3fa` in
[run 42534429062](https://github.com/mgradwohl/MoTrack/actions/runs/42534429062), including actual Tracker
archive acceptance and 95.26% combined C++ coverage, before PR #121 merged. Broader ZIP/media support
remains unfinished. Portable image packaging and paired recovery have their own contracts below.

The additional two-experiment corpus case verifies that selected-member editing does not damage a
second experiment sharing the same images. Its independent archive/XML oracle preserves that
experiment byte-for-byte. The reference opens the actual archive once, matches loaded tabs to the
explicit member inventory, saves every tab through Tracker, and reopens each saved standard file
in its own process. Each tab has separate scientific/media expectations, including a different mass
and track name. Manifest validation and negative oracles reject omitted/duplicate tabs and matching
but incorrect results across save/reopen. Both `tracker_archive_tabs_resave` and
`motrack_archive_tabs_roundtrip` passed at `505c40c5`, Linux job 128744837376 in
[run 42484997811](https://github.com/mgradwohl/MoTrack/actions/runs/42484997811), and at reviewed head
`4a7ccb0` in [run 42534428777](https://github.com/mgradwohl/MoTrack/actions/runs/42534428777) before
PR #124 merged with all six checks green. This scoped application
evidence does not provide native multi-tab workspace editing or expand the supported archive/media schema.



### Paired standard and native output (internal adapter)

The [paired-saving contract](paired-saving.md) defines sibling `.trk`/`.trz` plus `.motrack` output,
separate atomic replacements, bounded journaling, explicit conflict-safe recovery and per-output
results. The adapter stages and validates both files, commits standard first, and retains recovery
data after interruption. It reuses the supported standard writers and does not broaden their schemas.
Native desktop Save now shares its physical media-path rebasing helper with this adapter. Desktop
standard actions, per-output history checkpoints and explicit recovery prompts now use the adapter.
The [desktop contract](paired-saving.md#desktop-save-and-recovery-controls) documents cancellation,
conflicts, session-local paired-save selection and current acceptance limits.

Both recovered linked-image and archived-image modes passed actual Tracker load/save/fresh reopen
and native reimport at `940a7bc`, Linux job 128904840707 in
[run 42537466953](https://github.com/mgradwohl/MoTrack/actions/runs/42537466953), with all six checks
green and 95.48% combined coverage before the adapter merged. The desktop controller passed all six
checks at `d9651f9` in [run 42534998848](https://github.com/mgradwohl/MoTrack/actions/runs/42534998848),
with 95.72% combined coverage. Subsequent fixes retain their own current-head CI and review gates.


## Creating a portable image archive

The internal `writeTrackerImagePackage` adapter exports an audited linked-image experiment to a new
`.trz`. It retains the supported writer's schema/edit restrictions, copies each referenced image byte
for byte, patches only the known ImageVideo references to generated archive member names, and preserves
other source XML. The active document, undo state, native source envelope and original media remain unchanged.
It is an export copy, not a new session save checkpoint or an automatically paired native save.
An edited clip range/stride retains all source images and marks in the package, including those
outside the clip. Single-frame packaging has independent native/XML/media coverage; its new actual
Tracker application acceptance case remains pending.

Preparation uses a private temporary directory, at most 4095 images plus one experiment, 512 MiB total
extracted content and 544 MiB ZIP bytes, with 64 KiB copy buffers and cancellation checks. The generated
ZIP uses DEFLATE with streaming data descriptors and has no trailing block padding. Java’s streaming
ZIP reader rejects descriptors on stored entries, so uncompressed streaming entries are not compatible.
The normal archive reader validates the package, then the image-package adapter decodes every staged
PNG, JPEG or BMP before the destination is atomically replaced. Each header must describe positive
dimensions of at most 32 Mi pixels; one image is decoded at a time and Qt's process-wide allocation
limit remains unchanged. Other formats, corrupt pixels, oversized headers, output-file aliases,
linked-media overwrites, missing images, movies, existing archive inputs, unsupported edits and
nonportable image extensions are refused. The source path appears in image failure diagnostics.
Image bytes are retained without transcoding; native tests cover PNG/JPEG/BMP, while the actual Tracker
application acceptance fixture consists of four PNGs. Broader image-format acceptance remains pending.

Native tests cover native close/reopen, removal of the original files, relocation, embedded native
archive reopen and subsequent standard editing. Independent corpus checks cover exact inventory,
unchanged image hashes and full XML preservation. Actual Tracker load/resave/fresh-reopen acceptance
passed the `packaged-images` mode at `f8ea95f` in Linux job 128802309844 of
[run 42503907010](https://github.com/mgradwohl/MoTrack/actions/runs/42503907010), with all six platform/coverage
checks green. Later revisions still require their own CI and review. Missing or unreadable input diagnostics
include the resolved source path while preserving an existing output.
Paired native snapshot adoption, movies and arbitrary supporting-resource collection remain unfinished.

### Portable archive export

**No command uses it any more** ([#469](https://github.com/mgradwohl/MoTrack/issues/469)). It goes with
[#470](https://github.com/mgradwohl/MoTrack/issues/470).

The locked export wrapper lives in the image-package adapter and calls the project library's synchronous
destination-lock operation. This keeps the dependency one-way: project persistence never calls image
decoders. Linux's static linker exposed the previous wrapper placement as an unresolved package symbol;
the correction passes the ten desktop-export cases, eight package cases and native replacement/stamp-lock
regression locally on Windows, plus formatting and both changed source-file static analyses. Final
revision 7a73ea7 then passed all six checks and review in [PR #130](https://github.com/mgradwohl/MoTrack/pull/130),
[run 42549946662](https://github.com/mgradwohl/MoTrack/actions/runs/42549946662), including Linux build/setup,
Windows/macOS and actual Tracker package acceptance, with 95.72% combined C++ line coverage.

### Linked constant-rate movie edits

The document writer accepts the explicitly audited `XuggleVideo`/`VideoClipControl` schema only through
its movie adapter. Existing point-mass values and image-coordinate marks, clip start/step/count, existing
fixed, fully varying or partly fixed calibration, length-unit labels and the linked media path may change.
Audited independent point-mass names and membership can also change through the movie adapter.
Mass/time-unit labels, numeric clip timing and other parsed fields must remain unchanged. Independent
vectors now use the shared stability audit described below. Filters, other track types except axes, display-orientation
transforms remain refused. The selected-member archive writer uses the same audited movie adapter
after verifying its immutable source, media members and completed native index.
This opt-in schema does not enable movie renames or
membership edits through the media-free writer.

Movie calibration edits retain the original fixed-origin/angle/scale flags and every existing key.
All-fixed geometry has one frame-0 key; varying geometry starts at frame 0 and may add/edit keys within
the complete indexed movie, including frames outside the selected clip. The shared coordinate writer
validates finite/invertible values, bounded frame arrays and image/world precision before replacement.
Creating/removing calibration, removing existing keys, changing fixed flags, locked or unsafe transforms
and keys beyond the full movie remain refused. Known typed-null coordinate-frame padding is preserved
without admitting unrelated null objects or malformed values. Existing axes/distance commands retain
undo/redo and length labels together; native reopen, selected MOV archive saves, paired recovery and
portable MOV packaging use the same validated writer.

Four fixed [movie-calibration corpus modes](../tests/corpus/README.md#fixed-movie-calibration-saving)
independently check a moved origin, 90-degree rotation, nonuniform scale, centimetre labels and all
calculated positions, plus complete movie bytes/times and the untouched image tab. Native export/oracle/
reimport and desktop paired-save regressions passed in [PR #142](https://github.com/mgradwohl/MoTrack/pull/142),
reviewed at `9c864e0`. All six checks passed in [CI 42591194102](https://github.com/mgradwohl/MoTrack/actions/runs/42591194102)
with **95.83% combined C++ coverage (8938/9327)**, including actual Tracker load/save/fresh-process reopen.

The [varying movie cases](../tests/corpus/README.md#varying-and-partly-fixed-movie-calibration) add all seven
nonconstant fixed-flag combinations. Each independently checks existing and newly added keys, every
original-frame mark, complete movie bytes/times and the untouched archive tab through linked, archived,
recovered paired and portable saves. The 28 native exports and independent XML/media/reimport checks
passed actual Tracker load/save/fresh reopen and native reimport in [PR #143](https://github.com/mgradwohl/MoTrack/pull/143),
reviewed at `7e7ace4` with [CI 42602902771](https://github.com/mgradwohl/MoTrack/actions/runs/42602902771)
and **95.83% combined coverage (8940/9329)**.

Default point-mass number formats use the same movie-aware schema audit and remain in the exported
XML after native reopen. Custom formats remain refused under the existing #64 fidelity guard.

A completed native timestamp index must start at zero and agree with the preserved positive Tracker
frame interval within one microsecond for every decoded frame, up to the existing two-million-frame
index limit. Clip endpoints and marks must fit that index. The native runtime frame bound must match
the complete index or the clip endpoint inferred on import; it is removed from the export snapshot,
not written as a standard-file edit. Existing saved `video_framecount`, when present, must match the
index. Decoded timestamps stay in seconds; preserved XML clip time origin and interval use milliseconds.
Native movie analysis remains aligned to the imported clip's time origin. Range edits retain every
original-frame mark and the full movie index; no frames are renumbered or movie bytes rewritten. The
shared clip writer retains its 500000 last-frame bound and checks Tracker's temporary Java-int count.

Movie links use the same physical-directory, retained-location and atomic-write checks as images.
Preflight verifies current readability and identity, not general codec compatibility or protection
from subsequent external media replacement. The original movie bytes are never rewritten. Missing
media, an incomplete/nonconstant index or unsupported edits preserve an existing destination.

Local tests edit, undo/redo, native save/reopen, remove the original project/directory, relocate media,
export, reimport and edit again. The desktop test uses the real background indexer, saves a `.motrack`,
reopens it and saves another mass edit. The corpus probe also uses the real
native decoder; independent XML and movie-byte oracles allow only the requested mass, mark and path.
The edited linked-movie case passed actual Tracker load/save/fresh reopen and native reimport at
`b9ca22d593f961a5a1e0b996d1a573f00f34a04d`, Linux job 128866258456 in
[run 42524910795](https://github.com/mgradwohl/MoTrack/actions/runs/42524910795), with all six CI checks
green and 95.83% combined C++ coverage. The subsequent format/review fixes passed all six checks
and review at d9a24c6 in [PR #133](https://github.com/mgradwohl/MoTrack/pull/133),
[run 42549945960](https://github.com/mgradwohl/MoTrack/actions/runs/42549945960), including the edited
Tracker movie case and 95.71% combined coverage. This scoped acceptance does not establish full
movie interchange or resolve #65.


The movie-range extension adds strided and single-frame native export/reopen cases, desktop Clip
Settings/undo/redo/paired-save checks and two actual-Tracker acceptance modes. Independent whole-XML
expectations permit only the requested range, mass, mark and path; every mark outside the clip remains.
After Tracker saves and freshly reopens, the saved movie reference must resolve locally to the complete
pinned byte count/SHA-256, including excluded frames. Initial Windows validation passes all nine CTest
groups (124.80 seconds), 86 Python tests, both native export/oracle/reimport cases, formatting and
static analysis for all four changed C++ source files, with 95.64% line coverage (8838/9241). Three
existing LLVM function-profile mismatch warnings remain visible. This initial local evidence is
superseded by the merged acceptance below.


A standard movie import initially infers a provisional source-frame bound from its saved clip endpoint.
When the linked movie's full index completes and contains the saved clip, the desktop extends that
bound to the decoded source count without reducing a previously known bound. Otherwise a reopened
single-frame clip could not expand to retained frames beyond its endpoint.
A desktop regression reproduced that failure, then verified single-frame export, standard-file reopen,
index completion, expansion to all four frames, paired resave and display of the retained final frame.
Index completion does not mark the document modified or remove measurements.

If a replacement movie is shorter than the recorded clip, indexing retains the original bound rather
than producing an invalid native document. A regression records a five-frame clip and a mark on frame
4 with an available four-frame movie: native save/reopen retains the range, mark and available index.
An already trimmed native copy also retains its larger known bound, so indexing cannot invalidate an
earlier range that can be restored through undo.
Standard export still rejects this incomplete media/index match and preserves the existing destination.

After the reopen-bound correction, Linux static analysis required a checked image-sequence reference
outside the test's frame loop. With that guard, retained movie bounds and the merged journal-group split,
all ten Windows CTest groups pass in 129.56 seconds with 95.64% production line coverage (8844/9247).
Desktop regressions reproduced both the shortened expansion bound and an unreadable native save
after indexing shorter media, then passed with the corrections. All four related desktop cases, both affected source-file static
analyses and formatting pass. Three existing LLVM profile-mismatch warnings remain visible.
PR [#136](https://github.com/mgradwohl/MoTrack/pull/136) merged reviewed head `4cf2b0f` after all six checks
passed in [run 42561178958](https://github.com/mgradwohl/MoTrack/actions/runs/42561178958), including both
actual Tracker movie-range cases and **95.72% combined C++ line coverage (8874/9271)**.

### Existing movie archive output

An existing `.trz` containing an audited constant-rate MOV file can use the selected-member writer and
paired desktop Save workflow. The original archive, other experiments, compressed media and opaque
members retain their existing preservation contract. The selected XML may change only within the
movie adapter's mass/mark/clip-range and existing calibration limits. Native close/reopen and removal of the original input do
not break the owned archive or index. Both root and nested selected-member paths are covered.

The desktop regression edits mass and clip settings, uses undo/redo and ordinary Save, removes
the original input, reopens the `.motrack` file, saves again and opens it once more.
It displays the original final movie frame and checks that the original archive is kept byte for byte. Missing/changed extracted
movies, incomplete indexes and cancellation preserve the existing output.

The [mixed movie/image archive corpus](../tests/corpus/README.md#existing-movie-archive-round-trips)
adds full-range, strided, single-frame and interrupted/recovered paired cases. Each must pass actual
Tracker loading of both tabs, resaving every tab, fresh-process reopen, native reimport and independent
media-byte checks. Initial Windows validation at `bb373ea` passed all ten CTest groups in 127.00 seconds
with 95.74% line coverage (8852/9246), but [the first Linux reference run](https://github.com/mgradwohl/MoTrack/actions/runs/42565821290)
rejected the original unedited AVI archive. Tracker 6.3.5 omits AVI from its automatic movie-extraction
extensions, then tries to pass the archive URL to Xuggle. This is tracked separately in
[#140](https://github.com/mgradwohl/MoTrack/issues/140); that fixture stays pinned as `archived-avi`, with
native/headless import checks and an explicit application-acceptance exclusion. It is not counted as a
successful round trip. Standard archive output now refuses non-MOV movie members before replacing a
destination, including after native reopen. MoTrack can still open that AVI archive and save a native copy.

The positive reference now uses a genuine QuickTime raw RGB MOV generated from independently specified
pixels/timing. Native and pinned headless Xuggle decoders verify every pixel and timestamp. Both movie
and archive generators are byte-identical across UTC and Pacific/Kiritimati. Baseline archive loading
uses a fresh directory containing only the archive, so adjacent fixture media cannot stand in for extraction;
Tracker's extraction writes are also isolated from the committed fixtures. Corrected Windows validation
passes all ten CTest groups in **123.28 seconds** with **95.74% line coverage (8857/9251)**, all 89 Python
tests, all 30 native/headless Java import cases and all four native archive export/oracle/reimport modes.
Formatting and static analysis of all five changed C++ sources pass; three existing LLVM profile-mismatch
warnings remain visible. The following CI attempts supplied the application/three-platform evidence below.
The next Linux attempt (`4efb381`, run 42567671197) loaded the MOV archive but exposed missing cache
initialization in the bare-`TFrame` reference harness: with `ResourceLoader.ospCache` unset, extracted
movies are marked for deletion on JVM exit. The harness now uses Tracker's public `setOSPCache`
preference API under each subprocess's private home, records that policy and verifies it in all-tab
reports. A bounded headless resource experiment reproduced deletion without the setting and exact-byte
retention with it; the ordinary AVI extraction omission remains. This sets up the standard cache policy;
it does not copy media or change the application loader, saver, expected data or fresh-process gate.
The existing MOV archive slice merged in [PR #139](https://github.com/mgradwohl/MoTrack/pull/139) at reviewed
head `f166ba9`, with all six checks passing in [run 42568545597](https://github.com/mgradwohl/MoTrack/actions/runs/42568545597)
and **95.82% combined C++ line coverage (8887/9275)**. The isolated baseline and all four edited modes passed
actual Tracker loading, saving and fresh-process reopening of both tabs, full media hashes and native reimport.
Broader archived containers, filters, variable-rate timing and broader movie schemas remain unfinished.


## Creating a portable movie archive

`writeTrackerMoviePackage` creates a new `.trz` from an audited, fully indexed constant-rate linked MOV
experiment. It shares the bounded staging/ZIP adapter used for images, preserving the one-way boundary:
project persistence does not link media decoders. The package contains `experiment.trk` and
`media/movie.mov`; the complete source movie is copied byte for byte, including frames excluded by a
trimmed or strided clip. No transcode, frame renumbering or timestamp change is performed.

The standalone movie writer validates mass/mark/clip-range, existing calibration and audited point-mass
identity/membership edits, with unchanged timing against the retained source envelope. Staging clears runtime media bindings only in its
private snapshot, so generated members resolve inside the package. Before atomic replacement, the
normal archive reader reopens the ZIP, resolves its media, and FFmpeg decodes/indexes the staged movie.
Its complete frame count and relative timestamps must match the retained document index. Corrupt media,
changed timing, incomplete indexing, other containers (including AVI under #140), existing archives,
unsupported edits, file aliases and cancellation are refused without replacing an existing destination.
The existing 512 MiB total extracted-media and bounded archive/index/decoded-pixel limits apply.

`writeTrackerMoviePackageCopy` uses the same destination lock and pending-recovery refusal as image
export. The desktop's former **Export portable archive…** command selected the movie adapter for indexed linked
MOV imports, ran it on the bounded save worker, and retained the session's current title, save destinations,
checkpoints, dirty state and undo/redo history. The copied archive has no automatic native companion.

Native tests cover source/native reopen and removal, relocation, complete movie bytes, clip edits,
subsequent embedded native saving and archive resave, stale timing, corrupt sources, unsupported schemas,
cancellation and shared save locks/recovery. Desktop cases exercise export after indexing, ordinary Save
and undo/redo after export, cancellation, refusal of AVI, media removal/relocation, frame seeking and
paired saving of the reopened package. Three independent corpus modes require actual Tracker acceptance:
`packaged-movie`, `packaged-movie-clip` and `packaged-movie-clip-single`. All three passed actual Tracker
load/save/fresh reopen in [PR #141](https://github.com/mgradwohl/MoTrack/pull/141), reviewed at `d0e1a66`;
[CI 42583275559](https://github.com/mgradwohl/MoTrack/actions/runs/42583275559) passed all six checks with
**95.83% combined C++ line coverage (8931/9320)**. The `packaged-movie-calibration` extension passed
in PR #142. All seven `packaged-movie-keyed-calibration` variants passed in PR #143. Broader movie formats and full export authoring remain unfinished.

Local Windows validation at `f18cecd` passes all ten CTest groups in **127.87 seconds** with
**95.75% C++ line coverage (8897/9292)**, 90 Python corpus tests and all three native package
export/oracle/reimport modes. All tracked C++ formatting and five changed-source static analyses pass.
The three existing LLVM function-profile mismatch warnings remain visible.

The subsequent review correction sends the shared image/MOV destination-refusal message through Qt
translation and adds unfinished entries to all three catalogs. Its rebuilt package tests (12 cases),
affected-source formatting/static analysis and catalog checks pass; package behavior is unchanged.

### Movie point-mass authoring

The movie writer now applies the existing source-binding, name-reference and membership audits using
its explicit movie schema. Selected/unselected renames, empty/marked creation, selected/unselected/all
mass deletion and same-name replacement retain stable native IDs through history and native reopen.
Deletion clears the original selected-track reference; a new track with the same name does not inherit
that deleted identity. Known source relationships still require unambiguous resolution, and unknown
fields, dangling links, duplicate/reserved names and out-of-movie marks refuse output atomically.
Broader dependencies, numeric timing edits and mass/time-label edits remain refused. Media-backed
independent vectors are described in the following section.

The two-mass MOV fixture and unchanged image experiment provide 28 linked/archive/paired-recovery/
portable-package reference modes. All pass local whole-XML/media/numeric oracles; the desktop paired-save
regression exercises create, rename, mark, delete, undo/redo and native reopen. All 28 authoring modes
passed actual Tracker application acceptance in [PR #144](https://github.com/mgradwohl/MoTrack/pull/144),
reviewed at `951d92a` with all six checks passing and 95.83% combined line coverage in
[CI 42610128356](https://github.com/mgradwohl/MoTrack/actions/runs/42610128356).


### Independent vectors on image and movie media

The image and constant-rate movie adapters now pass independent vectors through the shared
source-binding, identity, membership and geometry audits. Sample tail/component edits, additions,
removals, the first sample of an empty track, Unicode naming, empty/sampled creation, deletion and
same-name replacement use ordinary reversible commands. All samples must stay within the complete
image inventory or indexed movie, even when outside the selected clip. Native close/reopen and
reordered native lists retain IDs; standard reimport reconstructs bindings in emitted object order.

The snapping and numerical guards require ordinary Arrow/BoldArrow footprints, finite reconstructable
components, bounded dense arrays and no point-mass snap providers for sampled vectors. Every tail
must remain more than eight image pixels from every other potential vector tip and every effective
coordinate origin. Tracker's first draw can expose a trail sample at another playhead; checking only
the sample frame's origin is insufficient. Fixed origin uses the last loaded key. Varying-origin
sample/key comparisons are bounded to one million; the existing 4096-sample bound also limits tip
comparisons. Per-frame calibrated components, endpoint reconstruction and magnitude must remain safe.
Mixed/dependent vectors, vector sums and full display scaling/attachment semantics remain unfinished.
This extension does not change numeric media timing.

Four independent Java-authored fixtures cover linked image and MOV projects and corresponding
mixed-tab archives. Six scenarios run through linked TRK, existing TRZ, interrupted/recovered paired
TRZ and portable TRZ for each media kind (48 modes). Full XML, untouched compressed ZIP records,
all media bytes, independent image/calibrated components, selection, created-track appearance and
native reimport are checked. The desktop regression creates, renames and draws a vector, deletes it,
undoes/redoes, saves a `.motrack` and opens it again. All 48 modes passed actual
Tracker first-draw/load/save/fresh-JVM reopen in [PR #145](https://github.com/mgradwohl/MoTrack/pull/145),
reviewed at `23b3a10`, with all six checks and 95.83% combined C++ line coverage passing in
[CI 42620528465](https://github.com/mgradwohl/MoTrack/actions/runs/42620528465).

The following varying-coordinate extension retains the original fixed flags and existing keys,
supports editing/adding keys, and includes every vector sample when bounding coordinate updates.
Fourteen Java-authored image/MOV coordinate variants cover all seven combinations of fixed and
varying origin, angle and scale. Their linked/archive/package/recovered-pair cases combine coordinate
edits with sample replacement, deletion and addition (56 modes). The corresponding 28 baseline sessions
and 56 edited modes passed actual Tracker load/draw/save/fresh reopen in [PR #147](https://github.com/mgradwohl/MoTrack/pull/147), reviewed at `dc8fed8`, with all six checks and 95.86% coverage in [CI 42655960136](https://github.com/mgradwohl/MoTrack/actions/runs/42655960136). Native
and desktop tests cover history, source removal, native reopen, unchanged raw vectors on coordinate-only
edits, and another frame's origin within or exactly on the snapping boundary. Fixed-flag toggles,
key deletion and moving reference frames remain separate work.

These acceptance fixtures use a zero time origin. The original negative-origin fixtures exposed
[Tracker's missing negative-time vector analysis rows](https://github.com/mgradwohl/MoTrack/issues/146).
Their raw vectors and timing survive, but the live analysis omission is recorded as a non-accepted
reference defect with independent correct expectations. Saving does not shift time to conceal it;
negative-time native vector tables/plots/export and complete reference analysis parity remain open.

### Multiple edited members in an existing archive

The storage adapter now accepts a bounded nonempty set of document snapshots through
`writeTrackerArchiveDocuments`. Each must name a distinct existing member, retain the same immutable
original archive SHA-256, and pass the single-member writer's source, edit, calibration, media-byte
and movie-index checks. Separately reopened native companions can participate without sharing a
payload pointer. Their owned source and extraction directories are all protected from output writes;
every payload's source-file aliases are rejected, including a later owner's link to the output.

The low-level writer accepts borrowed XML views, retained by the caller for the synchronous call.
Rendered XML is accumulated with an incremental 512 MiB aggregate bound and a 32 MiB per-member
bound; final extracted size, including unchanged members, also stays within 512 MiB. Classic ZIP,
4096-entry, 8 MiB directory and 544 MiB compressed-container limits remain unchanged. Every member
must occur exactly once. Physical local-record order and central-directory order are preserved
independently, including when they differ. Untouched compressed records/descriptors and comments
remain exact; only necessary central offsets change. All edited members are re-read from the staged
archive before atomic destination replacement.

This API always renders against the original archive. Its caller must supply the complete set of
edits to retain, including previously saved members. It does not update session checkpoints, retain
closed-tab edits by itself, or define a shared native workspace format. Archive-group persistence,
save coordination and recovery precede the tab UI, as specified in the migration plan.
Merged [PR #152](https://github.com/mgradwohl/MoTrack/pull/152) passes all six checks with 95.88% combined
coverage at `e73ea6f`, including all four actual Tracker grouped modes. Both experiments load, save,
freshly reopen and reimport with independent expectations. No new UI strings were introduced.

## Shared archive-group snapshots

The `ArchiveGroup` persistence API uses an envelope with `kind: "archive-group"`: version 6 around version-5
bodies, and since B2.5 [version 7](#version-7) around version-7 bodies, which is what it writes. Standalone readers
reject group envelopes instead of selecting the first experiment. Desktop dispatch for groups arrived with workspace
input preparation ([#163](https://github.com/mgradwohl/MoTrack/pull/163)).

A group stores a canonical non-null UUID, the SHA-256 of its original archive, and ordered member
records containing their own canonical UUID, exact original archive member key and complete document
metadata of the envelope's body version (5 in version 6, 7 in version 7). The container still has exactly `project.json` and `tracker/source.trz`: every
record shares one immutable archive owner. Unknown experiments, media and opaque members remain in
that original payload. Member records are independent of visible tabs; undo histories and live
session identities are not serialized.

Promotion adopts a known-member native document's owner and current edits. Appending a document
requires that exact owner, not only an equal digest. Independently opened copies remain distinct
logical groups, even when their persistent IDs and source hashes match. A live controller must use
separate runtime identities when coordinating saves; persisted UUIDs are not completion tokens.

Reads and writes reject empty or duplicate members, duplicate/nil/malformed IDs, foreign member keys,
inconsistent original-source bindings and missing/mismatched archive payloads. Writes authenticate
each extracted source against its import-time hash, validate every encoded document by decoding it,
and count compact metadata incrementally before appending it to the group array. Aggregate JSON stays
within 128 MiB; the existing per-XML/archive/container limits and owned-directory/alias protections
remain. Cancellation and errors preserve an existing destination through the shared atomic storage API.

The new local regressions cover native relocation, original-input removal, two edited experiments,
an untouched third experiment, opaque bytes, promotion/ownership isolation, undo/redo, malformed
metadata and refused/cancelled writes. The corpus additionally compares independent-companion export
with shared-group export byte-for-byte before actual Tracker acceptance. Merged #155 at `a672849`
passed all six checks, review and 95.94% combined coverage in
[CI 42737686781](https://github.com/mgradwohl/MoTrack/actions/runs/42737686781). All 237 edited cases
passed, including the four group modes. Live group checkpoints and desktop tab lifecycle remain
later layers; this low-level snapshot API does not mark live documents saved.

## Coordinated archive-group file writes

The next worker-adapter layer adds `writePairedArchiveGroup`: it stages all retained edits into one
standard `.trz` and one same-stem version-6 `.motrack`, reopens and compares every native member, then
commits through the existing paired-save engine. Standalone and group saving share destination locks,
bounded fingerprints, stage validation, observation ordering and the unchanged version-1 recovery
journal. Groups reject `.trk` output, foreign archive owners and unsupported member edits before
replacing either destination. Native-only `writeNativeArchiveGroup` uses the same lock and refuses
pending paired recovery, including a transaction initiated by a standalone save.

Interruption before the journal is published leaves both destinations unchanged and removes staging.
After publication, the existing explicit `recoverPairedDocuments` can finish the complete pair without
the original group, input archive or any live document session. It verifies the expected transaction,
every stage and each existing output before further replacement. Changed destinations or a replaced
journal are preserved for investigation; opening a project never starts recovery automatically.

Five public-API regressions cover source removal, all five interruption boundaries, invalid member
snapshots, native/standalone/group lock contention, post-commit observer failure and transaction/output
conflicts. The four grouped image/MOV corpus modes additionally recover an interrupted pair after
destroying the prior group owners and deleting its previous native file; recovered identities, models
and shared ownership must agree, and the standard output must remain byte-identical to both preceding
export routes. Merged #156 at `a8e6e83` passed all six checks, review and 95.98% combined C++ line
coverage (9280/9669) in [CI 42738323793](https://github.com/mgradwohl/MoTrack/actions/runs/42738323793).
All 237 unique edited Tracker cases passed, including the four paired-group recovery modes; the
three known Tracker defects remain explicitly unaccepted. Local Windows testing also passed all
10 CTest groups and four extended native corpus routes before CI.

These worker results describe written files. Live group membership revisions and per-session native/
standard checkpoints, stale completion handling and desktop close/discard behavior still require the
next controller layer; successful recovery alone does not establish that current live edits are saved.

## Live archive-group records and checkpoints

The current `ArchiveGroupSession` layer owns stable `DocumentSession` records for every retained
experiment. A view borrows its project/history by member ID; view lifetime does not own or remove
the record. Source envelopes, exact member bindings and the immutable archive owner stay inside the
group. The group does not expose a member's standalone save interface, which would permit replacing
the shared native file with only one experiment. Workspace tab selection and close/discard UI are
still separate work.

Opening a prepared native group creates a fresh runtime save identity while retaining its persistent
group/member UUIDs. The workspace foundation also accepts an explicitly identified, freshly loaded
Tracker `.trz` group as a clean baseline with an inferred standard destination and no inferred native
destination. This is not a way to reclassify edited live records as saved.

A Tracker `.zip` experiment is read exactly as a `.trz`, with the same snapshot, bounds and
[member rules](#unsafe-and-non-project-archive-members), but its group gets no inferred standard
destination ([#224](https://github.com/mgradwohl/MoTrack/issues/224)). Tracker 6.3.5 never writes into the
archive a tab came from: `loadTRK` records the archive only as `openedFromPath` and sets no data file, so
**Save** asks for a new `.trk`
([TrackerIO.java#L2511-L2541](https://github.com/OpenSourcePhysics/tracker/blob/34b1b503f6cb55bee031d64ea916bf4f3262504d/src/org/opensourcephysics/cabrillo/tracker/TrackerIO.java#L2511-L2541)).
Its archive export always writes `.trz`
([ExportZipDialog.java#L2851-L2853](https://github.com/OpenSourcePhysics/tracker/blob/34b1b503f6cb55bee031d64ea916bf4f3262504d/src/org/opensourcephysics/cabrillo/tracker/ExportZipDialog.java#L2851-L2853)).
MoTrack's **Save** writes a `.motrack`, which embeds the exact bytes of the `.zip`. The `.zip` is never written. An archive
without a `.trk` project is refused, as Tracker refuses it with "Not a Tracker file". Two more differences: a
`.zip` holding both a project and root-level numbered images opens as the experiment (Tracker opens it as an image
video), and `.jar` archives and zipped image sequences are not opened
([#347](https://github.com/mgradwohl/MoTrack/issues/347)).

Promoting or appending an
idle standalone session transfers its stable owner and
preserves undo history and member identity. Invalid ownership, duplicate members and pending standalone
recovery are refused before ownership transfers. The caller must finish or cancel its standalone jobs
first. A standalone `.motrack` source is not treated as an already-saved group target; conversion requires
an explicit group target. The source file and old edits remain available until group saving succeeds.

`prepareSave` captures one owned group snapshot together with the group membership revision and every
member's runtime identity, edit revision and output invalidations. `SaveState` supplies the existing
destination/recovery ordering rules. Native and Tracker membership save points remain separate from
each member's history: adding or replacing a member is dirty even if its new history is empty. A
completion can mark an output current only for unchanged membership and unchanged member checkpoints.
New edits, replacement, copied persistent IDs and older destination observations cannot clear current
unsaved work. Group writes retain each member's archive-relative media bindings.

Explicit recovery clears only its observed journal record and invalidates both live output save points;
it never proves that the recovered snapshot equals all current members. A fresh complete-group save is
required afterward. Native-only saving cannot clear outstanding Tracker edits once paired saving is
required. Worker snapshots retain their own source owners across live-group replacement.

Twelve public-API regressions cover history-preserving transfer, Save As, retained experiments in both
orders, source removal/reopen, membership changes, member/group replacement, copied IDs, late edits,
reordered writes/callbacks, partial recovery, failed adoption and snapshot lifetime. The four image/MOV
corpus routes additionally retain their earlier independent-companion/shared-native/source-removal
checks, then exercise a stale live save, undo, interrupted group saving, recovery and a fresh save.
Final standard bytes must still match the independently verified export. All 10 Windows CTest groups
pass serially in 170.56 seconds, with 96.01% production-line coverage (9508/9903). All four extended
native corpus modes and both reimports pass, including byte-identical forward/reverse outputs. All
C++ formatting, four changed translation-unit analyses and 63 relative guide links pass. Merged #159
at `c72b6de` passed all six checks and review in
[CI 42745307223](https://github.com/mgradwohl/MoTrack/actions/runs/42745307223), with 96.07% combined
coverage (9537/9927) and all 237 edited actual-Tracker cases. The three known defects remained
unaccepted. This is not desktop-tab or full-port acceptance. The next
[workspace routing layer](workspace-sessions.md) owns these groups and their view identities.

## Version 7

Since slice B2.5 every native save writes version 7 ([design](tracker-document.md#3-native-version-7),
[`native_document.hpp`](../src/native_document.hpp)). It stores the typed document itself instead of the reduced
model of versions 1–5: the import baseline, the identity of every object and its binding to a baseline node, every
typed field with the writer's reading of each edited one, both identity allocators, the media fields and MoTrack-only
extension data. It stores no re-rendered Tracker XML, no dependency graph, no undo history and no order of the tracks
(the list follows the export order). The sections above describe versions 1–6, which still open, and the Tracker
writers, which version 7 does not change.

### Containers

The containers are version 5's: plain JSON, or the ZIP with exactly `project.json` and `tracker/source.trz` for an
archive-backed document, with the same limits (128 MiB metadata, 544 MiB payload, 32 MiB baseline XML) and the same
atomic replacement and cancellation points. A standalone document is one body. An archive group is the group envelope
of version 6 with `version: 7`, whose `members[].document` is the same body for each member; an envelope holds bodies
of its own version only.

### Body

| Key | Content |
| --- | --- |
| `format`, `version` | `"MoTrack"`, `7` |
| `requires` | Names of features a reader must implement. This build implements none and writes `[]`; any entry is refused by name. |
| `readerRevision` | The [reading revision](#tracker-reading-revisions) the typed values follow: the writer's for known associations, otherwise the revision the document kept. A non-negative integer; a revision newer than the reader's is accepted (below). |
| `nextObjectId`, `countdownLowWater` | The counter and the countdown low-water mark, as canonical positive decimal strings. |
| `baseline` | `null`; `{"xmlBase64": …}`, the canonical Base64 of the original XML bytes as in version 2; or `{"archiveMember": name}` when the bytes are that project member of `tracker/source.trz`, so an archive-backed document and every group member store them once. The member form needs the payload and must name the document's own `media.archiveMember`; a known member's baseline is never stored as `xmlBase64`. |
| `associations` | `"none"` (no baseline), `"known"`, `"unknown"` (a baseline that was never indexed: versions 2 and 3) or `"stale"`. |
| `staleBindings` | Present exactly with `"stale"`: `null`, or an object holding the earlier bindings verbatim, which nothing uses at run time ([#317](https://github.com/mgradwohl/MoTrack/issues/317)). `{"trackOrdinals": […]}` holds version 4's records (`trackId`, `sourceIndex`, `kind`); `{"objects": […]}` holds the sidecar entries of a version-7 file whose bindings stopped holding. |
| `objects` | The identity sidecar: one entry per object, in document order. |
| `state` | The typed state: an object keyed by identity for every typed object, live or removed. |
| `media` | The media extension and the document's media fields. |
| `checksum` | In the file's own JSON object, always first: the [checksum](#checksum). A group's members have none. |
| `unverified` | Only `true`, and only when a checksum did not match, now or earlier ([checksum](#checksum)). |
| `missing` | Only in a file that has lost data: what it has lost ([missing data](#missing-data)). Never an empty list. |
| `extensions` | Optional object of named MoTrack data. A reader that does not know an entry writes it back unchanged; this build knows none. Data that holds identities or depends on typed state must be named in `requires` instead. |

A key the table does not list is refused at every level, because a reader that ignored it would drop it on the next
save.

**`objects` entries.** `id` (decimal string), `range` (`"counter"` or `"countdown"`, the allocator the identity came
from, whatever its class becomes), `role` (`"panel"`, `"videoclip"`, `"video"`, `"clipcontrol"`, `"coords"` or
`"track"`), `class` (the exact Tracker class), `path`, `state` (`"live"` or `"removed"`) and, for an unbound object
without typed state, an optional `label`. `path` is `null` for an object MoTrack created or one without associations;
otherwise it lists the steps from the root object to the object's node, each `[ordinal, name]`: the child ordinal
under the parent node and the property name there (`""` for an object node). It generalizes version 4's `sourceIndex`.
An object without an entry in `state` is preserved, not modeled: bound, it is the baseline node as it is; unbound, it
is the class-only placeholder of an unsupported track.

`typed` (a boolean) says whether the object has typed state. An object with `typed: false` and a `state` entry is
refused. One with `typed: true` and no `state` entry has lost it ([missing data](#missing-data)). The class cannot
decide this, because an object that the import cannot present, such as a vector with unreadable samples, has no
typed state whatever its class.

**`state` entries.** `family` (`"panel"`, `"clip"`, `"video"`, `"clip-control"`, `"coordinates"`, `"point-mass"` or
`"vector"`) and `fields`, keyed by the [field descriptor's](tracker-document.md#field-descriptors) id. The writer
stores every field of the family. A scalar field is `{"value": v}`; a frame-keyed field (`framedata`) is
`{"elements": [[frame, bound, numbers…], …]}` in ascending frame order, where `bound` says whether the element still
sits on the baseline node of its frame and the numbers are the family's (a mark `x, y`; a vector sample `xtail, ytail,
xcomponent, ycomponent`; a calibration key `xorigin, yorigin, angle, xscale, yscale`), in image pixels and degrees at
Tracker's loaded frame numbers.

**Values.** A boolean is a JSON boolean, a 32-bit integer a JSON integer, a string a JSON string, and a list an array
of strings (an image sequence's `paths`) or integers (`keyFrames`). A double is a JSON number, which Qt writes with
the shortest digits that read back to the same value; negative zero is `"-0"`, and the accessor results JSON has no
number for are `"NaN"`, `"Infinity"` and `"-Infinity"`. A property the file does not save, or saves unreadably, is
`{"unread": reason}` with `missing`, `wrong-type`, `malformed`, `out-of-range` or `unsupported`, so the difference
between "not saved" and "unreadable" survives. Frame element numbers are finite.

**Edited fields.** For an object bound to the baseline, a field whose value differs from the writer's reading of the
baseline also stores that reading as `base`: `{"value": v, "base": r}` for a scalar. A frame-keyed field stores
`"base": [[frame, reading], …]` for every element that differs: a changed element with its earlier numbers, an
inserted one with `null`, an element that lost its baseline node with its numbers, and a deleted one as a tombstone
(a reading at a frame the elements no longer hold). A field without `base` is unedited. Unbound and removed objects
record no readings.

**`media`.** `references` (current spellings, relative to the document or archive-root-relative) and
`sourceFrameCount` are the typed document's media extension; `movie`, `displayOrientation`, `alignMovieToClip`,
`archive`, `embeddedArchive`, `archiveMember`, `movieFrameTimes`, `movieTimeBase` and `movieTimestampPrecision` have
version 5's meanings and rules.

An abridged body, with one edited point mass:

```json
{
  "format": "MoTrack", "version": 7, "requires": [], "readerRevision": 3,
  "nextObjectId": "5", "countdownLowWater": "18446744073709551611",
  "baseline": {"xmlBase64": "PD94bWwg…"},
  "associations": "known",
  "objects": [
    {"id": "18446744073709551615", "range": "countdown", "role": "panel",
     "class": "org.opensourcephysics.cabrillo.tracker.TrackerPanel", "path": [], "state": "live"},
    {"id": "1", "range": "counter", "role": "track", "class": "org.opensourcephysics.cabrillo.tracker.PointMass",
     "path": [[5, "tracks"], [0, "item"], [0, ""]], "state": "live"},
    {"id": "4", "range": "counter", "role": "track", "class": "org.opensourcephysics.cabrillo.tracker.PointMass",
     "path": null, "state": "live"}
  ],
  "state": {
    "1": {"family": "point-mass", "fields": {
      "mass": {"value": 3, "base": 2},
      "name": {"value": "renamed A", "base": "mass A"},
      "framedata": {"elements": [[0, true, 100, 80], [1, true, 110, 78.5], [2, false, 120, 79]],
                    "base": [[2, null], [3, [130, 77.25]]]},
      "keyFrames": {"value": [0, 1, 2], "base": [0, 1, 3]}}}
  },
  "media": {"references": [], "sourceFrameCount": null, "movie": false, "displayOrientation": false,
            "alignMovieToClip": false, "archive": "", "embeddedArchive": false, "archiveMember": null,
            "movieFrameTimes": [], "movieTimeBase": null, "movieTimestampPrecision": null}
}
```

### Opening

The reader refuses, with a message that says what is wrong and without changing the file, anything that contradicts
the file itself:

- an identity that is zero, not a canonical decimal string, used twice, or outside its range (a counter identity at
  or above `nextObjectId`, a countdown identity below `countdownLowWater`); a counter identity on anything but a
  track; a removed object without a baseline path; a document without exactly one panel; an object whose family does
  not fit its role;
- a `state` entry that names no object, an unknown family or field id, a value of another type than its field, an
  integer that is fractional or out of range, a string that is not valid UTF-16 (a lone surrogate has no UTF-8 form),
  frame elements out of order, with a negative frame, the wrong number of values or a value that is not a finite
  number, a reading that names no element, readings or bound elements on an object without a baseline path, and a
  clip the import never builds (a step size below 1, a negative step count);
- a baseline that is not canonical Base64, exceeds 32 MiB, names an archive member other than the document's, or
  that the reader cannot parse (the typed document needs a parsed baseline, as before); associations that do not
  match the baseline; a baseline path on an object without known associations; `staleBindings` without stale
  associations; media fields that break version 5's rules (frame times from zero and increasing, a time base only
  with frame times, a precision between the tick and max(tick, 1 ms), a clip beyond the source frame count, an
  archive flag that disagrees with the container);
- an unknown key, a `requires` entry, or a higher `version`.

Sizes and depths stay bounded. As in every version, the metadata is read only below 128 MiB, and its objects and
arrays are nested at most 128 deep. In version 7, a baseline path has at most 256 steps (OSP's nesting limit).
Everything the reader allocates is proportional to the metadata it has already read.

The depth is checked before Qt writes the text too, because Qt also writes recursively and has no limit of its own. Only
`extensions`, which is kept as data and never interpreted, can come near the limit.

Bindings are different: whether they hold depends on the reader, not only on the file. Where a path names no node, a
node of another class or role, two entries name one node, an addressable baseline object has no entry, a bound
element has no frame in the baseline, or the reader refuses to import the baseline, the document opens with **every
stored value, native-only, and stale associations**: typed objects keep all their fields (a panel as the unit labels
it showed while bound), Unknown tracks become class-only placeholders, and removed objects, which exist only as
baseline nodes, leave the document. The sidecar entries that had paths are kept verbatim as
`staleBindings.objects`, standard export refuses, and the window's note returns on every open, because it is derived
from the saved state. Only importing the original Tracker file again gives known associations.

**Another reader revision.** With the writer's `readerRevision` the state applies as written. With any other
revision, older or newer:

- a field without `base` takes this reader's reading, so a loader fix reaches every unedited value, and the window
  says once that measurements changed;
- an edited field keeps its stored values, tombstones included, when every recorded reading and every element the
  readings do not list equal this reader's reading; any other difference is a conflict;
- a conflict keeps every stored value of the document (all of one field in one frame space, never an edit beside
  another reader's reading of the next frame), makes the associations stale and keeps the file's `readerRevision`, so
  every open explains it;
- an object that its writer did not type (`typed: false`) and this reader types takes the reading and keeps its identity, countdown range
  included; typed, unedited state of a class this reader does not type follows the reader the same way;
- a field that a later build adds may be missing from a file saved before that: a bound object takes this reader's
  reading of it, at any revision. **Every field that the first version-7 writer stores is required**
  (`detail::isFirstVersion7Field`, a fixed list). In a file without one, the value was lost, at any revision
  ([missing data](#missing-data)). The baseline's value never replaces it, because that could undo an edit without a
  message.

Values without known associations keep the revision they follow, a newer one included.

**Stale bindings of versions 4–6.** Opening a version 4–6 file whose bindings no longer name the source's tracks,
whose values follow an earlier reading that cannot be migrated, or whose source the reader refuses, drops the
bindings as before. Version 5 then wrote `bindings: null`, so the note lasted one session. Version 7 writes them
back verbatim as `staleBindings.trackOrdinals` with stale associations, and the note returns on every open (#317).
Bindings that still name the source's tracks although the typed import cannot hold the stored model stay available
to B1's writers after a version-7 reopen, as after a version-5 one.

### Checksum

Every version-7 file has a checksum, so that MoTrack can warn about damage that nothing else shows. **It finds
accidental changes. It is not a signature:** anyone who changes a file can write a new one. It cannot say what
changed, and cannot repair it.

**The form.** Let `B` be the exact bytes of the JSON object without its checksum. The file's JSON is
`{"checksum":"<64 lowercase hexadecimal digits>",` and then `B` without its first character, `{`. That is 78 bytes
more than `B`, and the 128 MiB limit applies to the result. The checksum is the SHA-256 of these bytes:

1. `MoTrack native checksum 1` and a line feed;
2. `none`, or, for a file with `tracker/source.trz`, the 64 lowercase hexadecimal digits of that member's SHA-256; and
   a line feed;
3. `B`.

The second part has one of two fixed forms without a line feed, so two different pairs of an archive and `B` never
give the same input. **It covers bytes and not values,** so it does not depend on how a JSON library reads or writes
numbers and text. Any other start, such as spaces, uppercase digits or another key first, is not a valid checksum. A
second `checksum` key with another value is refused, also when the checksum covers it.

**What it covers:** everything in the JSON, with the baseline, and the embedded archive. A group has one for its
envelope, its members and their order. It does not cover media files, an external archive that the project only
names, or the rest of a bundle's ZIP data, such as times. Their own checks are unchanged.

**When it does not match,** or a version-7 file has no valid one, the project still opens, unless something else
refuses it. **Its values are used as they are, so results can be wrong,** and the window must say so each time the
project opens. No track is hidden only for this. Lost data is still found and listed. Files that were edited outside
MoTrack, and files from development builds before the checksum, get this warning too. As for
[missing data](#missing-data):
- Known associations become stale, so no changed value can be taken for an edit of the Tracker source. Other
  associations do not change. To export to Tracker, the Tracker file has to be imported again, without the edits.
- No Tracker file can be exported (`DamagedProjectExportError`), and the same rules for save paths apply.
- **The original is protected** when the open finds the mismatch.

A saved copy has its own right checksum, and `"unverified": true` in each document. In a group, that is every member,
because the checksum cannot say which one changed. **No edit, undo or Revert removes the record,** and a member keeps
it when it leaves its group. A file with the record is protected only if its checksum does not match again. Any other
value of `unverified`, or the record with known associations, is refused.

**Versions 1–6 have no checksum, are never checked and never get this warning.** One that has a `checksum` key is
refused. Otherwise, damage to the `version` of a version-7 file could have it read as an older one without a check. A
higher version is refused first, as newer, whatever its checksum is.

The check runs on the worker that reads or writes the file, and a cancelled one has no result. An archive's SHA-256
is already known. For JSON of 128 MiB, the checksum added about 1.2 s to opening and 1.1–1.3 s to sealing, in a
debug build on one Linux PC. **In the same setup, whole saves were not measurably slower than before the checksum,**
probably because the JSON is now turned into text only once (this cause was not tested): the medians of two runs for
a 24 MiB project were 0.86 and 0.99 s, and 0.94 and 1.00 s before. That project was mostly numbers in `extensions`,
and not tracks.

**Before it writes the project's JSON, the writer checks those exact bytes, with the checksum, in memory:** it opens
them as a reader would and compares the result with the document. It then checks that each write worked, and that
the file was replaced. **It does not read the written file back from the disk.** The system could answer from its
own cache, so a match would not prove what the disk holds. If the disk damages the file and the system reports no
error, the damage is only found at the next open. The checksum can then detect it, but cannot bring back the file
that was replaced.

### Missing data

Two kinds of damage do not always stop a file from opening: an object with `typed: true` and no `state` entry, and a
`state` entry without a required field. All other damage is refused, as above. MoTrack looks for both before it uses
any value. **It never replaces lost data with a default or with the baseline's value.**

| What is missing | What happens |
| --- | --- |
| A live track's `name`; the panel's `description`, `selectedtrack` or `semantic_version`; the clip control's `rate`, `frame` or `looping` | The object opens with no value there. |
| Any field of a live point mass or vector except `name`, with or without its name; or its whole `state` entry | The track is **withheld**: it stays in the list of tracks and cannot be shown. The rest of its state is kept as it was read and is not used. |
| Any required field of a removed point mass or vector, also only its name, or its whole `state` entry | The track stays removed and is listed. Nothing of its state is kept. |
| Any other field, or the whole `state` entry, of the panel, clip, video, clip control or axes | The file is refused. |
| Anything of another removed object, or of a track whose class and state family do not match | The file is refused. |

A refused file gives a `MissingDataError` that lists everything that stops it from opening. If nothing does, the
document opens native-only, so no value can come from the baseline. Known associations become stale, and the sidecar
entries that had paths stay in `staleBindings`. As for any document that becomes stale, removed objects leave it, so
a saved copy does not have them. Other associations do not change. **No Tracker file can be exported while anything
is listed** (`DamagedProjectExportError`), also from a project that has no baseline. One such project in an archive is
enough to refuse the whole archive.

**Edits.** No command can change, remove, replace or add a withheld track, also not inside a batch, undo or redo. Its
identity is never given to another track. A new track cannot take its name if that is still known.

**Results.** Nothing may use what is left of a withheld track. **A result that depends on a withheld track must be
unavailable,** for example a center of mass that has it as a member, and must not be calculated without it. No result
depends on another track yet: each plot, table row and CSV row uses the marks of one track and the project's shared
values. A withheld track has no rows in a CSV file. The file does not say so, but after **Export measurements** the
status bar says how many tracks with lost data were not included.

**What is not listed.** If an object has lost both its sidecar entry and its state, MoTrack does not list it, does not
warn about it, and does not protect the file. In a file with known associations, an object of the baseline without an
entry still makes the associations stale, and the window says that they were reset. **The object does not come back
from the baseline,** removed or not. Another reader revision can also find objects without entries, so this alone
does not prove that data was lost. For shared data that MoTrack made, or without known associations, nothing in the
file shows the loss, and it can change results:
- If the clip control is gone in a project without a video object, Tracker's default frame time is used.
- If the axes are gone, the project has no calibration.

**The list.** `missing` holds one record per object, in ascending order of identity: `object` (its identity), `class`
and exactly one of:

- `fields`: the lost field ids, in ascending order. The object is shown without them. While such a field still has no
  value, its entry in `state` is `{"lost": true}`. A required field that is absent is always new damage, even when it
  is listed.
- `withheld`, for a track whose sidecar entry is live and unbound, with `typed: false` and no label. It is
  `{"all": true}`, or holds `fields` as above and `kept`, the remaining `state` entry. If `kept` is absent, all of the
  track's state is now lost. A required field that is in neither place is new damage and is added to `fields`. The
  track's name comes only from `kept`.

- `removed`, for a point mass or vector that had been removed when its damage was found. It is `{"all": true}` or holds
  `fields` as above. No object may have its identity, which must have been issued, and the associations must be stale.
  The record has no name and nothing of the track's state. Only the protected original still has the rest of it.

A file with known associations must not have `missing`. Two records cannot have the same identity.

The list says what was lost, not what is missing now. Setting a listed field or deleting its track keeps the record.
A record never goes away, but a field can leave it when the track is damaged again. If the track had a new name and
now loses its marks, the new name is in `kept` and is no longer listed, because no field can be in both places. If
`kept` is lost, the record becomes `{"all": true}`.
Contradictions are refused, such as a field that is both listed and kept, another class, an unlisted `{"lost": true}`
or a record that names no object. The only record that can outlive its object is one for a deleted track that had
lost its name.

```json
"missing": [
  {"object": "1", "class": "org.opensourcephysics.cabrillo.tracker.PointMass", "fields": ["name"]},
  {"object": "2", "class": "org.opensourcephysics.cabrillo.tracker.Vector",
   "withheld": {"fields": ["framedata"], "kept": {"family": "vector", "fields": {"name": {"value": "v"}}}}}
]
```

**The original file.** If opening a file finds damage that it does not list, MoTrack protects that file from its own
saves while any copy of the document is open, including after a save to another file. It protects the file first and
then reads it again. If the contents differ from what it opened, opening fails and nothing stays protected. For a
group, every member holds the protection. A protected file is not the project's save path, so Save asks for a new
file. While anything is listed, the project never needs a paired save and has no Tracker save path, even if it was
saved as a pair before. A paired save is refused before anything is written, and recovery gives the project no save
path. If a damaged project joins a group while a pair of that group is being saved, that save can still set the
group's native path. That file holds the group from before the damaged project joined it. A file that lists all of
its damage is not protected, so a saved copy can be saved again. A file with no missing data has no `missing` key,
and its bytes are unchanged.

A group keeps these limits after its damaged member is replaced with a whole one, until the group is opened again.

**Limits of the protection.**

- **Only this MoTrack process knows which files are protected.** Other programs, such as a sync client, and other
  running copies of MoTrack can still replace or delete the file. After that, its old place stays protected, but the
  data is gone unless there is another copy.
- **It ends when the project is closed,** or MoTrack exits, because nothing about it is saved. Opening the damaged
  file again protects it again.
- **A recovery that was refused can be finished later.** It keeps its record and prepared files. If neither output
  was replaced before, the refused recovery replaces neither. After the damaged project is closed, the same recovery
  can be run again, and it can then replace the damaged file. To keep that file, copy it to another folder first.
- **Windows has other ways to write a path.** Tests there cover short names, a dot or a space at the end, `::$DATA`,
  junctions, `\\?\`, backslashes and upper case. These are refused while a file is in the original's place, also
  after another program replaced it. Once the file is gone, the tests expect only junctions and the `\\?\`,
  backslash and upper-case paths to be recognized as its place. Then there is no original left to replace. A hard
  link to the original is also refused on every platform with hard links, whether it was made before or after the
  file was protected, and also after another program replaced or deleted the original. `subst` drives and network
  shares were not tested. If MoTrack cannot tell that an existing file is different, it refuses to replace it, which
  can also refuse a file that is not the original.

**Time and space.** Protecting a file reads it three more times: to hash it, to compare it, and to hash it again. It
extracts nothing, so it needs no temporary space. These times are for one project with a 500 MiB archive, close to
the 512 MiB limit for extracted members. It ran in a debug build on one Linux PC with an SSD, and most of the file
was probably already in memory. Other computers will differ.

| Step | Time | Temporary space |
| --- | --- | --- |
| Open it undamaged | 9.4–9.6 s | 1500 MiB |
| Open it damaged, and protect it | 23.4–23.7 s | 1500 MiB |
| Check a destination that is another file of the same size, with a permit or without | 4.6–4.7 s | none |
| Take a permit for a destination of another size | less than 0.01 s | none |
| Take a permit while nothing is protected | 0.2 µs | none |

A destination is hashed only when its size is the same as the original's. This happens while the permit is held, and
a thread that protects another file waits for the permit. A writer that asks for a permit waits only while a file is
added to or updated in the list. Opening, protecting and checking should run on worker threads.

### Writing

A save encodes the body and decodes it again before any file is replaced; a body that would not reopen as the
document it was written from is refused, and the existing file stays. The writer also refuses a frame element bound
to another frame's node, a frame time that is not finite, an archive member that no longer matches the baseline, and
bindings kept for B1's writers that contradict the document. Paired saving and the group writer
use the same body, so companions are version 7. The final bytes have the [checksum](#checksum). Recovery journals are
not native files, and have none.

The check parses and decodes the exact bytes that will be stored, because parsing can change or refuse what the JSON
objects in memory hold. A group is checked as a whole: its envelope adds nesting levels, so a document that reopens
on its own can be too deep inside a group. Such a save is refused and the existing file is kept.

Strings are exact. A U+FEFF (a byte order mark, which imported text can contain) is always written as the escape
`\ufeff`: Qt's JSON parser drops one that begins an unescaped string. Version 5 dropped it from the start of names
when saving.

### Compatibility

| File | This build | Builds before version 7 |
| --- | --- | --- |
| Versions 1–5, version-6 groups | Open as before, into the same typed documents ([reading versions 1–6](tracker-document.md#reading-versions-16)); the next save writes version 7 | Open |
| Version 7 | Opens | Refused: "Invalid MoTrack workspace." for a document, "Invalid MoTrack archive group." for a group |
| A higher version, or a `requires` entry | Refused: "This project was saved by a newer MoTrack…" | Refused |

**A ZIP that this build cannot read** can come from a newer version with other entries or larger files
([#481](https://github.com/mgradwohl/MoTrack/issues/481)). After the refusal, MoTrack looks for one `project.json` among
up to 65,536 entries, with a ZIP directory of up to 16 MiB. If that says that it is a MoTrack project with a higher
version, or version 7 with a `requires` entry, the message names the newer MoTrack. In every other case, the ordinary
error stays. Nothing else of the file is used, and it never changes. **A damaged file can also look newer,** so the
message does not say that the file is intact. For this to work, a later version must keep `project.json` in this form,
with `format` and a higher `version` at the top level. In a group, only the envelope is looked at.

A build before version 7 checks the version before it reads anything else: its document reader accepts `version` 1
to 5 without a `kind`, its group reader exactly 6, and both refuse everything else, as builds before version 5 refuse
version 5. Its message does not name the newer MoTrack; from version 7 on, a higher version or required feature does.
A version-7 body holds none of the keys the reduced reader requires (`trackerSource`, `pointMasses`, `clip`, …), so
it cannot be taken for a reduced model even by a reader that ignored the version. Version 7 files are therefore not
readable by earlier builds; keep the Tracker file of a pair, which every build and Tracker open.

Golden files under [`tests/fixtures/native`](../tests/fixtures/README.md) pin how versions 1–7 open, and
`NativeDocument.*`, `LegacyViewParity.Native*` and `native-check` (every corpus case and edit, saved and opened again)
cover the rules above.

## Version 8 (design, not implemented)

**Only a reader of the [container](#container) exists (`src/native_container.hpp`), the code that reads and makes the
JSON of the [envelope](#envelope) (`src/native_envelope.hpp`), and the reader that opens every source of a file
(`src/native_sources.hpp`). The movie reader, the index and the image reader can read media from inside such a file
(`src/stored_media.hpp`). The content of a file can be written into an open temporary file and checked
(`src/native_file_writer.hpp`), and a file can be replaced with it safely (`src/native_replacement.hpp`). No command or
window uses any of this yet.**
No command writes version 8, and this one refuses it. It is the design for one
portable `.motrack` with its media ([#467](https://github.com/mgradwohl/MoTrack/issues/467)) and for several experiments
in one `.motrack` ([#468](https://github.com/mgradwohl/MoTrack/issues/468)). The measurements and the discussion behind
it are in #467. "Measured" means only the platform, drive and case of that result.

**Maintainer decisions** (2026-11-30 and 2026-12-12):

- A normal save links to the media. **Save a portable copy…** includes it, and later saves of that portable file keep it
  inside. A quiet note explains this after the first save with linked media.
- After **Save a portable copy…**, the window keeps working on the original file.
- If linked media is missing, the portable copy is refused. The window lists what is missing and offers to find it.
- A file with several experiments **contains** them. It is not a list of other files, so later changes to an
  experiment's own `.motrack` do not appear in it.
- If the drive reports a real error when it is asked to confirm a save, the new file stays, the student is told, and the
  project stays marked as changed until a later save is confirmed ([confirming a save](#confirming-a-save)).

### When a file is version 8

A save writes version 8 only if the file has media inside, a media record with `missing`, or more than one source. **A
project from a version-8 file also stays version 8,** so that nothing that only this version stores, such as the tab
order of a set, is lost when its other sources are removed. A **source** is one standalone experiment, or one archive
group with all its members. Every other save still writes [version 7](#version-7), so older builds can read as many
files as possible. **A version-7 file never has the new entries.**

An archive group whose media is all in its `.trz` is already portable. Its portable copy is a version-7 file, unless the
group comes from a version-8 one.

Builds without the fix of [#481](https://github.com/mgradwohl/MoTrack/issues/481) refuse a ZIP with unknown entries before
they look at the version. They say that the file is invalid instead of that a newer MoTrack saved it.

### Container

Always a ZIP with stored (uncompressed) entries, and ZIP64 where a size or position needs it:

| Entry | Content |
| --- | --- |
| `save` | First. The `saveId` of this save, as 36 ASCII characters. It also marks a [leftover](#leftovers) as MoTrack's own. |
| `tracker/<n>.trz` | Each embedded Tracker archive, byte for byte. `n` counts from 0 without leading zeros. |
| `media/<n>` | Each stored media file, byte for byte. |
| `project.json` | The envelope below. **It is written last,** so an unfinished file without it has no project changes. |

A reader does not depend on the order, except that a leftover is recognized only by `save` at the start. Names in the
ZIP are never used as paths, and original file names are only in the JSON. The reader refuses a file with another entry,
a missing, repeated, compressed or encrypted one, a link, a directory, a name that the JSON does not list, or sizes and
positions that overlap, lie outside the file, overflow or contradict the JSON. `save` must equal `saveId`, or the file
is refused.

**Sizes and CRC-32 values come from the central directory.** The local header must have the same name, method and flags,
and its name and extra lengths say where the data starts. libarchive writes entries with a data descriptor (flag 0x8),
so their local sizes and CRC-32 are 0, and the real values follow the data (measured on Linux with the pinned version).
With that flag, the descriptor must match the directory; without it, the local header must. A local header or descriptor
that does not match damages only its entry: a media file is then [damaged](#damaged-media), an archive stops its source,
and `save` or `project.json` refuses the file. Between the entries there may be only these descriptors. Up to 65,535
other bytes after an entry also damage only that entry, because one wrong bit in its header can look the same. More than
that refuses the file, as does anything that the directory alone shows to be wrong. The same libarchive wrote and read a
4.55 GB file with an entry that starts after 4 GiB.

The ZIP has no comments and ends with its end record. By default, libarchive fills the last block of 10,240 bytes with
zeros after it, so the writer must call `archive_write_set_bytes_in_last_block(writer, 1)`.

### Envelope

| Key | Content |
| --- | --- |
| `checksum` | First, as in version 7, with the input below. |
| `format`, `version`, `requires` | `"MoTrack"`, `8`, and as in version 7. |
| `saveId` | A new random UUID for each save, the same as in `save`. **It can show that a file changed. It never proves that two files are the same,** because a copy has the same one. |
| `archives` | One `{"size", "sha256"}` for each `tracker/<n>.trz`, in order. `size` is a decimal string, as for media. |
| `media` | One record for each `media/<n>`, in order (below). |
| `sources` | At least one source, in the order in which their first experiment was shown, then those with none shown. |
| `view` | `{"shown": [experiment ids in tab order], "selected": id or null}`. An experiment that is not shown stays in the file, as hidden archive members do today. No other view state is stored. |

A **source** is one of:

- `{"kind": "document", "id", "archive", "document"}`: one experiment. `archive` is an index into `archives` or `null`.
- `{"kind": "archive-group", "id", "archive", "members": [{"id", "member", "document"}]}`: the group of today's [group
  envelope](#shared-archive-group-snapshots), with its rules. Its members share one archive.

Every id is a canonical UUID that is not nil and is used once in the file. An archive group and its members keep theirs.
A standalone experiment gets one when it is first written to a version-8 file. If an id is already used, because the
same group was opened twice, the second source gets new ones. **Each archive belongs to exactly one source,** and two
sources with equal archives store both, because equal bytes do not make them one group.

`document` is the [version-7 body](#body) without `format`, `version`, `checksum` and, in `media`, with one more key:

- `stored`: `null` if the document's media is linked or in its archive; otherwise one index into the envelope's `media`
  for each entry of `references`, in order.

`requires` and `readerRevision` stay in each document. `tracker/source.trz` in the version-7 text means the source's own
archive. **A document has all of its media inside or none of it,** but the documents of one file can differ. A file is
portable if no document links to media and no media record has `missing`. So portable and linked experiments can be
combined without silently changing either, and the window shows which ones are linked.

A **media record** is:

| Key | Content |
| --- | --- |
| `size` | In bytes, as a canonical decimal string, at least 1. |
| `blockSize` | `262144` in this version. |
| `digest` | The file's identity: the SHA-256 of `MoTrack media 1`, a line feed, `size`, a line feed, and the 32 bytes of each block's SHA-256, in order. 64 lowercase hexadecimal digits. |
| `blocks` | One string with the SHA-256 of each block, in order, 64 digits each. The last block can be shorter. Absent with `missing`. |
| `missing` | Only `true`, for [media that was left out](#damaged-media) because it was damaged. There is then no `media/<n>`, and `n` is not used again in this file. `digest` is `null` if it is unknown, because the damage was in it. |

`digest` needs only one pass over the file, and opening a project checks it against `blocks` without reading the media.
If they do not match, or `blocks` has a wrong length, only this media is damaged.

For stored media, the document's `references` hold only the original file names, without a folder. A name must be one that
every system can have, with the rules for [archive members](#unsafe-and-non-project-archive-members): for example no
`/`, `\`, `:`, `?` or control character, no dot or space at the end, and not `..` or `NUL`. It has at most 255 bytes of
UTF-8, and none of the characters U+007F to U+009F, or of those that change the direction of text (U+061C, U+200E, U+200F,
U+202A to U+202E, U+2066 to U+2069), because they can hide what a file is. So the same file opens everywhere, and a
message shows the real name. **A writer must shorten or change a name that does not fit** (`isStoredMediaName`). That loses
nothing that MoTrack needs, because the name is only a hint. `storedMediaNames` keeps every name that fits. Otherwise it
uses the last part of the name, writes `_` for a character that some system refuses, leaves out marks for the direction
of text and dots and spaces at the end, and writes `_` before the name of a device. A name that is too long loses its
middle, between whole characters, because its end often has a picture's number. The extension stays. Different media
entries of one document get different names, also where a system does not distinguish case or Unicode forms: `a (2).png`.
The extension stays the last part: a second `.png` becomes `media (2).png`.
Linked references and those into an archive keep version 7's paths and rules, and a save rebases links as today. The name is the hint for
FFmpeg and Qt's image readers, and the suggestion for **Save the media as a file…**. Two references with the same size
and digest share one record, also from different experiments, and keep their own names. A record that no document uses
refuses the file, but only if the checksum matches and every document could be read. Otherwise one wrong index would do
the same, so the file opens unverified, and a save to another file leaves the unused media out.

**Checksum.** The form is version 7's, with `MoTrack native checksum 2` and a line feed, and then `B`. `B` has the size
and SHA-256 of every archive, and the size, digest and block table of every media file, so nothing else is needed. It
does not prove that the media is unchanged: reading gigabytes before a project opens would take too long. The CRC-32 of
`project.json` in the ZIP is not checked, because this checksum says more, and a wrong one does not refuse the file.
**The media is checked block by block when it is read.**

**Finding the same media.** A writer knows a file's digest only after it has read it. So it first reads each local file
that has the size of another local file, of stored media, or of media that was left out with a known digest. All other
local files are read only once, for writing. Two paths with the same file identity, size and times are one file and need no
comparison. Names, sizes and times alone never decide it. The bytes that are written later must give the same record,
and a file that was only compared must still have its size and time when all media is written. Otherwise, the save stops.
If a local file and stored media have the same content, the local file's bytes are used, in any order. So a damaged copy in
the project does not stop a save that also has the intact file.

### Limits

Version 8 nests a document up to two levels deeper than a version-7 file. As for groups today, a save that would exceed
the depth is refused before anything is written.

Fixed, with a test just below and just above each one. These are first values, and step 2 confirms or changes them with
measurements of time and memory:

| What | Limit | Why |
| --- | --- | --- |
| `project.json` | 128 MiB, nested 128 deep | As today. The block table takes 256 KiB for each GiB of media. |
| Sources; experiments | 256; 4,096 | A tabset's 256 files; an archive's 4,096 members. |
| Media files | 20,000 | New. An image sequence has one for each picture. |
| Each archive | 544 MiB, 512 MiB extracted | As today. |
| All archives | 2 GiB, and 2 GiB extracted | New. Larger ones refuse the file. They are extracted to temporary space when the file opens. The free space is checked first. An archive that is refused before its extraction starts, for example because it is damaged, too large alone or has `a.trk` and `A.trk`, stops only its source and counts nothing. **Once the extraction has started, everything that it extracts counts,** also if the archive is refused later, so the work has a limit. |
| Files and folders of all archives | 65,536, also the folders that only a longer name implies | New. More refuse the file, like the sizes. Long names can imply 32,000 folders in an archive of 513 KB, and creating and removing them is slow. They are counted before anything is extracted, and again during it. Version 7 has no such limit. |
| A media file, and the whole file | None of their own | The disk and checked 64-bit positions limit them, and the block table in `project.json`: less than 512 GiB of media. |

### Reading media

**One source class** replaces the path that the readers open today: a file or a part of one, with its position, length,
original name and, for stored media, its block table. The movie reader, the index, the movie worker and the image reader
use it. It keeps the rules of `detail::readBytes` and `detail::seekBytes`: the first failed read, seek or block check is
final for its reader, and is never the end of the movie. A part has a fixed end, so the rules for growing files do not
apply to it, and `AVSEEK_SIZE` is its length. No read or seek can leave it. As built, the readers take a Qt device: the
`QFile` of a whole file, as before, or a `StoredMedia` for a part. So nothing changed for whole files.

- **A position is valid only with the open handle that it was read from.** Each reader opens the file once, checks
  through this handle the directory, `project.json` and the media record, and then uses only this handle. It never takes
  a position from another reader. One handle serves a whole image sequence, not one for each picture. There, each
  picture is its own reader: after a failure, only that picture stays failed. Qt recognizes pictures by their content, so
  it does not need the name.
- **A reader expects the save ID and the media record.** If the save ID differs, the file has changed. If the same media
  (size and digest) is in the new version, it is opened there, and the frame number, time and selection stay. Otherwise
  the window says that the file changed, and nothing continues by itself. The same applies if the file is now of another
  kind, for example of version 7, or changes while it is opened. Media whose own record is damaged is never looked up,
  because its digest can be the one of other media. It gives "damaged" even if another project is in this place now, and
  the save ID that comes with the result tells the two cases apart.
- **An error from the system is not damage.** If a read fails while the file is opened, also of one media file's local
  header or descriptor, the result is "could not be read", and the file is not protected. Another try can succeed.
- **Each block is checked before FFmpeg or Qt gets any of its bytes.** The last few checked blocks are kept for one
  handle (four, so 1 MiB), and dropped with the decoder after a failure. Measured on Linux with a release build of
  FFmpeg: 256 KiB blocks made 40 seeks about 12 % slower. Playback was too uneven to compare. With the source as built (release build), a
  152 MB movie of small pictures took 5.6 instead of 0.8 ms to open, 3.3 instead of 2.2 s to play without pauses, and
  200 instead of 60 ms for 40 seeks. Most of that is probably SHA-256.
- **After a failed check, the reader reads the save ID again.** If that, the size or the time changed, or the path leads
  to another file, the message is "changed while it was read", otherwise "damaged". Both are only for the message.
- **On Windows, readers share reading and deleting, but not writing.** Measured on local NTFS: no other program can then
  open the file for writing, and a save can still replace it. If another program already has it open for writing, the
  reader says so. It never tries again with more sharing. On Linux and macOS, programs can change the file in place, and
  only the block checks find that.
- **The media of an [unverified](#checksum) project plays if its blocks match.** The window already says each time that
  the project's values can be wrong, and that includes which media belongs to which experiment.

**Identity.** Stored media is identified by its size and digest, and not by the `.motrack` file. The movie index is
reused across saves, and between experiments with the same media and decoder settings. As built (`storedMovieIndex`), the
original name must be the same too, because FFmpeg can use it to choose the format. Only complete indexes are kept, for
as long as MoTrack runs and up to 64 MiB, and never one of media with a damaged record.

#### The readers during a save

**A reader goes on in the new file after a save, and its owner does nothing.** The save worker moves it
(`switchStoredMedia`), so no window waits. As built:

- All open handles for stored media are in one list for the process. A reader asks for one block after the other, so it can
  change the file between two blocks. Its position in the movie stays, and so do the checked blocks, because the new file
  has media of the same size and digest. The decoder does not notice it.
- After a replacement, all readers of this place move to the new file. After a save under another name, so do the readers
  of the saved experiments. After a copy, nobody moves.
- The new file is opened and checked like any other, and must have the expected save ID. If it cannot be opened, or does
  not have all media of a reader, the reader stays with its old handle. It still shows the right frames.
- **If the drive does not replace an open file,** the save worker first closes the file in all readers of the process and
  waits for blocks that are being read (`StoredMediaPause`). This happens without the permit.
- **The pause covers only the replacement, not the writing.** The content is written, read back and synced before it. The
  pause ends when the writer has closed the new file, because until then its handle keeps readers out on Windows. The
  check of all media after `MoveFileEx` comes later. So the pause does not grow with the size of the media. If nothing was
  replaced, it ends when the writer returns, and the readers open the old file.
- During such a pause, a request for a frame waits. It can be cancelled. Other frames wait behind it, also those of other
  projects, because there is one worker for frames. A picture never waits, because it is read on the window's thread: it
  gives "paused", and is read again after the save.
- If the file is gone after the pause, or a virus scanner keeps it for a moment, a request gives "could not be read", and
  the next one tries again. This holds for pictures too. Their file is then opened on the window's thread.
  The same if another project was in the place for a moment: its pictures are never shown, because each block is checked.
- If only the entry of some media is damaged after the pause, that is damage of this media, as below.
- A pause of one place and a move to another one can meet, for example if a Save as runs while the old file is replaced. A
  reader is always in exactly one place: the one that moved away is neither paused nor opened again by the old place.
- A pause knows the file by its path. A reader that opened it under another name, through a hard link, is not closed. Then
  the save fails as for a reader in another program.

#### Damaged media

**It does not stop the project from opening.** Marks, measurements and saved frame times stay.

- A frame that needs a damaged block shows the error and its number, never the last good picture. Marking and dragging
  are off there, and stepping and jumping still work. FFmpeg reads ahead, so frames shortly before the damage can show
  the error too. A frame behind the damage is found with a seek. **If the damage is in a part that FFmpeg reads to open
  the movie or to find its frames, no frame can be shown:** for example the start, the index of an MP4, which is often
  at its end, or the end of an MPEG stream.
  As built, the result of a frame, a picture or an index names the damaged media, its block and the version of the file
  (`StoredMediaDamage`).
- The autotracker stops at the first frame that it cannot read, and names it. It never skips a frame by itself.
- The index is compared with the saved times and never replaces them without a question
  ([#476](https://github.com/mgradwohl/MoTrack/issues/476)). If every block matches but the times do not, the stored
  video is still the saved one. That is its own state, as is "could not be checked completely", and neither uses #476's
  text for a changed linked video.
- **The damaged file is protected from the moment the damage is found,** when it opens, is read or is saved, until the
  project is closed. So a repaired project, and one without the damaged media, is saved to another file. As built, there is
  one function for damage that is found later (`WorkspaceSets::mediaDamaged`). It takes the save path away at once, and a
  worker then protects the file against other projects too. Damage in a version that a save has replaced since then is
  ignored, because that version is gone. Damage in a new version counts also before the session hears that its save is
  complete. Damage counts too if it was found for a frame that nobody needs any more.
- **The student can choose a file to replace the damaged media** only if its size and digest are the same. Any other
  file is refused. The next save stores it again. If the digest and the block table do not match, one of them is wrong.
  The stored media is then still right if it matches either one completely, and so is a replacement.
- **New work can always be saved.** A normal save stops at a damaged block. The window then also offers to save without
  the damaged media, to another file. The whole media file is left out, its record stays with `missing`, without its
  digest if that could be the wrong part, and all marks, times and results are kept. If the digest is unknown, the same
  media can be added again only with a question, because nothing can prove that it is the same. The window says this
  clearly, and each time that such a file opens. Later saves keep the record. The same media can be added again later,
  as above. **Save a portable copy…** is refused until then, as for any missing media. If sources with and without the
  media are saved together, the stored media is used for both.

### Damaged sources

The envelope's own keys, `archives`, `media`, `view` and the list of sources with their kinds, ids and archive indexes
must have the right types, counts and indexes, or the file is refused. So is one with a damaged ZIP directory, with a
media record that has another `blockSize` or a missing key, with an empty group, with sources in another order than
`shown`, or with two undamaged records of the same media. A wrong digest or block table, also one that is not
hexadecimal, damages only its media, and a wrong SHA-256 of an archive only its source. Inside the list, each source
opens on its own:

- A document that version 7 would refuse, also for a `requires` entry, one whose `stored` has a wrong count or index, or
  an archive that is damaged, stops only its source. So does an unknown key in a source or member, or a wrong or
  repeated member name. The others open, and the window names the one that did not, and why.
- If the checksum does not match, every document is treated as [unverified](#checksum), because the checksum cannot say
  what changed. An archive whose SHA-256 differs from its record marks only its source.
- **While a source did not open for such a reason, the file is protected like any [damaged original](#missing-data) and
  cannot be saved over.** The experiments that opened can be saved to another file. The window says which ones are not
  in it.
- [Damaged media](#damaged-media) is not a damaged source.
- **The archives are first copied and checked, and then extracted.** Before each of the two steps, the free space must be
  enough for all of them. If it is not, or if a temporary file cannot be written or read again, the sources with an
  archive are stopped as "could not be read", as below. The file is not refused or protected, and the other sources open.
  The same applies to an archive with a name that is too long for this computer, but there the message says that, and not
  that another try can help.
- **What looks like damage can be a change by another program.** Before damage is reported, the reader reads the size, the
  time, the directory, `save` and `project.json` again through the same handle. If one is different, the whole open ends
  with "changed while it was read", and nothing is protected. If only other bytes changed, for example in an archive, and
  the system does not show it in the file's time, nothing can tell this from damage.
- A document whose media is stored cannot also name an external archive. A document with an archive of its own can have
  stored media. For a document without media, `stored` can be `null` or an empty list.
- In an archive group, one refused member stops the whole group. What the members before it have lost is still listed.
- **An archive or media file whose local header or descriptor the system could not read is not damaged.** The reader
  reports it as "could not be read" (`SourceProblem::Kind::Unreadable`, `MediaDamage::Unreadable`). Its source or media
  stays stopped, but the file is not protected because of it. No file is written from this state, also not without that
  media, because opening the project again can succeed.

**Protection must not read gigabytes.** Version 7 reads a protected file three more times. For version 8, the protection
covers the directory, `project.json` and the archives in this way, and the media only by its records
(`protectNativeFile`):

- It compares the size of the file, the save ID, the name, size and CRC-32 of each entry, `project.json`, and the content
  of each archive. **So two files that differ only in the content or the headers of their media count as the same, and
  neither replaces the other.** That is safe, and a protected file is also found after more of its media is damaged. The
  positions and the unused fields of the ZIP do not count either. An archive with a wrong header counts as "its header is
  wrong", because nobody knows where it starts.
- **The file must still be the one that was opened.** The reader keeps what it read (`NativeSources::contents`), and the
  protection starts only if the file still matches it. An archive that was not read then is not compared. So damaged media
  that is found much later can start the protection too. If the file does not match, another program changed it: it is not
  protected, and the window says that it changed. Damage to more of the media does not count as a change here.
- A destination that cannot be told apart is refused, as today. So is every other existing file that has the same size
  and that the system cannot read.
- If the system cannot read an archive again, the file cannot be protected, and the project does not open.
- All other files are protected and compared by all of their bytes, as today. That includes a file with a damaged
  directory, which never opens.

### Saving

**Every version-8 file is written by a writer of its own and not by `QSaveFile`,** with linked media too. Measured on
Windows: `QSaveFile` cannot replace a file that is open for reading, and a killed process leaves its whole temporary
file. Any other save whose target is a file that MoTrack has open for reading uses the same writer, also for version 7.

The save works on a snapshot on the save worker, and shows progress in bytes. Before it starts, the window lists the
media with names and sizes, the total, what is missing and the free space, which is only an estimate. **It says that the
whole video is included, also the parts outside the clip, and its file name.** There must be room for a second complete
file. Remote media is never downloaded for a copy. It counts as missing.

1. **Take the target's lock** (the one that saves use today), and refuse a [protected](#missing-data) target, as every
   writer does. **If there is no target,** record that: step 5 then only checks that there is still none, step 6 uses
   the calls for a new target, and step 7 has no old file to check. Otherwise, refuse a read-only target with its own
   message: on Windows, its replacement fails with the same error as for an open file (measured). On Windows, also open
   the target for reading, shared for reading and deleting. It stays open until after the replacement. If it exists and
   cannot be opened, the save stops with the reason. **Before any media is written,** small files in the same folder
   show whether the drive supports deletion on close, turning it off again, and the renames of step 6. If not, the
   [other ways](#drives-without-these-calls) are used from the start.
2. **Write a temporary file next to the target,** through one handle: `save`, the archives, the media, and then
   `project.json` and the directory. New media is read once, and its checksums come from the bytes that are written.
   **Linked media that is copied into the file must still be the one that this session opened.** (A save that only links
   checks nothing here, and keeps references to missing media as today.) The session records the size, time and file
   identity of each reference when the project opens, also for hidden experiments. Size and time must be known and still
   the same, and a movie must also match its saved times and its timeline (`matchesMovieTimeline`). The identity counts
   only if the file system gave one both times, because some have none, and it may not be stable on FAT and exFAT. If
   only the identity differs, the save stops and asks the student to confirm the file, and does not say that it changed.
   A movie without a timeline is indexed first. If something differs, the save stops, and the window says that the file
   changed. If it cannot be checked, the save stops too and says that instead. A copy must not seal another video as the
   one that was measured. **This is no proof:** a linked project has no checksum of its media, so a file that was
   replaced before the project opened, or by one with the same size, time, identity and frame times, is not noticed. If
   the size or time changes during the copy, the save stops too. Stored media is copied block by block, and each block
   is checked first. **A damaged block stops the save. MoTrack never makes a new checksum for damaged data.**
   As built (`writeNativeFile`), everything that can be refused is refused before the first byte is written: the rules and
   limits of the format, with a `project.json` of the final size, each document, which must reopen as it is, and the session's
   check of each local file (`LocalMediaCheck`), without which none is copied. Up to 64 local files stay open from this check
   until they are copied. In a longer image sequence, they are opened again and must have the same size, time and
   identity. After an error, the temporary file is emptied, so that nobody can take it for a project.
   **What nothing can find:** on a drive without file identities, a local file that was replaced by another one of the
   same size with the old time. The save then stores the other file, with right checksums.
3. **Sync the file and check it through the same handle:** the structure, sizes and positions, and that `project.json`
   opens as the state that is saved. On Windows, closing the handle would delete the file. As built, this check uses the
   reader of all sources, so it extracts the archives once more and needs the temporary space for that. Whether the
   media is also read back is an option (`readMediaBack`), and a read from the system's cache does not prove what is on the
   drive. It is off by default. **Step 5b turns it on when the save replaces the only file that holds stored media,** and
   asks the result for it (`CheckedNativeFile::mediaReadBack`). Measured on Linux (ext4, release build, data in the cache):

   | Media | Without reading back | With reading back |
   | --- | --- | --- |
   | One file of 1 GiB | 6.7 s | 12.7 s |
   | One file of 6 GiB | 54 to 58 s | 80 to 85 s |
   | 20,000 pictures | 5.0 s | 6.6 s |

4. **This is the last point where the student can cancel.**
5. **Check that the target is still the file that this project was opened from or last saved to**
   ([#255](https://github.com/mgradwohl/MoTrack/issues/255)): the same checksum, save ID and media records. The
   comparison of a [protected file](#damaged-sources) can do this without reading media (`matchNativeContents`), but an
   archive that was not read before makes the answer uncertain. If it is
   not, or that is uncertain, the save stops and asks: replace it, save elsewhere or cancel. "Replace" starts the checks
   again. The permit is never held while the window waits for an answer. Directly before the next step, the path must
   still lead to the checked file. The process holds its `ReplacementPermit` from here to step 7.
6. **Replace the target, in one function.** On Windows, it first turns off the deletion on close and then renames.
   Nothing else can call either step, because **the other order can lose both files** (measured).

   | | Existing target | New target: refuses one that has appeared |
   | --- | --- | --- |
   | Linux | `rename` | `renameat2` with `RENAME_NOREPLACE` |
   | macOS | `rename` | `renamex_np` with `RENAME_EXCL` |
   | Windows | POSIX rename | The same call without the flag to replace |

   Only the Windows calls are measured, on local NTFS. There, the call without the flag refused a target that had
   appeared (error 183), and both files stayed complete.
7. **Check that the target is the written file and the temporary name is gone,** and on Windows that the old file's
   number of links is one less than before. `rename` can report success and do nothing if both names are the same file
   (measured on Linux). If the result is unexpected, nothing is deleted, and the window says that another program may
   have changed the file.
8. **Confirm the save** ([below](#confirming-a-save)), and let every reader
   [switch to the new file](#the-readers-during-a-save).

**As built (`saveNativeFile`),** steps 1 to 8 are one function for the save worker. `writeNativeSet` adds the switch of the readers. Its
temporary file is in the record of [leftovers](#leftovers). It asks nothing: its report says what happened, and a conflict can be passed
back as consent. Each call of the system is behind a small interface (`src/native_replacement_calls.hpp`), so that tests
can let it fail, or let another program act before and after it. What the design left open:

- **The target is opened on every system,** and opened and looked at again in step 5. Until then, its identity cannot go
  to another file, which matters on FAT. Its number of links is only checked on Windows, because NFS can keep the link of
  an open file.
- **The comparison never reads media.** If a session knows only the checksum of the whole file, as from today's saves, it
  reads the whole file. Where the drive gives no identity or time, step 5 reads it once more while it holds the permit.
- **An existing file that the session does not know** is only replaced if the student chose its name, or agreed to exactly
  this file, and only if it stays the same during the save. Today's saves do not check that. A target that appears during
  the save is always a conflict, also with consent, and the repeated save starts from the beginning.
- **Media is read back** if the save has stored media and the target exists, or if the session knows that it existed. This
  can be more than needed, because the media can also come from another file.
- **A complete temporary file is deleted only if the caller says that the session still has the changes.** Otherwise the
  report says where it is. An unfinished one is always deleted. If nobody can say that a file is the one of this save,
  it stays, and the report names it.
- **On Linux and macOS, the new file gets the rights (mode) of the old one,** as today, and is private until then. Owner,
  access lists and attributes are not copied.
- If a rename reports an error but the names or the content show that it worked, it counts as done. If the temporary name
  is gone and nobody can say what the target is, the result is "unclear" and never "nothing was replaced". The next save
  then accepts both the old file and its own.
- A temporary file that could still be there is always named, also if it could not be checked.

The first error is kept with its cause when it happens. Measured on Linux: after a failed write, `QSaveFile` only said
"Unknown error" at the end.

#### Drives without these calls

USB sticks with exFAT or FAT are a main use of a portable copy, and nothing is measured there yet. **The writer must
work on them.** The maintainer decided on 2026-12-13 that the writer could merge without this test, because no command uses
it. The test on a USB stick must come before the first command that saves such files (step 8). The check in step 1 of a save decides
which of these ways is used:

- Without deletion on close, or where it cannot be turned off again, MoTrack uses an ordinary temporary file, with the
  rules for [leftovers](#leftovers). Otherwise, closing the handle could delete the complete new file.
- As built, the small files of step 1 also show whether the calls do what they say: a file must still be there after its
  deletion on close was turned off and it was closed, and a rename must really refuse an existing name. **Which errors
  mean "not supported" is an assumption on Windows** (1, 50 and 87) **and macOS** (`ENOTSUP`, and `EINVAL` and `ENOTTY` for
  `F_FULLFSYNC`). On Linux they are the ones of the man pages. Any other error stops the save.
- Without the POSIX rename on Windows, no handle may have the target open, also not MoTrack's own from step 1
  (measured). So, in this order: turn off the deletion on close, if it is used; give back the permit; close the readers
  and wait for them; take the permit again and repeat step 5; close the target's handle; and replace it with the plain
  rename by handle (`FileRenameInfo`). The temporary file's handle stays open, so nobody can change the checked file.
  The number of links cannot be checked then, and the gap below is larger. The window shows the same frame afterwards.
  As built, the deletion on close is turned off later, directly before the rename. So a crash while MoTrack waits for its
  readers leaves nothing, unless a rename was tried before: after a blocked one, the deletion is already off, and the
  complete temporary file stays.
- If that does not work either, MoTrack also closes the temporary file and calls `MoveFileEx`. Now the temporary file
  can be changed in the gap too, so step 7 opens the new file and checks its content again, with every block of its
  media.
- A new target needs no more than that on Windows: the plain rename and `MoveFileEx`, both without their flag to
  replace, refuse a target that has appeared (measured on NTFS).
- Where Linux or macOS has no rename that refuses to overwrite, MoTrack creates the target's name itself as an empty
  file, which fails if one exists, and replaces it after a check that it is still that empty file. **This is the one way
  in which a new target has the same gap as an existing one,** because another program could replace the empty file
  after the check. If the second step fails, the file is removed, but only if it is still the same empty one. A crash
  between the two leaves an empty file and a leftover.

"Not supported" never leads to the order that can lose both files. **If a reader blocks the replacement,** MoTrack
closes its own and tries once more. **It never waits for readers while it holds the permit,** because a reader that is
protecting a file waits for that permit. It repeats step 5 afterwards.

If the new file had to be closed for a try that did not work, only its content shows that it is still the right one. That can
take as long as the copy, for example for a stored movie. So it is read before the permit is taken, and under the permit only
identity, size and times are compared. Where the drive does not give them, the content is read again under the permit, because
nothing weaker is a proof. The student can cancel that.

**If no way works,** the old file and the unsaved changes stay, and the window offers another name. The complete
temporary file is deleted only when the session still has the changes. Measured on Windows: the deletion on close cannot
be turned on again, but an ordinary delete through the same handle works.

**If the save worked but the video cannot be opened afterwards,** the window says that the project was saved and that
the video cannot be shown. It never says that the save failed.

**The gap that stays.** MoTrack's lock works only between MoTrack processes. Between the last check and the replacement,
another program can still change, move or replace the target, and MoTrack can then replace a file that the student never
saw. On Windows, the open handle prevents writing and a replacement by `MoveFileEx`, but not a move, a deletion or a
POSIX rename (measured on local NTFS). No handle that was tried prevents everything and still allows MoTrack's own
rename. Moving the old file away first would protect the other program's file, but then for a moment no file has the
project's name, and a crash would leave it like that.

**Adding data to the end of the file** instead of writing it again is not planned: a crash could damage the only copy.

### Confirming a save

This rule is for every save. The version-8 writer has it from the start, and
[#471](https://github.com/mgradwohl/MoTrack/issues/471) adds it to the others. Until then, those work as today. No text
promises that a save survives a power cut. On macOS, files are synced with `F_FULLFSYNC`, and with `fsync` only where
that is not supported.

A save has succeeded when the new file has replaced the old one and the checks have passed. MoTrack then asks the system
to write the folder to the drive, where the system can do that.

- **Not supported:** the save counts as saved, as today. Which errors mean this is measured on each system. An unknown
  error never counts as "not supported". As built, MoTrack does not ask on Windows, because no call for it was measured
  there. If the user may save in a folder but not open it, the save counts as saved, with "not possible" as the reason. On Linux, a folder sync worked on ext4, tmpfs, ramfs and overlayfs.
- **A real error:** the new file stays and nothing is undone. The window says that the project was saved but that the
  drive could not confirm it, and the project stays marked as changed until a later save is confirmed. The new file is
  still the one that the next save expects at the target, so that save does not report a foreign change.

### Leftovers

A crash can leave a temporary file of several GB. It has a random name of plain ASCII letters and digits, without the
project's name. A small record next to the target, `<target name>.motrack-leftover.json`, names the target and lists
each temporary file with its `saveId`. An entry is written and synced before its temporary file is made, and removed
when that is gone. **A later save adds an entry and never drops another one.** A record that cannot be read is never
replaced: the save then stops and names it. If the name would be too long for the folder, it uses the compact form that
paired saves use. The name must not end in `.motrack-save.json`, which is a paired save's recovery record and blocks
saves. The record has no paths, user name or computer name. Names are stored so that every character survives
([#442](https://github.com/mgradwohl/MoTrack/issues/442)).

**MoTrack never searches for leftovers by their names, and the first version never deletes one without a question,** on
any system. A worker looks only for the files that a target's record names: after that project is shown, when opening a
target fails, and when a save to a target starts. The target of a first copy may not exist, or may be empty. If one is a
regular file whose first entry is `save` with the recorded `saveId`, and no other MoTrack uses it, a quiet note offers:

- **Open as a copy…**, only for a complete, valid project. It opens as a new unsaved project, and the leftover stays
  until that copy is saved, because it can have the only copy of its media.
- **Keep.** The record remembers the file's size and checksum, and the note comes back only if they change.
- **Delete…**, which asks again and checks the file again.

The note shows both times and sizes, and never says which file is newer. In every uncertain case, nothing is deleted.

**As built (`saveNativeFile` and `src/native_leftovers.hpp`),** the record, the look and the three actions exist, without
the note. No command uses them. What the design left open:

- **The record** is JSON with `format` (`MoTrackLeftovers`), `version` (1), `target` and `files`. Each file has `name`,
  `saveId` and, if it was kept, `kept`. All characters other than plain ASCII are written as `\uXXXX`. A file name is
  exactly 26 small letters and digits, so it can never be a path. Anything else, an unknown key, more than 64 files or
  64 KiB, a link or a folder makes the record unusable. Then every save to that target stops, and its error names the file
  and says that the student can move it to another folder, because it only lists temporary files. The report gives the
  window the path and the reason.
- **A record with the name of another target is used,** for example when the student renamed a project together with its
  record. The next save keeps its entries and writes the new name. This is safe, because each file shows by its `saveId`
  whose it is, and a running save to the old name is looked for too.
- **The compact name** is the target's name with `!left` instead of `.motrack`, and not the `!` of paired saves, whose
  record would block saves.
- **The order:** the save first reads the record, before any work. It writes the entry after the small files of step 1, and
  on every drive, also where the system deletes the temporary file by itself. The new record is written to its own
  temporary file (a random name with `.json`), synced and renamed. An error in syncing the folder does not stop the save.
  The entry goes after step 8. If that fails, or after a crash, it stays without a file, which does no harm: the next save
  removes entries whose files are surely gone. The record goes with its last entry.
- **A running save is recognized by locks,** and never by a process ID alone. The target's lock is held during the whole
  save. The temporary file also has a lock of its own: `flock` on Linux and macOS, and on Windows it is open without
  sharing. The system ends both kinds if the process is killed. On Linux and macOS, a file is opened for writing to check
  its lock, where the user may do that, because NFS needs it. Nothing is written. If a drive has no such lock, its files
  are uncertain.
- **The look is in no save's way.** It reads the record and then only checks that there is no lock file of a save. Without
  one, the saves that wrote the entries are over, and no later save writes to their files. If there is one, the look tries
  to take the lock for a moment, because a killed save leaves its lock file. Where that is not possible, as in a folder
  where the user may not write, the files are uncertain. A version-8 save waits up to half a second for the lock. Today's
  saves do not wait: they can still be refused in the moment in which a leftover is kept or deleted, or in which a look
  removes the lock file of a killed save.
- **A record that is in use is tried again** for up to half a second, when it is read and when it is replaced. This happens
  on Windows, while another MoTrack writes or reads it. After that, the look only says that it is busy, and a save is
  refused as busy. Neither says that the file should be moved.
- **A file is complete** if it opens with a right checksum and without any damage. Its media is not read. A file with
  MoTrack's start and a list of contents that is not valid otherwise was changed by somebody, and is uncertain. An empty
  file is uncertain too.
- **Keep** also remembers the time of the file. If size and time are the same, the checksum is not computed again, because
  that could take a minute at each opening. If only the time differs, it is.
- **Delete** opens the file so that no other MoTrack can use it, checks it again completely, and then compares size, time
  and identity once more under the target's lock. Windows deletes the open file itself. On Linux and macOS, another
  program can still replace the name between this check and the deletion. Without file identities, nothing is deleted.
- **Open as a copy** holds the file until the copy is saved, so that no other MoTrack deletes it. The entry stays. The
  window must then call the deletion.

**What stays:** a crash can leave small files that no record names: up to two of 30 bytes from step 1, and one unfinished
record. A crash between the two steps of a new target without its own rename leaves an empty target. If the student
renames the target but not its record, nothing finds the file until a project has the old name again.

### Several experiments

How the window uses such a file is in [workspace
sessions](workspace-sessions.md#several-experiments-in-one-motrack-design). The format is the same with linked and with
stored media. With stored media, experiments that use the same video store it once. Each experiment has its own
identities, clip settings and calibration, and no data refers to another experiment.

### Getting the media out

**Save the media as a file…** writes one stored media file with all of its bytes. Each block is checked during the copy,
and a damaged block stops it without leaving a file. An existing file is replaced only after a question. **It must exist
before the portable `.trz` export is removed,** because otherwise a student could not get the video out of MoTrack
again.

Media inside a file never silently becomes a link, and a link never silently becomes a copy. Each change is a choice of
the student.

**As built (`src/media_export.hpp`),** there are two functions for a worker, without a command. They change neither the
project nor the session. What the design left open:

- **One file** (`exportMedia`): a movie, or one picture of a sequence. It uses the replacement of [Saving](#saving)
  (`replaceFile`), so it has the same temporary file, checks, confirmation, conflict and report. An existing file is only
  replaced if a file dialog has asked or if the student agreed to exactly this file. If it changes during the copy, the
  student is asked again.
- **A whole sequence** (`exportPictures`): **all or nothing, into a folder of its own.** The folder must be new or empty,
  so no picture is ever replaced, and no other file gets between them. A new folder is written under a temporary name and
  gets its name when the last picture is in it. **An empty folder stays the student's own,** with its rights: the pictures
  are written into a temporary folder inside it, and get their names when all are complete and checked. If one cannot get
  its name, the ones before it go back into the temporary folder, and are deleted there if they still have the right bytes.
  **Nothing is ever deleted under a name in the student's folder,** because the student can have changed or replaced the file
  since then. Whatever is not surely a picture of this copy stays, and the report names it (`uncertainFiles`). The stored
  names stay. A picture that the sequence shows twice is written once.
- Each block is checked before it is written. Then the file is read back and compared with the block table and the digest.
  The bytes can come from the system's cache, so this does not prove what is on the drive.
- **A damaged block stops the copy, and nothing is left.** The report names the media and the block, and the project file is
  then [protected](#damaged-media). If one picture of a sequence is damaged, no folder appears, but each of the others can
  be copied alone. There is no way yet to get the undamaged part of a movie.
- **It never replaces** a project or a Tracker file of the session, a protected file, or the linked media of an open
  experiment. It also does not write to a place where linked media is missing, because the copy would be taken for it. A
  video that is linked after the copy has started is not known. **Nor are the files of other windows:** each session only
  knows its own, and the services know no session. So with consent, a copy can replace a video that another window has
  linked. The command must add the linked media of all windows to `MediaExportRequest::linked` (step 8).
  `SessionFiles::otherUser` (#545) does not help there: it knows only the same session, and the check of a copy is stricter.
- **Names** must be possible on every system, at most 240 bytes long, without a dot at the start, because Linux and macOS
  hide such files, without `.motrack`, `.trk` or `.trz` at the end, and not the one of a lock or record of MoTrack, such as
  `Ball.mp4~media`.
  `suggestedMediaName` changes the stored name like that.
- **Space:** the free space is asked before the copy, and also whether the drive has FAT32, where a file is always smaller
  than 4 GiB. If the drive does not say it, the first failed write stops the copy.
- **Date and rights** are the ones of a new file, because the project does not keep the old ones. A file that is replaced
  gives its rights to the new one, as for a save.
- **The project can be saved during the copy.** The copy goes on in the new file. It must not run on the worker for saves,
  or a save would wait for it. A copy has a lock of its own (`Ball.mp4~media`), which no
  project has, whatever its name is. Two copies to the same place still exclude each other.
- **After a crash,** the [record](#leftovers) next to the target names the temporary file or folder. It is no project, so a
  look at it says "uncertain", and MoTrack never deletes it. The media is still in the project, so nothing is lost. On
  Windows, the system usually deletes the file of a movie itself, but not a folder. **In an empty folder that the student
  chose,** there is no record, because the temporary folder is visible inside it. Only if the crash comes while the pictures
  get their names, some of them are there already, each one complete, and the others are still in the temporary folder. The
  student can delete both. The next copy into this folder is refused, because it is not empty.

### Order of the work

**No build may write a file that the same build cannot open, play and save again.**

| Step | Content | After |
| --- | --- | --- |
| 1 | #481: name the newer version for unknown entries (done) | — |
| 2 | Version 8's envelope and container, with all checks, and protection. No command writes it. The container's reader (2a), the envelope (2b) and the reader of all sources (2c) are done, and so is the protection (2d). No window uses them yet | 1 |
| 3 | The media source for movies and images, with block checks and damaged media. The source, and the readers that use it (3a), are done. So are the switch to a new version, the reuse of the index and the protection (3b), but no window uses them yet | 2 |
| 4 | #255's [check for today's saves](workspace-sessions.md#files-that-changed) and its question (done) | — |
| 5 | The writer. No command uses it. The content of a file and its check (5a), the temporary file, the replacement, the confirmation and the record of leftovers are done, and so is the switch of the readers (5b). It is not tested on Windows with real readers. The tests on APFS and network drives are open. The test on exFAT and FAT32 must come before step 8 | 2, 3, 4 |
| 6 | The set of sources in the workspace session ([several experiments](workspace-sessions.md#several-experiments-in-one-motrack-design)). Opening, the membership, closing, saving and copies are done. No window or command uses them yet | 2 |
| 7 | **Save the media as a file…** The copy is done; its command comes with step 8. It is not tested on Windows or on a USB stick | 3 |
| 8 | The commands and texts, **only after the writer was tested on a USB stick with exFAT and FAT32,** with [#469](https://github.com/mgradwohl/MoTrack/issues/469) (motrackWindows) | 5, 6, 7 |

### Tests

Each rule is turned off once, and a test must then fail. Each test shows that its case really happened. Tests that
depend on the drive run on ext4, NTFS and APFS, and not only on `tmpfs`.

1. **The same results** from each media fixture as its own file and as a stored one, with data before and after it,
   beyond 4 GiB and with its original name: frames, numbers, times, seeks, the index and the end of the movie.
2. **Damage:** one changed block at a time, and changes in the table, sizes, positions and directory. Every frame is the
   right one, or there is an error. A missing frame without an error is a failure.
3. **Hostile files:** each refusal of [container](#container) and [envelope](#envelope), and each limit.
4. **Interrupted saves:** cancelled or killed before and after each step, with a full disk and with errors in each call.
   The old or the new file is complete, and the unsaved changes stay.
5. **Open readers:** playing, seeking, indexing and autotracking in two windows and two processes during a save. The
   result is the old version, the new one or a clear error, but never a mix.
6. **A changed target:** edited, replaced, moved, removed, a hard link, a link, and a copy with the same save ID.
7. **Leftovers:** incomplete, complete, a student's file with the same name, a copy, a link, a running save, and a
   record or a file alone.
8. **Moving:** only the `.motrack` file goes to another folder, without the originals. All results are the same, with
   image sequences, archives, Unicode names, U+FEFF and experiments that share media.
9. **Several experiments:** mixed sources, portable and linked ones together, two linked videos with the same name in
   different folders, a set reduced to one source, the order and hidden ones, the same group twice, and one source that
   is refused for each reason, also the only one that uses a media file.
10. **Damaged media:** one wrong digit in a digest and in a block table, and a wrong local header; saving without it,
    also with only one experiment; opening that file; and adding the same media and another one.
11. **Targets:** a new one appears directly before the replacement, in each way; a read-only one; and each feature that
    step 1 checks is missing. Linked media on FAT and exFAT, and on a drive without file identities. A linked movie is
    replaced before the copy by another one with the same frame times.
12. **Temporary space:** archives just below and above the total, and a drive without enough room.

### Not decided or not measured

- **SHA-256 is slow with Qt:** 151 MB/s on one Linux PC, so a save takes roughly 7 s longer for each GB. OpenSSL reached
  4,363 MB/s there. Step 5 needs a decision about a faster one, with its license and packages. The format does not
  change.
- **The block size** needs several movies, slow drives and all platforms before step 2 fixes it.
- **Checking a file through the handle that wrote it** (step 3 of a save) works on Linux, also with a file of 1 GiB. It
  is not measured on Windows and macOS.
- **Nothing is measured on macOS.** On Linux, the rename during playback is open. A full disk was tried there on `tmpfs`: the
  writer says so, the old file stays, and the temporary file is gone. On Windows, MoTrack's real readers, large files and the rights and
  attributes of the replaced file are open.
- **Network and cloud folders and power cuts are not tested.** FAT32 and exFAT must be, on a USB stick,
  before the first command that saves one-file projects (step 8). To
  measure a drive, run `.\tools\drive-test.ps1 E:` on Windows, or `motrack_corpus_probe --drive-report <folder>` on Linux
  and macOS. It prints what each call answers, with the error numbers, and the results of whole saves. It writes only into
  a new folder there, and removes it.
- **Media that can never be read:** the writer refuses media and Tracker files that the system could not read, because
  that is no proof of damage. If the error stays, no save of that project would be possible, also to another file. But
  [new work can always be saved](#damaged-media). So step 5 must offer, after another failed try, to save without that
  media to another file, as for damaged media.
- **For #469's poll:** all texts, saving damaged media "as it is" (besides leaving it out), leaving out the original
  file name, and which file the window uses after several experiments were saved together.
