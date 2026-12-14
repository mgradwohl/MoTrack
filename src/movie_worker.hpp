#pragma once

#include "stored_media.hpp"
#include "video_reader.hpp"
#include "workspace_session.hpp"

#include <QCache>

#include <functional>
#include <list>

namespace motrack
{

struct MovieFrameRequest
{
    WorkspaceJobToken token;
    QUuid media;
    QString path;
    int frame = 0;
    quint64 sequence = 0;
    VideoOrientation orientation = VideoOrientation::Encoded;
    std::optional<std::chrono::nanoseconds> timestamp;
    std::shared_ptr<const TrackerArchive> archive;
    /// `WorkspaceSession::storedMedia` at the time of the request. With it, the movie is inside the project file, and `path`
    /// is not used.
    std::shared_ptr<const StoredDocumentMedia> stored = {};
};

struct MovieFrameResult
{
    MovieFrameRequest request;
    QImage image;
    /// Why the requested frame could not be read, if reading the media failed.
    MediaFailure failure = MediaFailure::None;
    /// Damage that was found on the way, for `WorkspaceSets::mediaDamaged`. The image can still be there, and is right then.
    /// `WorkspaceServices::damageFound` reports it, also if the request was cancelled.
    std::optional<StoredMediaDamage> damage = {};
};

/// Confined to one background thread. Two LRU decoders share a single cache, capped at 32 MiB.
/// Requests own their cancellation flags and source payload; no GUI/session objects are borrowed.
///
/// A frame that was requested with a timestamp is only returned if the reader gives it exactly that timestamp, however
/// it was reached (#477). Without a timestamp, frames are only counted from the start of the file. After a failed
/// read, there is no image and the decoder is dropped; the next request opens the file again. Only if a block is damaged
/// before the frame, the worker tries once more with a seek.
///
/// **A save needs nothing for stored media** (stored_media.hpp): the decoder goes on in the new file, at the same frame. A
/// request from before the save is answered too, from either file, because the media is the same. If the save has closed
/// the file for a moment, a request waits for it until it is cancelled. Cached frames stay if size, digest and name of the
/// media are the same, whatever the project file is called.
class MovieWorker
{
  public:
    /// Opens a movie. Throws VideoError if that fails.
    using OpenReader = std::function<std::unique_ptr<VideoReader>(const QString& path, VideoOrientation orientation)>;

    /// Without openReader, files are opened by their path.
    explicit MovieWorker(qsizetype cacheBytes = qsizetype{32} * 1024 * 1024, OpenReader openReader = {});
    [[nodiscard]] MovieFrameResult readFrame(MovieFrameRequest request);
    void clear(QUuid document);
    void clearAll();
    [[nodiscard]] qsizetype cacheBytes() const;
    [[nodiscard]] std::size_t decoderCount() const;

  private:
    struct FrameKey
    {
        QUuid document;
        QUuid media;
        int frame;
        bool hasTimestamp;
        qint64 timestamp;
        bool operator==(const FrameKey&) const = default;
        friend std::size_t qHash(const FrameKey& key, std::size_t seed = 0) noexcept
        {
            return qHashMulti(seed, key.document, key.media, key.frame, key.hasTimestamp, key.timestamp);
        }
    };
    struct Decoder
    {
        QUuid document;
        QUuid media;
        QString path;
        VideoOrientation orientation;
        std::shared_ptr<const TrackerArchive> archive;
        std::shared_ptr<const StoredDocumentMedia> stored;
        std::unique_ptr<VideoReader> reader;
        StoredMedia* device = nullptr;                                  ///< Of the reader, if its movie is stored.
        std::shared_ptr<const std::optional<StoredMediaDamage>> damage; ///< Of the device. It can be found while the reader is opened.
        std::uint64_t nextFrame = 0;
        /// The reader has been positioned by a seek, so it did not count its frames from the start of the file.
        bool sought = false;
    };
    [[nodiscard]] Decoder& decoder(const MovieFrameRequest& request);
    static void closeReader(Decoder& decoder);
    void openReader(Decoder& decoder, const MovieFrameRequest& request);
    void openStoredReader(Decoder& decoder, const MovieFrameRequest& request);
    void noteDamage(const Decoder& decoder);
    [[nodiscard]] QImage decodeFrame(Decoder& decoder, const MovieFrameRequest& request, MediaFailure& failure);
    /// Reads on to the requested frame. Nothing if the movie ends, the frame has another time or the request is cancelled.
    [[nodiscard]] QImage readForward(Decoder& decoder, const MovieFrameRequest& request);
    /// Seeks to the requested frame. Nothing if the seek does not lead to a frame with exactly this time.
    [[nodiscard]] QImage seekFrame(Decoder& decoder, const MovieFrameRequest& request, std::chrono::nanoseconds timestamp);
    /// Opens the movie again and seeks to the frame. `failure` is the one that was found, and stays if this fails too.
    [[nodiscard]] QImage
    seekPastDamage(Decoder& decoder, const MovieFrameRequest& request, std::chrono::nanoseconds timestamp, MediaFailure& failure);
    void clearCache(QUuid document);

    OpenReader m_OpenReader;
    std::optional<StoredMediaDamage> m_Damage; ///< Found during this request.
    QCache<FrameKey, QImage> m_Cache;
    std::list<Decoder> m_Decoders;
};

} // namespace motrack
