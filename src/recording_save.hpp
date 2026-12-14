#pragma once

#include "capture_folder.hpp"
#include "local_media_path.hpp"
#include "protected_originals.hpp"
#include "recording_state.hpp"

#include <QFile>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

namespace motrack
{

enum class RecordingSaveResult : std::uint8_t
{
    Saved,        ///< Confirmed. The recording folder is gone, or goes at the next start.
    SavedAndKept, ///< The file is in place, but the drive could not confirm that it is stored. MoTrack still has its copy.
    SavedNoCopy,  ///< The same, but the file was moved, so MoTrack has no copy.
    /// Nobody can say that the file at the target is this recording. Nothing was deleted, also not there.
    NotConfirmed,
    TargetExists,    ///< Only without `replace`. It was not touched.
    InCaptureFolder, ///< MoTrack would delete it there later.
    CannotCheck,     ///< Nobody can say whether the target is in a capture folder.
    Protected,       ///< It is, or could be, the original of a damaged project that is open (`check`).
    Failed           ///< Nothing was placed at the target (`cause`).
};

/// Whether a file is in a folder that MoTrack cleans up.
enum class CapturePlace : std::uint8_t
{
    Outside,
    Inside,
    Unknown ///< Nobody can say it.
};
/// `captureRoots` are the paths of all known folders that contain recordings.
[[nodiscard]] CapturePlace capturePlaceOf(const QString& target, const QStringList& captureRoots);

namespace detail
{
/// Gets the number of compared bytes from time to time, and says whether to go on.
using CompareProgress = std::function<bool(qint64)>;
/// False if anything is different or cannot be read.
[[nodiscard]] bool sameContents(QFile& first, QFile& second, const CompareProgress& progress = {});
/// How many names the open file has. 0 if nobody can say it.
[[nodiscard]] int nameCount(ReplacementCalls& calls, QFile& file);
} // namespace detail

struct RecordingSaveReport
{
    RecordingSaveResult result = RecordingSaveResult::Failed;
    bool hasClip = true; ///< Whether MoTrack still has the recording in its own folder, so that it can be saved again.
    DestinationCheck check = DestinationCheck::Different;
    QString cause = {}; ///< What the system said.
};

/// Saves a finished recording, and deletes MoTrack's copy only when what is really at the target was checked: a rename can
/// report success and move nothing (#478). It waits for the drive, so it must not be used on the GUI thread.
class RecordingSave
{
  public:
    /// `known` is the state before the save: "finished" or "kept", with everything that is known about the recording.
    /// `captureRoots` are the paths of all known folders that contain recordings.
    RecordingSave(CaptureFolder& folder, RecordingState known, QStringList captureRoots);
    /// With other calls of the system, for tests.
    RecordingSave(CaptureFolder& folder, RecordingState known, QStringList captureRoots, detail::ReplacementCalls& calls);

    enum class Way : std::uint8_t
    {
        Any, ///< A link or a rename, and a copy only if that does not work.
        Copy ///< As to another drive. For tests.
    };
    /// With `replace`, the student has confirmed that an existing file is replaced.
    [[nodiscard]] RecordingSaveReport saveAs(const QString& target, bool replace, Way way = Way::Any);
    using Progress = detail::CompareProgress;
    /// After `SavedAndKept`, if the student confirmed it. No file was open during the question, so the student could open the saved
    /// one or remove the drive, and another program could change it. So every byte is compared first. Nothing is deleted if
    /// anything is different or cannot be read, or if `progress` says no.
    [[nodiscard]] RemovalResult deleteCopy(const Progress& progress = {});

  private:
    /// Nothing if the target now has a new file, or could have one. Otherwise, why it has not.
    [[nodiscard]] std::optional<RecordingSaveReport> place(bool replace);
    [[nodiscard]] std::optional<RecordingSaveReport> placeCopy(bool replace);
    /// Whether the target is certainly this recording, in a place that MoTrack does not delete.
    [[nodiscard]] bool check();
    [[nodiscard]] bool isTheWrittenCopy(const QString& clipPath) const;
    /// Empty if nobody can say it.
    [[nodiscard]] std::optional<bool> clipIsThere() const;
    [[nodiscard]] RecordingSaveReport notPlaced(RecordingSaveReport report);
    void close();

    CaptureFolder* m_Folder;
    RecordingState m_Known;
    QStringList m_Roots;
    detail::ReplacementCalls* m_Calls;
    QString m_Target;
    QString m_PartPath;
    // Open until the result is certain, so that the system cannot use their numbers for other files.
    std::unique_ptr<QFile> m_Clip;
    std::unique_ptr<QFile> m_Part;
    std::optional<LocalFileStamp> m_PartStamp; ///< Of the file that this save wrote.
    bool m_IsCopy = false;                     ///< Whether `m_Saved` is certainly another file than the clip.
    std::unique_ptr<QFile> m_Saved;
    bool m_Synced = false;
};

} // namespace motrack
