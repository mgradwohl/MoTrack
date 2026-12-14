#include "movie_worker.hpp"

#include <algorithm>
#include <utility>

namespace motrack
{
namespace
{

bool cancelled(const MovieFrameRequest& request)
{
    return !request.token.cancelled || request.token.cancelled->load();
}

/// Whether a request names media that can be opened. A movie has one reference.
bool hasMedia(const MovieFrameRequest& request)
{
    return request.stored ? request.stored->references.size() == 1 : !request.path.isEmpty();
}

/// Whether both are the same bytes with the same name. A damaged record proves nothing, and media that was left out has no bytes.
bool sameMedia(const MovieFrameRequest& request, const std::shared_ptr<const StoredDocumentMedia>& stored, const QString& path)
{
    if (!request.stored || !stored)
    {
        return !request.stored && !stored && request.path == path;
    }
    const auto& first = request.stored->references.front().media;
    const auto& second = stored->references.front().media;
    return request.stored == stored ||
           (first.name == second.name && first.record.missing == second.record.missing && first.record.size == second.record.size &&
            first.record.digest == second.record.digest && !first.record.digest.isEmpty() && first.record.damage != MediaDamage::Record &&
            second.record.damage != MediaDamage::Record);
}

MediaFailure failureOf(const OpenedStoredMedia& opened)
{
    return opened.state == StoredMediaState::Damaged   ? MediaFailure::Damaged
           : opened.state == StoredMediaState::Changed ? MediaFailure::Changed
                                                       : MediaFailure::Unreadable;
}

} // namespace

MovieWorker::MovieWorker(qsizetype cacheBytes, OpenReader openReader)
    : m_OpenReader(std::move(openReader)), m_Cache(std::clamp(cacheBytes, qsizetype{0}, qsizetype{32} * 1024 * 1024))
{}

void MovieWorker::closeReader(Decoder& decoder)
{
    decoder.reader.reset();
    decoder.device = nullptr;
    decoder.nextFrame = 0;
    decoder.sought = false;
}

void MovieWorker::noteDamage(const Decoder& decoder)
{
    if (!m_Damage && decoder.damage)
    {
        m_Damage = *decoder.damage;
    }
}

void MovieWorker::openStoredReader(Decoder& decoder, const MovieFrameRequest& request)
{
    auto opened = [&request]
    {
        try
        {
            return openStoredMedia(*request.stored, request.token.document, request.token.cancelled.get());
        }
        catch (const ProjectError& error)
        {
            throw VideoError(error.what()); // It was cancelled.
        }
    }();
    if (opened.media.empty())
    {
        m_Damage = m_Damage ? m_Damage : opened.damage;
        throw VideoReadError("The project file with the video could not be read.", failureOf(opened));
    }
    auto& media = opened.media.front();
    media->setCancelled(request.token.cancelled.get());
    decoder.damage = media->damage();
    auto* const device = media.get();
    decoder.reader = std::make_unique<VideoReader>(std::move(media), request.orientation);
    decoder.device = device;
}

void MovieWorker::openReader(Decoder& decoder, const MovieFrameRequest& request)
{
    noteDamage(decoder);
    closeReader(decoder);
    decoder.damage.reset();
    if (request.stored)
    {
        openStoredReader(decoder, request);
        return;
    }
    decoder.reader =
        m_OpenReader ? m_OpenReader(request.path, request.orientation) : std::make_unique<VideoReader>(request.path, request.orientation);
}

void MovieWorker::clearCache(QUuid document)
{
    for (const auto& key : m_Cache.keys())
        if (key.document == document)
            m_Cache.remove(key);
}

void MovieWorker::clear(QUuid document)
{
    clearCache(document);
    std::erase_if(m_Decoders, [document](const auto& decoder) { return decoder.document == document; });
}

void MovieWorker::clearAll()
{
    m_Cache.clear();
    m_Decoders.clear();
}

qsizetype MovieWorker::cacheBytes() const
{
    return m_Cache.totalCost();
}

std::size_t MovieWorker::decoderCount() const
{
    return static_cast<std::size_t>(std::ranges::count_if(m_Decoders, [](const auto& decoder) { return decoder.reader != nullptr; }));
}

MovieWorker::Decoder& MovieWorker::decoder(const MovieFrameRequest& request)
{
    auto found = std::ranges::find(m_Decoders, request.token.document, &Decoder::document);
    if (found != m_Decoders.end())
    {
        if (found->media == request.media && sameMedia(request, found->stored, found->path) && found->orientation == request.orientation &&
            found->archive == request.archive)
        {
            if (found->stored != request.stored)
            {
                found->stored = request.stored;
                // Normally, the save has moved the reader already. Otherwise it would keep the old file open.
                if (found->device && !found->device->isIn(request.stored->projectFile, request.stored->saveId))
                    closeReader(*found);
            }
            m_Decoders.splice(m_Decoders.begin(), m_Decoders, found);
            return m_Decoders.front();
        }
        clear(request.token.document);
    }
    constexpr std::size_t MAX_DECODERS = 2;
    if (m_Decoders.size() == MAX_DECODERS)
        clear(m_Decoders.back().document);
    m_Decoders.push_front({.document = request.token.document,
                           .media = request.media,
                           .path = request.path,
                           .orientation = request.orientation,
                           .archive = request.archive,
                           .stored = request.stored,
                           .reader = {},
                           .damage = {},
                           .nextFrame = 0});
    return m_Decoders.front();
}

MovieFrameResult MovieWorker::readFrame(MovieFrameRequest request)
{
    QImage image;
    auto failure = MediaFailure::None;
    m_Damage.reset();
    if (!cancelled(request) && request.token.kind == WorkspaceJob::Frame && !request.token.document.isNull() && !request.media.isNull() &&
        request.frame >= 0 && hasMedia(request))
    {
        auto& current = decoder(request); // Validate path/orientation/source identity before considering a cached frame.
        const FrameKey key{.document = request.token.document,
                           .media = request.media,
                           .frame = request.frame,
                           .hasTimestamp = request.timestamp.has_value(),
                           .timestamp = request.timestamp ? request.timestamp->count() : 0};
        if (const auto* cached = m_Cache.object(key))
            image = *cached;
        else
        {
            if (current.device)
                current.device->setCancelled(request.token.cancelled.get());
            image = decodeFrame(current, request, failure);
            noteDamage(current);
            if (current.device)
                current.device->setCancelled(nullptr); // The request can end before the decoder.
            else
                current.damage.reset(); // It is reported now.
            if (!image.isNull() && !cancelled(request) && image.sizeInBytes() <= m_Cache.maxCost())
                m_Cache.insert(key, new QImage(image), image.sizeInBytes());
        }
    }
    if (cancelled(request))
        image = {};
    return {.request = std::move(request), .image = std::move(image), .failure = failure, .damage = std::exchange(m_Damage, {})};
}

QImage MovieWorker::decodeFrame(Decoder& decoder, const MovieFrameRequest& request, MediaFailure& failure)
{
    bool seekTried = false;
    try
    {
        constexpr int SEQUENTIAL_WINDOW = 32;
        // Without seeks, a reader before the frame reads on, and any other one starts again.
        if (request.timestamp && (!decoder.reader || decoder.reader->canSeek()) &&
            (std::cmp_greater(decoder.nextFrame, request.frame) || std::cmp_less(decoder.nextFrame + SEQUENTIAL_WINDOW, request.frame)))
        {
            if (!decoder.reader)
                openReader(decoder, request);
            seekTried = true;
            auto image = seekFrame(decoder, request, *request.timestamp);
            if (!image.isNull())
                return image;
            closeReader(decoder);
            if (cancelled(request))
                return {};
        }
        // Without a timestamp to compare, only a reader that started at the beginning of the file can count frames.
        if (!decoder.reader || std::cmp_greater(decoder.nextFrame, request.frame) || (decoder.sought && !request.timestamp))
            openReader(decoder, request);
        auto image = readForward(decoder, request);
        // After a seek, a reader can have no time, or another one, for a frame whose time follows from earlier frames
        // (PresentationClock). Only reading from the start, as the index did, shows whether the frame is there.
        if (image.isNull() && decoder.sought && !cancelled(request))
        {
            openReader(decoder, request);
            image = readForward(decoder, request);
        }
        // The frame was reached and is not the requested one. A reader that was cancelled, or is at the end, stays.
        if (image.isNull() && std::cmp_greater(decoder.nextFrame, request.frame))
        {
            closeReader(decoder);
        }
        return image;
    }
    catch (const VideoReadError& error)
    {
        failure = error.failure();
        // The damage can be between this reader and the frame. Only media in a project file can be damaged. Without a
        // reader, the movie could not be opened.
        const bool seekPast = failure == MediaFailure::Damaged && decoder.reader && !seekTried && request.timestamp && !cancelled(request);
        closeReader(decoder);
        if (seekPast)
            return seekPastDamage(decoder, request, *request.timestamp, failure);
    }
    catch (const VideoError&)
    {
        closeReader(decoder);
    }
    return {};
}

QImage
MovieWorker::seekPastDamage(Decoder& decoder, const MovieFrameRequest& request, std::chrono::nanoseconds timestamp, MediaFailure& failure)
{
    try
    {
        openReader(decoder, request);
        auto image = seekFrame(decoder, request, timestamp);
        if (!image.isNull())
        {
            failure = MediaFailure::None;
            return image;
        }
    }
    catch (const VideoReadError& error)
    {
        failure = error.failure();
    }
    catch (const VideoError&)
    {
        closeReader(decoder); // The first failure stays the reason.
    }
    closeReader(decoder);
    return {};
}

QImage MovieWorker::readForward(Decoder& decoder, const MovieFrameRequest& request)
{
    while (!cancelled(request))
    {
        const bool atTarget = std::cmp_equal(decoder.nextFrame, request.frame);
        const auto decoded = atTarget ? decoder.reader->readNext() : decoder.reader->skipNext();
        if (!decoded)
            return {};
        ++decoder.nextFrame;
        if (atTarget)
            return !request.timestamp || decoded->presentationTime == request.timestamp ? decoded->image : QImage{};
    }
    return {};
}

QImage MovieWorker::seekFrame(Decoder& decoder, const MovieFrameRequest& request, std::chrono::nanoseconds timestamp)
{
    decoder.sought = true;
    // The first seek often leads behind the key frame that the frame needs: some formats seek by the time of decoding, and
    // B-frames shown just before a key frame are stored after it. Reading from the start of a long movie takes seconds (#434).
    using namespace std::chrono_literals;
    std::optional<std::chrono::nanoseconds> previousStart;
    for (const std::chrono::nanoseconds before : {0s, 1s, 4s, 16s})
    {
        // The time says nothing about how far the start of the movie is: it can be below 0, or start far above it.
        if (cancelled(request))
            break;
        try
        {
            if (!decoder.reader->seekTo(timestamp, before))
                continue;
            std::optional<std::chrono::nanoseconds> start;
            while (!cancelled(request))
            {
                const auto decoded = decoder.reader->readTowards(timestamp);
                if (!decoded || !decoded->presentationTime)
                    break;
                if (*decoded->presentationTime > timestamp)
                {
                    if (start)
                        previousStart = start;
                    break;
                }
                if (*decoded->presentationTime == timestamp)
                {
                    // FFmpeg can change times after a seek that went wrong. The index keeps none that it changed (#463).
                    if (decoded->storedTicks && decoded->storedTicks != decoded->presentationTicks)
                        break;
                    decoder.nextFrame = static_cast<std::uint64_t>(request.frame) + 1;
                    return decoded->image;
                }
                // The frames from here on were already read, up to a later one than the wanted frame. If a frame had no time
                // instead, an earlier start can give it one.
                if (!start && previousStart == decoded->presentationTime)
                    return {};
                start = start.value_or(*decoded->presentationTime);
            }
        }
        catch (const VideoReadError&)
        {
            throw; // Reading the file from its start would only read on from a failing drive.
        }
        catch (const VideoError&)
        {
            // Some demuxers can seek successfully without yielding a usable frame. An earlier one can be usable. But a reader
            // that could not open its movie again stays unusable, and a new one may work.
            if (decoder.reader->failure() != MediaFailure::None)
                return {};
        }
    }
    return {};
}

} // namespace motrack
