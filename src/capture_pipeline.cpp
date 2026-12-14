#include "capture_pipeline.hpp"

#include "capture_encoder.hpp"
#include "capture_folder.hpp"
#include "video_reader.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QVideoFrame>
#include <QVideoFrameFormat>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <variant>

namespace motrack
{
namespace
{

using namespace std::chrono;

// Frames waiting for the worker while recording: about a quarter second at 30 Hz.
constexpr std::size_t RECORDING_QUEUE = 8;

// Messages users see; explicit contexts, because lupdate does not resolve this file's classes.
VideoError frameError(const char* text)
{
    return VideoError{QCoreApplication::translate("motrack::CapturePipeline", text).toStdString()};
}

std::optional<CapturePixelFormat> capturePixelFormat(QVideoFrameFormat::PixelFormat format)
{
    switch (format)
    {
    case QVideoFrameFormat::Format_ARGB8888:
    case QVideoFrameFormat::Format_ARGB8888_Premultiplied:
        return CapturePixelFormat::Argb;
    case QVideoFrameFormat::Format_XRGB8888:
        return CapturePixelFormat::Xrgb;
    case QVideoFrameFormat::Format_BGRA8888:
    case QVideoFrameFormat::Format_BGRA8888_Premultiplied:
        return CapturePixelFormat::Bgra;
    case QVideoFrameFormat::Format_BGRX8888:
        return CapturePixelFormat::Bgrx;
    case QVideoFrameFormat::Format_ABGR8888:
        return CapturePixelFormat::Abgr;
    case QVideoFrameFormat::Format_XBGR8888:
        return CapturePixelFormat::Xbgr;
    case QVideoFrameFormat::Format_RGBA8888:
        return CapturePixelFormat::Rgba;
    case QVideoFrameFormat::Format_RGBX8888:
        return CapturePixelFormat::Rgbx;
    case QVideoFrameFormat::Format_YUV420P:
        return CapturePixelFormat::Yuv420p;
    case QVideoFrameFormat::Format_YV12:
        return CapturePixelFormat::Yv12;
    case QVideoFrameFormat::Format_YUV422P:
        return CapturePixelFormat::Yuv422p;
    case QVideoFrameFormat::Format_NV12:
        return CapturePixelFormat::Nv12;
    case QVideoFrameFormat::Format_NV21:
        return CapturePixelFormat::Nv21;
    case QVideoFrameFormat::Format_YUYV:
        return CapturePixelFormat::Yuyv;
    case QVideoFrameFormat::Format_UYVY:
        return CapturePixelFormat::Uyvy;
    case QVideoFrameFormat::Format_Y8:
        return CapturePixelFormat::Gray8;
    default:
        return std::nullopt;
    }
}

// A mapped camera frame. Compressed (Motion JPEG) camera frames are decoded into an image first.
class MappedFrame
{
  public:
    explicit MappedFrame(QVideoFrame source) : m_Frame(std::move(source))
    {
        if (!m_Frame.isValid() || !m_Frame.map(QVideoFrame::ReadOnly))
            throw frameError(QT_TRANSLATE_NOOP("motrack::CapturePipeline", "Could not read a camera frame."));
        const auto format = m_Frame.surfaceFormat();
        if (format.pixelFormat() == QVideoFrameFormat::Format_Jpeg)
        {
            m_Decoded = QImage::fromData(m_Frame.bits(0), m_Frame.mappedBytes(0));
            if (m_Decoded.isNull())
                throw frameError(QT_TRANSLATE_NOOP("motrack::CapturePipeline", "Could not decode a Motion JPEG camera frame."));
            m_Image = captureImageFromQImage(m_Decoded);
            if (m_Image.width == 0)
            {
                m_Decoded = m_Decoded.convertToFormat(QImage::Format_RGB32);
                m_Image = captureImageFromQImage(m_Decoded);
            }
            return;
        }
        const auto pixels = capturePixelFormat(format.pixelFormat());
        if (!pixels)
            throw VideoError(QVideoFrameFormat::pixelFormatToString(format.pixelFormat()).toStdString());
        m_Image = {.width = m_Frame.width(),
                   .height = m_Frame.height(),
                   .format = *pixels,
                   .fullRange = format.colorRange() == QVideoFrameFormat::ColorRange_Full,
                   .bt709 = format.colorSpace() == QVideoFrameFormat::ColorSpace_BT709};
        for (int plane = 0; plane < std::min(m_Frame.planeCount(), 3); ++plane)
        {
            m_Image.planes.at(static_cast<std::size_t>(plane)) = m_Frame.bits(plane);
            m_Image.strides.at(static_cast<std::size_t>(plane)) = m_Frame.bytesPerLine(plane);
        }
    }
    ~MappedFrame()
    {
        if (m_Frame.isMapped())
            m_Frame.unmap();
    }
    MappedFrame(const MappedFrame&) = delete;
    MappedFrame& operator=(const MappedFrame&) = delete;

    [[nodiscard]] const CaptureImage& image() const
    {
        return m_Image;
    }

  private:
    QVideoFrame m_Frame;
    QImage m_Decoded;
    CaptureImage m_Image;
};

} // namespace

CaptureIntervals captureIntervals(const std::vector<microseconds>& times)
{
    if (times.size() < 2)
        return {};
    std::vector<microseconds> intervals;
    intervals.reserve(times.size() - 1);
    for (std::size_t frame = 1; frame < times.size(); ++frame)
        intervals.push_back(times[frame] - times[frame - 1]);
    auto sorted = intervals;
    std::ranges::sort(sorted);
    const auto middle = sorted.size() / 2;
    const auto median = sorted.size() % 2 == 1 ? sorted[middle] : (sorted[middle - 1] + sorted[middle]) / 2;
    // A gap is an interval longer than 1.5 times the median: 3 * interval > 2 * median, in integers.
    const auto gaps =
        std::ranges::count_if(intervals, [median](microseconds interval) { return 2 * interval.count() > 3 * median.count(); });
    return {.gaps = static_cast<qint64>(gaps), .median = median, .longest = sorted.back()};
}

struct CapturePipeline::Shared
{
    struct Frame
    {
        QVideoFrame frame;
        microseconds arrival;
        qint64 droppedBefore = 0; ///< How many frames of the recording were dropped before this one arrived.
    };
    enum class Command : std::uint8_t
    {
        Start,
        Stop,
        Cancel,
    };
    using Item = std::variant<Frame, Command>;

    // Owner thread and frame sources, under mutex.
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Item> queue;
    std::size_t queuedFrames = 0;
    std::shared_ptr<CaptureFolder> folder;
    FrameTimeField timeField = FrameTimeField::StartTime;
    std::function<qint64(const QString&)> freeSpace;
    std::function<std::int64_t(QFile&, const char*, std::int64_t)> write;
    std::function<void(qint64)> beforeFrame; // Set before the recording starts, and then only read.
    QSize previewBound{960, 540};
    qint64 dropped = 0;
    bool recording = false;
    bool accepting = true;
    bool quit = false;
    std::atomic_bool previewPending{false};

    void removeTrailingFrames()
    {
        while (!queue.empty() && std::holds_alternative<Frame>(queue.back()))
        {
            queue.pop_back();
            --queuedFrames;
        }
    }
};

namespace
{

// The worker's recording; only the worker thread touches it.
struct Recording
{
    std::shared_ptr<CaptureFolder> folder; // Destroyed after the encoder has closed its file.
    std::unique_ptr<CaptureEncoder> encoder;
    QString path;
    FrameTimeField timeField = FrameTimeField::StartTime;
    qint64 reserved = 0; // Bytes that are set aside to finish the recording.
    std::optional<CaptureClock> clock;
    std::optional<QSize> size;
    std::vector<microseconds> times;
    qint64 skipped = 0;
    steady_clock::time_point spaceChecked = steady_clock::now();
};

/// Before the end of the movie is written. From then on, it can be a finished recording.
void noteFinishing(const Recording& recording)
{
    // An old "recording" would say that it was never finished, and let MoTrack delete it later if it cannot be opened.
    if (!recording.folder->writeState({.phase = RecordingPhase::Finishing}))
        static_cast<void>(recording.folder->forgetState());
}

/// After the movie was closed.
void noteFinished(const Recording& recording, const CaptureSummary& summary)
{
    if (!recording.folder->syncClip())
        return; // "Finishing" stays. It is offered in the same way.
    const auto size = recording.size.value_or(QSize());
    static_cast<void>(recording.folder->writeState({.phase = RecordingPhase::Finished,
                                                    .ended = QDateTime::currentMSecsSinceEpoch(),
                                                    .frames = summary.frames,
                                                    .durationUs = summary.duration.count(),
                                                    .width = size.width(),
                                                    .height = size.height(),
                                                    .size = QFileInfo(recording.path).size()}));
}

/// A recording without a single frame. Its file is empty, so nothing is lost.
void removeEmpty(const Recording& recording)
{
    if (QFileInfo(recording.path).size() == 0)
        static_cast<void>(recording.folder->remove({.phase = RecordingPhase::Removing}));
}

} // namespace

CapturePipeline::CapturePipeline() : m_Shared(std::make_shared<Shared>())
{
    // The worker emits the private signals; queued connections deliver them on this owner's thread. The
    // destructor joins the worker before the QObject part ends, which also discards undelivered ones.
    connect(this, &CapturePipeline::previewQueued, this, &CapturePipeline::previewReady, Qt::QueuedConnection);
    connect(this, &CapturePipeline::progressQueued, this, &CapturePipeline::progress, Qt::QueuedConnection);
    connect(this, &CapturePipeline::rejectedQueued, this, &CapturePipeline::frameRejected, Qt::QueuedConnection);
    connect(
        this,
        &CapturePipeline::finishedQueued,
        this,
        [this](const CaptureResult& result)
        {
            m_Recording = false;
            Q_EMIT recordingFinished(result);
        },
        Qt::QueuedConnection);
    connect(
        this,
        &CapturePipeline::failedQueued,
        this,
        [this](const QString& message)
        {
            m_Recording = false;
            Q_EMIT recordingFailed(message);
        },
        Qt::QueuedConnection);
    connect(
        this,
        &CapturePipeline::cancelledQueued,
        this,
        [this]
        {
            m_Recording = false;
            Q_EMIT recordingCancelled();
        },
        Qt::QueuedConnection);
    // The worker borrows the shared state and this owner; the destructor joins it before either ends.
    m_Worker = std::thread(&CapturePipeline::run, this, std::ref(*m_Shared));
}

void CapturePipeline::run(CapturePipeline* owner, Shared& shared)
{
    CaptureConverter converter;
    std::optional<Recording> recording;
    QString rejected;
    const auto endRecording = [&]
    {
        const std::scoped_lock lock(shared.mutex);
        shared.recording = false;
    };
    const auto fail = [&](const QString& message)
    {
        if (recording)
        {
            recording->encoder.reset(); // Closes the file.
            recording->folder->releaseReserve();
            // This is no crash: its owner has ended, and the student decides about the frames.
            if (!recording->times.empty())
                static_cast<void>(recording->folder->writeState({.phase = RecordingPhase::Finished,
                                                                 .ended = QDateTime::currentMSecsSinceEpoch(),
                                                                 .size = QFileInfo(recording->path).size()}));
        }
        recording.reset(); // Before the owner hears of the failure.
        endRecording();
        Q_EMIT owner->failedQueued(message);
    };
    const auto finish = [&](qint64 queueDropped, bool sizeChanged, bool driveFull = false)
    {
        if (!recording->encoder || recording->times.empty())
        {
            recording->encoder.reset();
            removeEmpty(*recording);
            fail(QCoreApplication::translate("motrack::CapturePipeline", "No frames were recorded."));
            return;
        }
        try
        {
            noteFinishing(*recording);
            const auto summary = recording->encoder->finish();
            recording->folder->releaseReserve();
            noteFinished(*recording, summary);
            const auto intervals = captureIntervals(recording->times);
            const CaptureResult result{.path = recording->path,
                                       .frames = summary.frames,
                                       .dropped = queueDropped + recording->skipped,
                                       .duration = summary.duration,
                                       .clock = recording->clock.value_or(CaptureClock::Camera),
                                       .gaps = intervals.gaps,
                                       .medianInterval = intervals.median,
                                       .longestInterval = intervals.longest,
                                       .sizeChanged = sizeChanged,
                                       .driveFull = driveFull};
            recording.reset();
            endRecording();
            Q_EMIT owner->finishedQueued(result);
        }
        catch (const std::exception& error)
        {
            fail(QString::fromUtf8(error.what()));
        }
    };
    const auto reject = [&](const QString& message)
    {
        if (recording)
            ++recording->skipped;
        if (message != rejected)
        {
            rejected = message;
            Q_EMIT owner->rejectedQueued(message);
        }
    };
    for (;;)
    {
        Shared::Item item;
        QSize bound;
        qint64 queueDropped = 0;
        {
            std::unique_lock lock(shared.mutex);
            shared.wake.wait(lock, [&] { return shared.quit || !shared.queue.empty(); });
            if (shared.queue.empty()) // So it has to quit.
            {
                const auto dropped = shared.dropped;
                lock.unlock();
                if (recording)
                    finish(dropped, false);
                return;
            }
            item = std::move(shared.queue.front());
            shared.queue.pop_front();
            if (std::holds_alternative<Shared::Frame>(item))
                --shared.queuedFrames;
            else if (std::get<Shared::Command>(item) == Shared::Command::Start)
            {
                recording.emplace();
                recording->folder = std::move(shared.folder);
                recording->path = recording->folder->clipPath();
                recording->timeField = shared.timeField;
            }
            bound = shared.previewBound;
            queueDropped = shared.dropped;
        }
        if (const auto* command = std::get_if<Shared::Command>(&item))
        {
            if (*command == Shared::Command::Start && recording)
            {
                static_cast<void>(recording->folder->writeState({.phase = RecordingPhase::Recording}));
                const auto reserve = recording->folder->makeReserve(RECORDING_RESERVE);
                recording->reserved = reserve == CaptureFolder::Reserve::Made ? RECORDING_RESERVE : 0;
                if (reserve == CaptureFolder::Reserve::Full)
                {
                    removeEmpty(*recording);
                    fail(QCoreApplication::translate("motrack::CapturePipeline", "The drive is full."));
                    continue;
                }
                try
                {
                    recording->encoder = std::make_unique<CaptureEncoder>(
                        recording->path,
                        CaptureOutput{.makeRoom = [folder = recording->folder.get()] { return folder->releaseReserve(); },
                                      .write = shared.write});
                }
                catch (const std::exception& error)
                {
                    removeEmpty(*recording);
                    fail(QString::fromUtf8(error.what()));
                }
            }
            else if (recording && *command == Shared::Command::Cancel)
            {
                recording->encoder.reset();
                static_cast<void>(recording->folder->remove({.phase = RecordingPhase::Discarded}));
                recording.reset();
                Q_EMIT owner->cancelledQueued();
            }
            else if (recording && *command == Shared::Command::Stop)
                finish(queueDropped, false);
            continue;
        }
        const auto& frame = std::get<Shared::Frame>(item);
        std::optional<MappedFrame> mapped;
        try
        {
            mapped.emplace(frame.frame);
            if (!shared.previewPending.exchange(true))
            {
                Q_EMIT owner->previewQueued(converter.toImage(mapped->image(), bound));
            }
        }
        catch (const VideoError& error)
        {
            shared.previewPending = false;
            reject(QString::fromUtf8(error.what()));
            continue;
        }
        rejected.clear();
        if (!recording || !recording->encoder)
            continue;
        // A new frame size would distort the recorded geometry and any calibration: end the clip there.
        const QSize size(mapped->image().width, mapped->image().height);
        if (recording->size && *recording->size != size)
        {
            finish(frame.droppedBefore, true); // Later ones are no gap in the clip.
            continue;
        }
        const auto end = frame.frame.endTime();
        const auto start = recording->timeField == FrameTimeField::EndTime && end >= 0 ? end : frame.frame.startTime();
        if (!recording->clock)
            recording->clock = start >= 0 ? CaptureClock::Camera : CaptureClock::Arrival;
        const bool camera = *recording->clock == CaptureClock::Camera;
        const auto time = camera ? microseconds{start} : frame.arrival;
        try
        {
            if (shared.beforeFrame)
                shared.beforeFrame(static_cast<qint64>(recording->times.size()));
            // A frame without the recording's clock, or one that repeats a time, cannot be placed; skip it.
            if ((camera && start < 0) || !recording->encoder->write(mapped->image(), time))
                ++recording->skipped;
            else
            {
                recording->size = size;
                recording->times.push_back(time);
            }
        }
        catch (const std::exception& error)
        {
            fail(QString::fromUtf8(error.what())); // A full disk, for example.
            continue;
        }
        const auto frames = static_cast<qint64>(recording->times.size());
        const auto dropped = queueDropped + recording->skipped;
        const auto elapsed = frames > 0 ? (recording->times.back() - recording->times.front()).count() : 0;
        Q_EMIT owner->progressQueued(frames, dropped, elapsed);
        if (recording->encoder->madeRoom())
        {
            finish(frame.droppedBefore, false, true);
            continue;
        }
        if (const auto now = steady_clock::now(); shared.freeSpace && now - recording->spaceChecked >= std::chrono::seconds(1))
        {
            recording->spaceChecked = now;
            const auto free = shared.freeSpace(recording->path.section(u'/', 0, -2));
            if (free >= 0 && free + recording->reserved < LEAST_FREE_SPACE)
                finish(frame.droppedBefore, false, true);
        }
    }
}

CapturePipeline::~CapturePipeline()
{
    {
        const std::scoped_lock lock(m_Shared->mutex);
        m_Shared->accepting = false;
        m_Shared->quit = true;
        m_Shared->previewPending = true; // Nobody will see another preview image.
    }
    m_Shared->wake.notify_all();
    m_Worker.join();
}

CapturePipeline::FrameSink CapturePipeline::frameSink() const
{
    return [shared = m_Shared](const QVideoFrame& frame)
    {
        const auto arrival = duration_cast<microseconds>(steady_clock::now().time_since_epoch());
        {
            const std::scoped_lock lock(shared->mutex);
            if (!shared->accepting)
                return;
            if (!shared->recording)
                shared->removeTrailingFrames(); // Preview needs only the newest frame.
            else if (shared->queuedFrames >= RECORDING_QUEUE)
            {
                ++shared->dropped;
                return;
            }
            shared->queue.emplace_back(Shared::Frame{.frame = frame, .arrival = arrival, .droppedBefore = shared->dropped});
            ++shared->queuedFrames;
        }
        shared->wake.notify_one();
    };
}

void CapturePipeline::setPreviewBound(QSize bound)
{
    const std::scoped_lock lock(m_Shared->mutex);
    m_Shared->previewBound = bound;
}

void CapturePipeline::acknowledgePreview()
{
    m_Shared->previewPending = false;
}

bool CapturePipeline::startRecording(std::shared_ptr<CaptureFolder> folder, FrameTimeField timeField)
{
    if (m_Recording)
        return false;
    {
        const std::scoped_lock lock(m_Shared->mutex);
        m_Shared->removeTrailingFrames(); // Only frames that arrive after the request are recorded.
        m_Shared->queue.emplace_back(Shared::Command::Start);
        m_Shared->folder = std::move(folder);
        m_Shared->timeField = timeField;
        m_Shared->dropped = 0;
        m_Shared->recording = true;
    }
    m_Shared->wake.notify_one();
    m_Recording = true;
    return true;
}

void CapturePipeline::setFreeSpace(std::function<qint64(const QString&)> freeSpace)
{
    const std::scoped_lock lock(m_Shared->mutex);
    m_Shared->freeSpace = std::move(freeSpace);
}

void CapturePipeline::setWrite(std::function<std::int64_t(QFile&, const char*, std::int64_t)> write)
{
    const std::scoped_lock lock(m_Shared->mutex);
    m_Shared->write = std::move(write);
}

void CapturePipeline::setBeforeFrame(std::function<void(qint64)> hook)
{
    const std::scoped_lock lock(m_Shared->mutex);
    m_Shared->beforeFrame = std::move(hook);
}

void CapturePipeline::stopRecording()
{
    if (!m_Recording)
        return;
    {
        const std::scoped_lock lock(m_Shared->mutex);
        m_Shared->queue.emplace_back(Shared::Command::Stop);
        m_Shared->recording = false;
    }
    m_Shared->wake.notify_one();
}

void CapturePipeline::cancelRecording()
{
    if (!m_Recording)
        return;
    {
        const std::scoped_lock lock(m_Shared->mutex);
        std::erase_if(m_Shared->queue, [](const Shared::Item& item) { return std::holds_alternative<Shared::Frame>(item); });
        m_Shared->queuedFrames = 0;
        m_Shared->queue.emplace_back(Shared::Command::Cancel);
        m_Shared->recording = false;
    }
    m_Shared->wake.notify_one();
}

bool CapturePipeline::isRecording() const
{
    return m_Recording;
}

QStringList defaultCaptureFolders()
{
    QStringList folders;
    for (const auto location : {QStandardPaths::MoviesLocation, QStandardPaths::DocumentsLocation})
        if (const auto base = QStandardPaths::writableLocation(location); !base.isEmpty())
            folders << QDir(base).filePath(QStringLiteral("MoTrack"));
    return folders;
}

QString prepareCaptureFolder(const QStringList& folders)
{
    for (const auto& folder : folders)
        if (!folder.isEmpty() && QDir().mkpath(folder) && QFileInfo(folder).isDir())
            return QDir(folder).absolutePath();
    return {};
}

QString captureFileName(const QDateTime& time, int candidate)
{
    const auto stamp = time.toString(QStringLiteral("yyyy-MM-dd HH-mm-ss"));
    return candidate <= 1 ? QStringLiteral("Capture %1.mov").arg(stamp) : QStringLiteral("Capture %1 (%2).mov").arg(stamp).arg(candidate);
}

} // namespace motrack
