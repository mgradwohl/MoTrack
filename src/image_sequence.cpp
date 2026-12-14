#include "image_sequence.hpp"

#include "measurements.hpp"

#include <QFileInfo>
#include <QImageReader>

#include <algorithm>
#include <iterator>
#include <limits>
#include <utility>

namespace motrack
{

namespace
{

/// Whether a clip with this one reference is a movie.
bool isImageName(const QString& name)
{
    return QImageReader::supportedImageFormats().contains(QFileInfo(name).suffix().toLatin1().toLower());
}

void toStart(StoredMedia& picture)
{
    picture.retry();
    picture.seek(0); // It may have been read before.
}

/// Without an answer, because a save has closed the file, it counts as a picture. Reading it then says why.
bool canRead(StoredMedia& picture)
{
    toStart(picture);
    return QImageReader(&picture).canRead() || picture.failure() == MediaFailure::Paused;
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

StoredPictures openStoredPictures(const StoredDocumentMedia& stored, const QUuid& document, const std::atomic_bool* cancelled)
{
    auto opened = openStoredMedia(stored, document, cancelled);
    StoredPictures result{.state = opened.state, .pictures = {}, .damage = std::move(opened.damage)};
    result.pictures.reserve(opened.media.size());
    std::ranges::move(opened.media, std::back_inserter(result.pictures));
    return result;
}

std::optional<ImageSequence> ImageSequence::open(const model::ClipTimeline& clip, std::vector<std::shared_ptr<StoredMedia>> pictures)
{
    auto sequence = withSteps(clip, pictures.size());
    if (!sequence)
    {
        return std::nullopt;
    }
    static const std::atomic_bool neverWait{true};
    for (const auto& picture : pictures)
    {
        picture->setCancelled(&neverWait);
    }
    if (pictures.size() == 1 && !isImageName(pictures.front()->name()) && !canRead(*pictures.front()))
    {
        return std::nullopt;
    }
    sequence->m_Stored = std::move(pictures);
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
        toStart(picture);
        auto image = QImageReader(&picture).read();
        // Qt can return a picture although a read failed, with a part of it missing.
        const auto failure = picture.failure();
        return ImageFrame{.number = number,
                          .image = failure == MediaFailure::None ? std::move(image) : QImage(),
                          .failure = failure,
                          .damage = *picture.damage()};
    }
    const auto& path = m_Paths.at(number);
    return ImageFrame{.number = number, .image = path.isEmpty() ? QImage() : QImageReader(path).read()};
}

} // namespace motrack
