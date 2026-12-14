#pragma once

#include "recording_folder.hpp"
#include "recording_state.hpp"

#include <QString>

#include <cstdint>
#include <expected>
#include <optional>

namespace motrack
{

namespace detail
{
class ReplacementCalls;
}

/// Why the state of a recording could not be read.
enum class StateProblem : std::uint8_t
{
    Missing,   ///< The system clearly says that there is none.
    Damaged,   ///< It says nothing about the recording.
    Unknown,   ///< From a newer MoTrack. Nothing here may be changed or offered.
    Unreadable ///< Nobody can say what it contains.
};

enum class RemovalResult : std::uint8_t
{
    Removed,
    FilesLeft, ///< The recording is gone, but its folder or another file in it is not.
    Kept       ///< The recording is still there, or nobody can say it.
};

/// The only code that deletes a recording in one of MoTrack's own folders. It writes to the drive and waits for it, so it must
/// not be used on the GUI thread.
class CaptureFolder
{
  public:
    explicit CaptureFolder(LockedRecording recording);
    /// With other calls of the system, for tests.
    CaptureFolder(LockedRecording recording, detail::ReplacementCalls& calls);

    [[nodiscard]] const LockedRecording& recording() const noexcept
    {
        return m_Recording;
    }
    [[nodiscard]] QString clipPath() const;
    /// Whether a folder of a recording has a file with data in it. It needs no lock, and follows no link.
    [[nodiscard]] static bool hasClip(const QString& folder);
    /// Which file the recording is now: its identity, size and time of the last change. The identity alone is not enough, because
    /// a later file can get that of a deleted one. Empty if there is no clip, or if the drive cannot say it.
    [[nodiscard]] QString clipMark() const;

    [[nodiscard]] std::expected<RecordingState, StateProblem> readState() const;
    /// Replaces the state in one step, and only says yes if it is certainly on the drive. Otherwise, the old one or the new one
    /// is there.
    [[nodiscard]] bool writeState(const RecordingState& state);
    /// Deletes the state, if it would say something wrong and the right one could not be written. Without a state, a recording is
    /// never deleted without a question.
    [[nodiscard]] bool forgetState();

    enum class Reserve : std::uint8_t
    {
        Made,
        NotPossible, ///< The drive cannot set space aside, or nobody can say why it failed. A recording works without it.
        Full
    };
    /// Sets space on the drive aside, so that a recording can still be finished if the drive gets full (#475).
    [[nodiscard]] Reserve makeReserve(qint64 bytes);
    /// Gives the space back. Whether there was a reserve, and it is certainly gone now.
    bool releaseReserve();

    /// Writes what the system still keeps in memory for the recording to the drive.
    [[nodiscard]] bool syncClip();

    /// Deletes the recording, MoTrack's other files and then the folder, if it is empty. `reason.phase` says why this is allowed:
    /// - `Saved`, after a save that was confirmed, and `Discarded`, after the student confirmed it. Then it goes on if this cannot
    ///   be written.
    /// - `Removing`, if MoTrack decided it without a question. Nothing is deleted if this cannot be written, if there is a file that
    ///   is not MoTrack's, if the folder cannot be locked, or if its lock file
    ///   was damaged. An earlier removal goes on.
    /// Every other phase deletes nothing.
    /// With `clip` (`localFileIdentity`) or `reason.clip`, it only deletes that file, and writes nothing if it is another one. The
    /// state says which file it was, so that the next start does not delete another one either.
    [[nodiscard]] RemovalResult remove(RecordingState reason, const std::optional<QString>& clip = {});

  private:
    [[nodiscard]] QString pathOf(const char* name) const;
    /// Whether the file is certainly not there any more.
    [[nodiscard]] bool deleteFile(const QString& path, const std::optional<QString>& expected = {});
    [[nodiscard]] bool hasForeignFiles() const;
    [[nodiscard]] bool mayRemove(const RecordingState& reason);

    LockedRecording m_Recording;
    detail::ReplacementCalls* m_Calls;
};

} // namespace motrack
