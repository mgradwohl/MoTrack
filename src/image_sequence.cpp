#include "image_sequence.hpp"

#include "measurements.hpp"
#include "stored_media.hpp"

#include <QFileInfo>
#include <QImageReader>

#include <algorithm>
#include <limits>
#include <utility>

namespace motrack
{

namespace
{

/// The format to give to Qt, or nothing if the content shows it. For a file, Qt also looks at the name in this case.
QByteArray storedImageFormat(StoredMedia& picture)
{
    picture.seek(0);
    const bool shown = QImageReader(&picture).canRead();
    picture.seek(0);
    return shown ? QByteArray() : QFileInfo(picture.name()).suffix().toLatin1().toLower();
}

/// Whether a clip with this one reference is a movie.
bool isImageName(const QString& name)
{
    return QImageReader::supportedImageFormats().contains(QFileInfo(name).suffix().toLatin1().toLower());
}

} // namespace

std::optional<ImageSequence> ImageSequence::withSteps(const model::ClipTimeline& clip, std::size_t count)
{
    if (clip.firstFrame < 0 || clip.stepSize < 1 || count > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        std::cmp_greater_equal(clip.firstFrame, count) || clip.stepCount.value_or(1) <= 0)
    {
        return std::nullopt;
    }
    ImageSequence sequence;
    sequence.m_FirstFrame = clip.firstFrame;
    sequence.m_StepSize = clip.stepSize;
    const int available = 1 + (static_cast<int>(count) - 1 - clip.firstFrame) / clip.stepSize;
    sequence.m_StepCount = std::min(available, clip.stepCount.value_or(available));
    return sequence;
}

std::optional<ImageSequence> ImageSequence::open(const QString& projectPath,
                                                 const model::ClipTimeline& clip,
                                                 std::span<const std::string> references,
                                                 const QHash<QString, QString>& mediaLocations)
{
    auto sequence = withSteps(clip, references.size());
    if (!sequence)
    {
        return std::nullopt;
    }
    const auto mediaPath = [&](const std::string& reference)
    {
        const auto retained = mediaLocations.constFind(QString::fromStdString(reference));
        return retained == mediaLocations.cend() ? resolveLocalMediaPath(projectPath, reference) : retained.value();
    };
    if (references.size() == 1 && !isImageName(QString::fromStdString(references.front())) &&
        !QImageReader(mediaPath(references.front())).canRead())
    {
        return std::nullopt;
    }
    for (const auto& reference : references)
    {
        sequence->m_Paths.append(mediaPath(reference));
    }
    return sequence;
}

std::optional<ImageSequence> ImageSequence::open(const model::ClipTimeline& clip, std::vector<std::unique_ptr<StoredMedia>> pictures)
{
    auto sequence = withSteps(clip, pictures.size());
    if (!sequence)
    {
        return std::nullopt;
    }
    if (pictures.size() == 1 && !isImageName(pictures.front()->name()) && !QImageReader(pictures.front().get()).canRead())
    {
        return std::nullopt;
    }
    for (auto& picture : pictures)
    {
        sequence->m_Stored.push_back(std::move(picture));
    }
    return sequence;
}

std::optional<ImageSequence>
ImageSequence::open(const QString& projectPath, const Clip& clip, const QHash<QString, QString>& mediaLocations)
{
    return open(projectPath, clipTimeline(clip), clip.mediaReferences, mediaLocations);
}

int ImageSequence::stepCount() const
{
    return m_StepCount;
}

std::optional<ImageFrame> ImageSequence::readStep(int step) const
{
    if (step < 0 || step >= m_StepCount)
    {
        return std::nullopt;
    }
    const auto number = m_FirstFrame + step * m_StepSize;
    if (!m_Stored.empty())
    {
        auto& picture = *m_Stored.at(static_cast<std::size_t>(number));
        const auto format = storedImageFormat(picture);
        auto image = QImageReader(&picture, format).read();
        // Qt can return a picture although a read failed, with a part of it missing.
        const auto failure = picture.failure();
        return ImageFrame{.number = number, .image = failure == MediaFailure::None ? std::move(image) : QImage(), .failure = failure};
    }
    const auto& path = m_Paths.at(number);
    return ImageFrame{.number = number, .image = path.isEmpty() ? QImage() : QImageReader(path).read()};
}

} // namespace motrack
