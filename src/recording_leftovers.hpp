#pragma once

#include "capture_folder.hpp"
#include "recording_folder.hpp"
#include "recording_state.hpp"

#include <QDateTime>
#include <QString>
#include <QStringList>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace motrack
{

enum class LeftoverKind : std::uint8_t
{
    Movie,       ///< It can be opened.
    OnlyData,    ///< It cannot be opened, but nobody can say that it is worthless.
    NotConfirmed ///< It was saved or lost: there is no recording here, and the save could not be confirmed.
};

/// A recording that an earlier run of MoTrack left behind, and that the student has to decide about. It is locked until this is
/// destroyed, and then offered again the next time.
struct RecordingLeftover
{
    std::shared_ptr<CaptureFolder> folder;
    RecordingPlace place = RecordingPlace::Own;
    LeftoverKind kind = LeftoverKind::OnlyData;
    /// What is known about it. `target` says where it was being saved, if that is not certain. The phase is "finished" if there
    /// was no valid state.
    RecordingState state;
};

enum class ClipContent : std::uint8_t
{
    Movie,     ///< At least one frame could be decoded.
    NoMovie,   ///< It was read without an error, and its data is certainly no movie.
    Uncertain, ///< Every other answer.
    Unreadable ///< It cannot be read now, or the check was cancelled.
};
/// Opens the file without following a link, and closes it.
[[nodiscard]] ClipContent clipContent(const QString& path, const std::atomic_bool& cancelled);

struct LeftoverSearch
{
    /// The time of the search.
    QDateTime now = QDateTime::currentDateTimeUtc();
    /// For tests.
    std::function<ClipContent(const QString&, const std::atomic_bool&)> content = clipContent;
    detail::ReplacementCalls* calls = nullptr;
};

/// Finishes the removals that were decided before, deletes what was certainly saved or never finished, and returns everything
/// that the student has to decide about. Whatever it cannot check, it leaves alone. It reads whole movies, so it must not be used
/// on the GUI thread. If it is cancelled, it returns nothing.
/// `unchecked` gets the folders of recordings that it could not lock, although no other MoTrack is known to have them. On a full
/// drive, for example, no lock file can be written.
[[nodiscard]] std::vector<RecordingLeftover> findRecordingLeftovers(const std::vector<RecordingRoot>& roots,
                                                                    const std::atomic_bool& cancelled,
                                                                    const LeftoverSearch& search = {},
                                                                    QStringList* unchecked = nullptr);
/// The same for a recording that has just failed, and whose locks this program still has. It needs no state: on a full drive, none
/// can be written.
[[nodiscard]] std::optional<RecordingLeftover> examineFailedRecording(std::shared_ptr<CaptureFolder> folder,
                                                                      RecordingPlace place,
                                                                      const std::vector<RecordingRoot>& roots,
                                                                      const std::atomic_bool& cancelled,
                                                                      const LeftoverSearch& search = {});

} // namespace motrack
