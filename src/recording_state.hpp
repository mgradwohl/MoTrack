#pragma once

#include <QByteArray>
#include <QString>

#include <cstdint>
#include <optional>
#include <variant>

namespace motrack
{

/// What has happened to a recording that waits in MoTrack's own folder (docs/camera-capture.md, "Keeping recordings").
enum class RecordingPhase : std::uint8_t
{
    Recording, ///< The only one that proves that the recording was never finished.
    Finishing, ///< The movie's trailer is being written.
    Finished,
    Saving,
    Kept,      ///< It was saved, but the drive could not confirm it, and MoTrack still has its copy.
    Saved,     ///< A confirmed save. The folder can go.
    Discarded, ///< The student confirmed that it should be deleted.
    Removing   ///< An automatic removal has begun.
};

/// The contents of `state.json` in the folder of a recording.
struct RecordingState
{
    RecordingPhase phase = RecordingPhase::Recording;
    /// From here on, only what is known. Times are in milliseconds since 1970 (UTC).
    std::optional<qint64> ended = {};
    std::optional<qint64> frames = {};
    std::optional<qint64> durationUs = {};
    std::optional<int> width = {};
    std::optional<int> height = {};
    std::optional<qint64> size = {};
    QByteArray sha256 = {}; ///< 32 bytes, or empty until it was calculated.
    /// Where it is or was being saved. **It can contain a student's name, so it is only shown in the window,** and never in a
    /// log, a test or a report. Empty if a path could not be read back exactly.
    QString target = {};
    QString part = {};         ///< The name of the temporary file beside the target. Never a path.
    QString partIdentity = {}; ///< Only a hint. It never proves anything (`localFileIdentity`).

    bool operator==(const RecordingState&) const = default;
};

/// Why there is no state.
enum class NoRecordingState : std::uint8_t
{
    Damaged, ///< This is no complete state. It says nothing about the recording.
    Unknown  ///< From a newer MoTrack. Nothing in this folder may be changed or offered.
};

/// More than any state needs. A longer file is damaged.
constexpr qint64 MAX_RECORDING_STATE = qint64{64} * 1024;

/// Paths that the file could not give back exactly are left out. The same state always gives the same bytes.
[[nodiscard]] QByteArray writeRecordingState(const RecordingState& state);
/// Only accepts the bytes that `writeRecordingState` gives, so that nothing is guessed.
[[nodiscard]] std::variant<RecordingState, NoRecordingState> readRecordingState(const QByteArray& bytes);

} // namespace motrack
