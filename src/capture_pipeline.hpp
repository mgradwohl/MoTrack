#pragma once

#include <QImage>
#include <QObject>
#include <QSize>
#include <QString>
#include <QStringList>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

class QDateTime;
class QFile;
class QVideoFrame;

namespace motrack
{

class CaptureFolder;

/// Which clock stamped a recording's frames: the camera's own presentation times, or (for a camera that
/// supplies none) the time each frame reached MoTrack. Neither is a nominal frame rate.
enum class CaptureClock : std::uint8_t
{
    Camera,
    Arrival,
};

/// Which QVideoFrame field holds a frame's own presentation time. Qt 6.8 to 6.11's macOS (AVFoundation)
/// camera stamps startTime with the previous frame's time and endTime with this frame's; Qt fixed it for
/// 6.12 (qtmultimedia b423e7ee8f). Other backends use startTime.
enum class FrameTimeField : std::uint8_t
{
    StartTime,
    EndTime,
};

/// A finished recording on disk. Frame times are relative to the first frame; dropped frames reached
/// MoTrack but were not written because the encoder fell behind or the camera repeated a timestamp.
/// Frames the camera or its driver never delivered are not counted there; gaps counts frame intervals
/// longer than 1.5 times the median interval, which is where such losses show.
struct CaptureResult
{
    QString path;
    qint64 frames = 0;
    qint64 dropped = 0;
    std::chrono::microseconds duration{0};
    CaptureClock clock = CaptureClock::Camera;
    qint64 gaps = 0;
    std::chrono::microseconds medianInterval{0};
    std::chrono::microseconds longestInterval{0};
    /// The camera changed its frame size, which ended the recording at the last frame of the first size.
    bool sizeChanged = false;
    /// The drive was almost full, which ended the recording. No recorded frame is missing.
    bool driveFull = false;
};

/// Space that is set aside to finish a recording if the drive gets full: for the frames that the encoder still holds (one for each
/// of its few threads, and the current one) and for the index. Even 4K frames that hardly compress fit.
constexpr qint64 RECORDING_RESERVE = qint64{64} << 20;
/// A running recording ends if less than this is free. Otherwise, the drive would get full for other programs too. The reserve
/// counts as free space, because it is deleted at the end.
constexpr qint64 LEAST_FREE_SPACE = qint64{150} << 20;
/// No recording starts if less than this is free, so each one can have at least 50 MB.
constexpr qint64 LEAST_SPACE_TO_START = qint64{200} << 20;
/// Below this, the window says that a recording can only be short. It can still start: a school account may never have more.
constexpr qint64 VERY_LITTLE_SPACE = qint64{300} << 20;

/// Frame-interval statistics for the times of written frames, in order: the median interval, the
/// longest one, and how many exceed 1.5 times the median. All zero with fewer than two frames.
struct CaptureIntervals
{
    qint64 gaps = 0;
    std::chrono::microseconds median{0};
    std::chrono::microseconds longest{0};
};
[[nodiscard]] CaptureIntervals captureIntervals(const std::vector<std::chrono::microseconds>& times);

/// Converts camera frames for preview and records them on one worker thread, so neither costs the GUI
/// thread anything. Frames enter through frameSink(), from any thread (Qt 6.8's backends deliver them
/// on the GUI thread; the sink only queues them). While previewing, only the newest
/// frame waits; while recording, a short queue absorbs bursts and a full queue drops (and counts) the
/// arriving frame. Signals are delivered on the owner's thread. Destruction finishes a recording: it writes
/// the frames that already wait and the end of the movie, without a time limit, and then joins the worker.
class CapturePipeline final : public QObject
{
    Q_OBJECT

  public:
    using FrameSink = std::function<void(const QVideoFrame&)>;

    CapturePipeline();
    ~CapturePipeline() override;
    CapturePipeline(const CapturePipeline&) = delete;
    CapturePipeline& operator=(const CapturePipeline&) = delete;

    /// A thread-safe entry for frames. Copies may outlive the pipeline; they then ignore frames.
    [[nodiscard]] FrameSink frameSink() const;
    /// The largest preview image to produce (default 960 × 540).
    void setPreviewBound(QSize bound);
    /// Allows the next preview image; call after showing the previous one.
    void acknowledgePreview();
    /// Records frames that arrive from now on into a new movie in folder, timing each by timeField (falling back to startTime when
    /// that field is unset). False while a recording is active. The worker writes down what happens to the recording itself,
    /// because a window that is being destroyed hears nothing any more. Nobody else may use the folder until the final signal.
    bool startRecording(std::shared_ptr<CaptureFolder> folder, FrameTimeField timeField = FrameTimeField::StartTime);
    /// How to ask for the free space of the drive with a folder, or -1 (RecordingBases). The worker asks about once a second during a
    /// recording. Without it, only a failed write ends the recording. Only before startRecording().
    void setFreeSpace(std::function<qint64(const QString&)> freeSpace);
    /// For tests: writes to the movie instead of the system (CaptureOutput). Only before startRecording().
    void setWrite(std::function<std::int64_t(QFile&, const char*, std::int64_t)> write);
    /// For tests: called on the worker before each frame of a recording, with the number of frames so far. What it throws counts as
    /// an error while writing. Only before startRecording().
    void setBeforeFrame(std::function<void(qint64)> hook);
    /// Writes the frames that arrived before this call, then finishes the movie: recordingFinished or
    /// recordingFailed follows.
    void stopRecording();
    /// Only after the student confirmed Discard: ends the recording without finishing the movie, and deletes it. recordingCancelled
    /// follows.
    void cancelRecording();
    /// True from startRecording() until the recording's final signal.
    [[nodiscard]] bool isRecording() const;

  Q_SIGNALS:
    void previewReady(const QImage& image);
    /// Frames written so far, frames dropped, and the time from the first to the latest written frame (µs).
    void progress(qint64 frames, qint64 dropped, qint64 duration);
    void recordingFinished(const motrack::CaptureResult& result);
    void recordingFailed(const QString& message);
    void recordingCancelled();
    /// The camera delivered a frame the pipeline cannot read; it is reported once per format change.
    void frameRejected(const QString& message);

  private:
    struct Shared;
    static void run(CapturePipeline* owner, Shared& shared);
    // Emitted by the worker; queued connections re-emit them as the public signals on the owner's thread.
    Q_SIGNAL void previewQueued(const QImage& image);
    Q_SIGNAL void progressQueued(qint64 frames, qint64 dropped, qint64 duration);
    Q_SIGNAL void finishedQueued(const motrack::CaptureResult& result);
    Q_SIGNAL void failedQueued(const QString& message);
    Q_SIGNAL void cancelledQueued();
    Q_SIGNAL void rejectedQueued(const QString& message);
    std::shared_ptr<Shared> m_Shared;
    std::thread m_Worker;
    bool m_Recording = false;
};

/// The folders automatic saving tries, in order: MoTrack in the user's Movies folder, then MoTrack in
/// Documents (for systems without a Movies location).
[[nodiscard]] QStringList defaultCaptureFolders();
/// The first of folders that exists or can be created, or empty when none can.
[[nodiscard]] QString prepareCaptureFolder(const QStringList& folders);
/// "Capture yyyy-MM-dd HH-mm-ss.mov" for time, with " (2)", " (3)" … added for the nth candidate.
[[nodiscard]] QString captureFileName(const QDateTime& time, int candidate = 1);

} // namespace motrack
