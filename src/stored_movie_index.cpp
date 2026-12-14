#include "stored_movie_index.hpp"

#include "workspace_document.hpp"

#include <QByteArray>
#include <QString>

#include <algorithm>
#include <list>
#include <mutex>
#include <utility>

namespace motrack
{
namespace
{

/// Everything that the index of a movie depends on.
struct IndexKey
{
    qint64 size = 0;
    QByteArray digest;
    QString name;
    VideoOrientation orientation = VideoOrientation::Encoded;

    bool operator==(const IndexKey&) const = default;
};

/// The movie of a document, or null if it has none that can be read. A movie has one reference.
const ExpectedMedia* movieOf(const StoredDocumentMedia& stored)
{
    return stored.references.size() == 1 ? &stored.references.front().media : nullptr;
}

/// Nothing if the record does not say surely which media this is.
std::optional<IndexKey> keyOf(const ExpectedMedia& media, VideoOrientation orientation)
{
    const auto& record = media.record;
    if (record.missing || record.damage == MediaDamage::Record || record.digest.isEmpty())
    {
        return std::nullopt;
    }
    return IndexKey{.size = record.size, .digest = record.digest, .name = media.name, .orientation = orientation};
}

class KeptIndexes
{
  public:
    static KeptIndexes& instance()
    {
        // Never destroyed: a worker can still use it while the program exits.
        [[clang::no_destroy]] static KeptIndexes indexes;
        return indexes;
    }

    std::optional<MovieIndex> find(const IndexKey& key)
    {
        const std::scoped_lock lock(m_Mutex);
        const auto found = std::ranges::find(m_Entries, key, &Entry::key);
        if (found == m_Entries.end())
        {
            return std::nullopt;
        }
        m_Entries.splice(m_Entries.begin(), m_Entries, found);
        return found->index;
    }
    void keep(const IndexKey& key, const MovieIndex& index)
    {
        const std::scoped_lock lock(m_Mutex);
        std::erase_if(m_Entries, [&key](const Entry& entry) { return entry.key == key; });
        m_Entries.push_front({.key = key, .index = index});
        shrink();
    }
    void clear(std::size_t maximum)
    {
        const std::scoped_lock lock(m_Mutex);
        m_Entries.clear();
        m_Maximum = maximum;
    }

  private:
    struct Entry
    {
        IndexKey key;
        MovieIndex index;
    };
    static std::size_t bytes(const Entry& entry)
    {
        constexpr std::size_t REST = 1024; // So that many short movies have a limit too.
        const auto& index = entry.index;
        return REST + (index.frameTimes.size() * sizeof(double)) + (index.presentationTimes.size() * sizeof(std::chrono::nanoseconds)) +
               (index.untimedFrames.size() * sizeof(int)) + (index.knownTimes.size() * sizeof(std::optional<std::chrono::nanoseconds>));
    }
    void shrink()
    {
        std::size_t total = 0;
        auto entry = m_Entries.begin();
        while (entry != m_Entries.end() && total + bytes(*entry) <= m_Maximum)
        {
            total += bytes(*entry++);
        }
        m_Entries.erase(entry, m_Entries.end());
    }

    std::mutex m_Mutex;
    std::list<Entry> m_Entries; ///< The one that was used last comes first.
    std::size_t m_Maximum = MAX_KEPT_INDEX_BYTES;
};

} // namespace

StoredMovieIndex
storedMovieIndex(const StoredDocumentMedia& stored, const QUuid& document, VideoOrientation orientation, const std::atomic_bool& cancelled)
{
    StoredMovieIndex result;
    const auto* const movie = movieOf(stored);
    if (movie == nullptr || cancelled.load())
    {
        return result;
    }
    const auto key = keyOf(*movie, orientation);
    if (key)
    {
        if (auto known = KeptIndexes::instance().find(*key))
        {
            result.index = *std::move(known);
            result.reused = true;
            return result;
        }
    }
    std::shared_ptr<const std::optional<StoredMediaDamage>> damage;
    try
    {
        auto opened = openStoredMedia(stored, document, &cancelled);
        result.damage = std::move(opened.damage);
        if (opened.media.empty())
        {
            result.failure = opened.state == StoredMediaState::Damaged   ? MediaFailure::Damaged
                             : opened.state == StoredMediaState::Changed ? MediaFailure::Changed
                                                                         : MediaFailure::Unreadable;
            return result;
        }
        auto& media = opened.media.front();
        media->setCancelled(&cancelled); // It outlives the reader.
        damage = media->damage();
        VideoReader reader(std::move(media), orientation);
        result.index = buildMovieIndex(reader, cancelled);
        result.failure = reader.failure();
    }
    catch (const VideoReadError& error)
    {
        result.failure = error.failure();
    }
    catch (const VideoError&)
    {
        // It is no movie that can be read, as for a file of its own.
        result.index = {};
    }
    catch (const ProjectError&)
    {
        return result; // It was cancelled.
    }
    if (damage && *damage)
    {
        result.damage = *damage;
    }
    if (key && result.failure == MediaFailure::None && result.index.frameCount > 0 && !cancelled.load())
    {
        KeptIndexes::instance().keep(*key, result.index);
    }
    return result;
}

std::shared_ptr<const MovieTimeline> retainMovieTimeline(const StoredDocumentMedia& stored, VideoOrientation orientation, MovieIndex& index)
{
    const auto* const movie = movieOf(stored);
    const auto key = movie == nullptr ? std::nullopt : keyOf(*movie, orientation);
    const auto known = key.value_or(IndexKey{}); // Without a digest, the timeline matches nothing.
    return std::make_shared<const MovieTimeline>(MovieTimeline{.physicalPath = {},
                                                               .fileSize = known.size,
                                                               .displayOrientation = orientation == VideoOrientation::Display,
                                                               .frameCount = index.frameCount,
                                                               .presentationTimes = std::move(index.presentationTimes),
                                                               .cut = index.cut,
                                                               .storedTimes = index.storedTimes,
                                                               .mediaDigest = known.digest,
                                                               .mediaName = known.name});
}

bool matchesMovieTimeline(const MovieTimeline& timeline, const StoredDocumentMedia& stored, VideoOrientation orientation)
{
    const auto* const movie = movieOf(stored);
    const auto key = movie == nullptr ? std::nullopt : keyOf(*movie, orientation);
    return key && timeline.frameCount > 0 && timeline.fileSize == key->size && timeline.mediaDigest == key->digest &&
           timeline.mediaName == key->name && timeline.displayOrientation == (orientation == VideoOrientation::Display);
}

void detail::clearStoredMovieIndexes(std::size_t maximumBytes)
{
    KeptIndexes::instance().clear(maximumBytes);
}

} // namespace motrack
