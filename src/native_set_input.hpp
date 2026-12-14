#pragma once

#include "archive_group_session.hpp"
#include "document_session.hpp"
#include "native_envelope.hpp"
#include "native_sources.hpp"
#include "save_targets.hpp"
#include "session_files.hpp"
#include "stored_media.hpp"

#include <QString>
#include <QUuid>

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace motrack
{

// Opens a version-8 file with all of its sources in one step (docs/workspace-sessions.md, "Several experiments in one
// .motrack"). No command or window uses it yet: `prepareWorkspaceInput` still refuses such a file.

/// Where the media of one experiment is, if it is inside a project file. It never changes: after a save, the experiment
/// gets another one. So a reader that compares the pointer knows whether it must open its media again.
struct StoredDocumentMedia
{
    struct Reference
    {
        int index = 0; ///< In the list of media of that file. Two references with the same one share their media.
        ExpectedMedia media;
    };
    QString projectFile; ///< The file itself, without links (`detail::filePlace`).
    QUuid saveId;
    std::vector<Reference> references; ///< One for each of the document's references, in order.

    /// A place for `WorkspaceDocument::mediaLocations` where no file can be. Without it, a file that has the same name and
    /// is beside the project would be taken for the stored media.
    [[nodiscard]] QHash<QString, QString> locations() const;
};

/// A source of the file that could not be opened.
struct StoppedSource
{
    QUuid id;                   ///< Of this opening, and in no file. It names the source in `SetSaveOptions::leaveOut`.
    std::vector<QString> names; ///< Of its experiments, for messages. A name can be empty (NativeExperiment::name).
    SourceProblem problem;
    std::vector<MissingData> missing;
};
/// The names of all their experiments, for a message.
[[nodiscard]] std::string experimentNames(const std::vector<StoppedSource>& sources);

struct PreparedSetSource
{
    struct Experiment
    {
        QUuid id; ///< In the file.
        std::shared_ptr<const StoredDocumentMedia> stored;
    };
    /// Exactly one of these two. Neither has a save path of its own.
    std::unique_ptr<DocumentSession> document;
    std::unique_ptr<ArchiveGroupSession> group;
    QString mediaProjectPath;
    std::vector<Experiment> experiments; ///< For a group in the order of its members.
};

/// All sources of one file, prepared off the owner thread. `WorkspaceSets::adopt` takes them together.
struct PreparedSet
{
    QString path;
    QUuid saveId;
    std::vector<PreparedSetSource> sources; ///< Those that could be opened, as in the file. At least one.
    std::vector<StoppedSource> stopped;     ///< The others.
    EnvelopeView view;                      ///< It can name experiments that could not be opened.
    /// The file as it was read, and then the Tracker files that its experiments name instead of holding them.
    std::vector<KnownTarget> opened;
    /// Tracker files that experiments name, and that are there but could not be opened. They can be the only ones with those
    /// experiments, so the session must not replace them either.
    std::vector<UnreadFile> unread;
    /// Set if the file is damaged, so MoTrack must not replace it.
    std::shared_ptr<const ProtectedOriginal> original;
    /// Protects the files from this session's Tracker writer until the set is adopted or dropped.
    std::vector<std::unique_ptr<OpeningFile>> opening;
};

/// Reads a version-8 file. Run it on a worker. No media is opened: a missing linked video or damaged stored media does not
/// stop anything here. What is wrong with one source stops only that source. Throws ProjectError if the file is refused, if
/// none of its sources can be opened (then MissingDataError, if one has lost too much), and when cancelled.
/// `files`: as for `prepareWorkspaceInput`.
[[nodiscard]] PreparedSet
prepareNativeSet(const QString& path, const std::atomic_bool* cancelled = nullptr, const std::shared_ptr<SessionFiles>& files = {});

namespace detail
{
/// With other limits and answers, for tests.
[[nodiscard]] PreparedSet prepareNativeSet(const QString& path,
                                           const SourceReading& reading,
                                           const std::atomic_bool* cancelled = nullptr,
                                           const std::shared_ptr<SessionFiles>& files = {});
} // namespace detail

} // namespace motrack
