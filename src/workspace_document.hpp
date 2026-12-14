#pragma once

#include "frame_time_base.hpp"
#include "legacy_project.hpp"
#include "missing_data.hpp"
#include "model/tracker_document.hpp"
#include "movie_cut.hpp"
#include "protected_originals.hpp"
#include "save_targets.hpp"

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace motrack
{

class TrackerArchive;

/// Immutable runtime index retained with a document, independent of decoders and widgets.
/// Absolute presentation timestamps are for seeking; movieFrameTimes remains zero-origin seconds.
/// Never serialized. Adapters validate the physical file and orientation before reusing it. For a movie inside a project
/// file, they validate its size, digest and name instead, so it stays right when the project file changes.
struct MovieTimeline
{
    QString physicalPath; ///< Empty for a movie inside a project file.
    qint64 fileSize = 0;
    qint64 modifiedMsecs = 0;
    bool displayOrientation = false;
    int frameCount = 0;
    std::vector<std::chrono::nanoseconds> presentationTimes;
    /// Why the movie seems to be cut short, from its index (#415). Never saved: indexing the file again tells it.
    std::optional<MovieCut> cut;
    StoredTimes storedTimes = StoredTimes::Used; ///< Never saved either.
    QByteArray mediaDigest = {};                 ///< Only for a movie inside a project file, with its name there.
    QString mediaName = {};
};

struct NativeSaveResult
{
    bool saved = false;
    std::uint64_t observation = 0;               // Process-local completion order shared with paired saves.
    QHash<QString, QString> mediaLocations = {}; // Original-reference bindings; never serialized.
    /// Set when the target is not as the session knows it. Then nothing was written.
    std::vector<TargetConflict> conflicts = {};
};

// Holds a TrackerDocument, whose implicit move constructor can throw with MSVC's STL (see there).
struct WorkspaceDocument // NOLINT(bugprone-exception-escape)
{
    /// The typed document: the Tracker baseline (the preserved source), whether its objects are still associated with
    /// it, the typed objects and the media extension. Index-based code reads `legacyProject(project)`, or the cached
    /// `legacyView` of a live session; code that takes a `TrackerSource` reads `trackerSourceView(project)`.
    model::TrackerDocument project;
    /// Decoded movie frame times in seconds from the first frame, indexed by original frame number.
    std::vector<double> movieFrameTimes;
    /// The movie stream's time base those times were quantized to, with the precision inferred from the
    /// timestamps (#335); unknown for documents saved before #331 (the precision before #335) until the movie is
    /// indexed again. Persisted with the frame times as `movieTimeBase` and `movieTimestampPrecision`.
    FrameTimeBase movieTimeBase = {};
    bool movie = false;
    bool useDisplayOrientation = false;
    bool alignMovieToClip = false;
    std::string archiveReference = {};
    std::shared_ptr<const TrackerArchive> archivePayload = {};
    std::optional<std::string> archiveMember = std::nullopt;
    /// The source associations a native file of versions 4-6 records, for a document whose typed state cannot hold
    /// them: its stored model does not match the typed import of its source, as in files of MoTrack's former DOM
    /// reader, so its objects are native-only and its associations stale. B1's writers still receive these bindings
    /// (`trackerSourceView(const WorkspaceDocument&)`), so standard export makes B1's decision and a native save writes
    /// them back, as before B2.4a; native version 7 keeps them as `staleBindings` (B2.5). Never set with known
    /// associations.
    std::optional<std::vector<TrackSourceBinding>> trackerBindingsKept = std::nullopt;
    /// Native version 7's `staleBindings`: the bindings a file recorded before its associations became stale, kept
    /// verbatim and ignored at run time (#317). Bindings of versions 4-6 that opening dropped are
    /// `{"trackOrdinals": [...]}`; the identity sidecar of a version-7 file whose bindings no longer hold is
    /// `{"objects": [...]}`. Null without stale associations, and while `trackerBindingsKept` holds the bindings.
    QJsonValue staleBindings = QJsonValue::Null;
    /// What the project has lost, in ascending order of the identities. It is saved, no edit removes a record, and
    /// while there is one, the document has no known associations and cannot be exported to Tracker.
    std::vector<MissingData> missingData = {};
    /// Whether the checksum of the file matched, now and earlier. Anything else is saved, and no edit changes it.
    Verification verification = Verification::Verified;
    /// Runtime: this open found damage that the file did not list, so MoTrack must not replace that file. Every
    /// copy of the document protects it, also after the project was saved to another file. Never serialized.
    std::shared_ptr<const ProtectedOriginal> protectedOriginal = {};
    /// Native version 7's `extensions`: named MoTrack data this build does not know, written back unchanged.
    QJsonObject nativeExtensions = {};
    // Runtime source locations captured when opening a desktop document. Never serialized.
    QHash<QString, QString> mediaLocations = {};
    /// The reading of the Tracker baseline that the typed values follow, serialized as `trackerReading`. A native file
    /// that saves none was written by TrackerReading::SavedIndices; opening migrates it when that is safe.
    TrackerReading trackerReading = CURRENT_TRACKER_READING;
    /// Runtime: the typed values follow an earlier reading of the source and could not be migrated without overwriting
    /// edits or losing marks, so standard export is unavailable (#313/#314). Re-derived on every open.
    bool trackerReadingOutdated = false;
    /// Runtime: opening migrated values of an earlier reading to the current one and so changed measurements; a native
    /// save records the current reading. Never serialized.
    bool trackerReadingMigrated = false;
    /// Runtime: why the current reader refuses to import the preserved source, for example because Tracker cannot load
    /// it either (#315), or empty. The stored values then open native-only and unchanged, with the source associations
    /// dropped and the earlier `trackerReading` kept, so standard export is unavailable. Re-derived on every open.
    std::string trackerSourceRefusal = {};
    std::shared_ptr<const MovieTimeline> movieTimeline = {};
};

/// A document from the reduced model, as the native reader of versions 1-6 and the creation of media documents build
/// it: `typedDocumentFromReduced` for the project, every other field as given by `fields` (whose `project` and kept
/// bindings are ignored). `associationsDropped`: opening dropped the source associations (stale bindings, an outdated
/// reading or a refused source). Bindings that were not dropped but that the typed document cannot hold are kept in
/// `trackerBindingsKept`.
[[nodiscard]] WorkspaceDocument workspaceDocument(const LegacyProject& project,
                                                  const std::optional<TrackerSource>& source = std::nullopt,
                                                  WorkspaceDocument fields = {},
                                                  bool associationsDropped = false);
/// The `TrackerSource` that B1's writers take for a document: the view of its
/// typed document, with the bindings the document keeps for them when its associations are stale.
[[nodiscard]] std::optional<TrackerSource> trackerSourceView(const WorkspaceDocument& document);
/// Whether opening dropped source associations that no longer name the preserved source's tracks, so standard export is
/// unavailable until the original Tracker file is imported again: stale associations that neither an outdated reading,
/// a refused source nor kept bindings explain. Native version 7 stores stale associations, so the note returns on
/// every open (#317).
[[nodiscard]] bool trackerBindingsReset(const WorkspaceDocument& document);

/// The source frame count a document adopts when indexing finds `frameCount` frames in its movie: at least the count it
/// already knows, so the extent never shrinks. Nothing when the saved clip does not fit the index, or nothing changes.
/// Apply it with `model::adoptMediaExtent`; a live session installs the result with `DocumentSession::updateProject`.
[[nodiscard]] std::optional<std::int32_t> indexedMediaExtent(const model::TrackerDocument& project, int frameCount);

/// Retains physical media locations before the original project directory can disappear.
/// Call when adopting an external document; clear/rebuild when rebinding its media.
void retainWorkspaceMediaLocations(WorkspaceDocument& document, const QString& sourcePath);
/// Refresh restored aliases against captured physical bases in a private worker snapshot.
/// Successful save completion may adopt these runtime bindings without changing serialized references.
void refreshWorkspaceMediaLocations(WorkspaceDocument& document, const QString& sourcePath);
/// Resolves a retained reference, falling back to the supplied base for uncaptured references.
[[nodiscard]] QString workspaceMediaPath(const WorkspaceDocument& document, const QString& sourcePath, const std::string& reference);

/// Whether the project has lost data or its checksum did not match, now or earlier. Every rule for damaged projects
/// asks this, so that none covers only one kind: no known associations, no Tracker export, and no Tracker save path.
[[nodiscard]] bool hasDamage(const WorkspaceDocument& document);
/// Throws DamagedProjectExportError if the project has damage. Every Tracker writer of a document calls it first, also
/// for one that its associations would refuse anyway: one with no Tracker source has none to refuse it later.
void requireUndamaged(const WorkspaceDocument& document);

/// Imports a standalone Tracker XML file (or one already extracted archive member), retaining its source.
[[nodiscard]] WorkspaceDocument importTrackerDocument(const QString& path);
/// Reads a versioned MoTrack document. Media paths are relative to the document.
[[nodiscard]] WorkspaceDocument readWorkspaceDocument(const QString& path, const std::atomic_bool* cancelled = nullptr);
/// Rebase a private snapshot for native saving. Archive members remain archive-root-relative.
/// Uses physical project directories and verifies every generated local reference; throws before writing on failure.
void rebaseWorkspaceMedia(WorkspaceDocument& document, const QString& sourcePath, const QString& destinationPath);
/// Writes atomically. The caller supplies media paths relative to the destination.
/// Low-level storage only: live-session saves use writeNativeDocument to serialize replacement and observation.
/// Cancellation is checked before serialization, while streaming archive data and before replacement.
/// `beforeReplacement` runs on this thread directly before the replacement. If it throws, nothing is replaced.
/// Returns what was written, from the bytes themselves and not from reading the file again.
FileContents writeWorkspaceDocument(const QString& path,
                                    const WorkspaceDocument& document,
                                    const std::atomic_bool* cancelled = nullptr,
                                    const std::function<void()>& beforeReplacement = {});

} // namespace motrack
