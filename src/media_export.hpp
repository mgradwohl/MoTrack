#pragma once

#include "native_replacement.hpp"
#include "save_targets.hpp"
#include "stored_media.hpp"

#include <QHash>
#include <QString>
#include <QUuid>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace motrack
{

class SessionFiles;

// **Save the media as a file…** (docs/native-format.md, "Getting the media out"): copies media from inside a `.motrack`
// into ordinary files, byte for byte. No command uses it yet.
//
// Run both functions on a worker, but not on the one for saves: a copy can take minutes, and the project can be saved
// meanwhile. The copy then goes on in the new file. They never change the project, the session or the media inside.

/// The linked media of another open document. Nothing may be written over it.
struct LinkedMedia
{
    QString projectPath;
    std::vector<std::string> references;
    QHash<QString, QString> locations; ///< As `WorkspaceDocument::mediaLocations`.
};

/// From `WorkspaceSession::mediaExport`.
struct MediaExportRequest
{
    std::shared_ptr<const StoredDocumentMedia> stored;
    QUuid document;
    std::shared_ptr<SessionFiles> files; ///< Shared with the session, so that a worker sees what is opened meanwhile.
    std::vector<LinkedMedia> linked;
    /// More files that nothing may be written over: the files of other windows, as their projects and linked media. A session does
    /// not know them, so the window adds them here. Each one counts also if it is missing now.
    std::vector<QString> pathsInUse = {};
    std::shared_ptr<std::atomic_bool> cancelled; ///< Set it to stop the copy. The worker then deletes what it wrote.
};

struct MediaExportOptions
{
    /// Called on the worker with bytes. It counts the writing and the check afterwards. `total` never changes, and both are
    /// equal at the end.
    std::function<void(qint64 done, qint64 total)> progress = {};
    bool nameChosen = false; ///< The student has just chosen the name in a file dialog, which asks before it replaces a file.
    std::vector<TargetConflict> consent = {}; ///< The conflict of an earlier report, if the student agreed to replace that file.
    /// `NativeSaveReport::possible` of an earlier report, if the student agreed to a copy that is not complete. It allows only what it
    /// names, for this media: if another picture cannot be copied either, or if another block of the video is damaged, the copy is
    /// refused again, with a new offer.
    ///
    /// **Suggest a new name for such a copy.** With `nameChosen`, it replaces an existing file as every copy does, and that could be a
    /// good copy from before.
    std::optional<MediaLoss> agreed = {};
};

/// A name for a file dialog: the stored name as every system can have it, with room for what a copy needs beside it. It has
/// no folder. `reference` is the index in `StoredDocumentMedia::references`.
[[nodiscard]] QString suggestedMediaName(const StoredDocumentMedia& stored, int reference);

/// Copies one movie or one picture to `path`. It works as a save of a project (`saveNativeFile`), with the same report:
/// - The file appears only when it is complete, and was read back and compared with all checksums. Until then, an existing
///   one stays. The bytes can come from the system's cache, so this does not prove what is on the drive.
/// - **An existing file is only replaced with `nameChosen` or with consent.** Never a file of this session
///   (`SessionFile`): a project, a Tracker file, or linked media of an open experiment. Never one that is protected.
/// - The name must be possible on every system (`InvalidTarget`), and not the one of a project or a Tracker file.
/// - **If a block is damaged, nothing is written.** `damage` is for `WorkspaceSets::mediaDamaged`. If the document has only this file,
///   as a movie, the rest is read too, and `possible` then offers a copy with the bytes as they are and names all damaged blocks. With that
///   consent, the report has the outcome `SavedWithLoss` and names all damaged blocks, and the file is compared with what the project file
///   has. There is no offer if the record or the place of the media is damaged, because nobody knows then which bytes are its own, or if
///   the system cannot read it.
///
/// `problem->writing` says what went wrong with the content, and `problem->media` is `reference`. The file is a new one for the
/// system: its date is the one of the copy. It has the usual rights, or the ones of the file that it replaces.
[[nodiscard]] NativeSaveReport
exportMedia(const MediaExportRequest& request, int reference, const QString& path, const MediaExportOptions& options = {});

/// Copies all pictures of a sequence into a folder of their own, under their stored names. **All or nothing.** The folder must
/// be new or empty (`Exists`), so no picture is ever replaced, and no other file gets between them. A new folder appears when the
/// last picture is in it. An empty one stays the student's own, with its rights: the pictures are first written into a temporary
/// folder inside it, and get their names when all are complete. If one cannot, the others go again. The same picture is written once, also
/// if the sequence shows it more than once. For `problem->media`, see above.
///
/// **If pictures cannot be read, nothing is written,** and the rest of the sequence is checked, so that `possible` names all of them.
/// With that consent, "all or nothing" holds for the others: they keep their names and so their numbers, and the outcome is
/// `SavedWithLoss`. There is no offer if no picture is good.
[[nodiscard]] NativeSaveReport
exportPictures(const MediaExportRequest& request, const QString& folder, const MediaExportOptions& options = {});

namespace detail
{
class ReplacementCalls;

struct DriveSpace
{
    std::optional<qint64> free;        ///< Nothing if unknown.
    std::optional<qint64> largestFile; ///< Nothing if the drive has no small limit.
};
using AskSpace = std::function<DriveSpace(const QString& folder)>;
[[nodiscard]] DriveSpace driveSpace(const QString& folder);

// With other calls and answers of the system, for tests.
[[nodiscard]] NativeSaveReport exportMedia(const MediaExportRequest& request,
                                           int reference,
                                           const QString& path,
                                           const MediaExportOptions& options,
                                           ReplacementCalls& calls,
                                           const AskSpace& space = driveSpace);
[[nodiscard]] NativeSaveReport exportPictures(const MediaExportRequest& request,
                                              const QString& folder,
                                              const MediaExportOptions& options,
                                              ReplacementCalls& calls,
                                              const AskSpace& space = driveSpace);
} // namespace detail

} // namespace motrack
