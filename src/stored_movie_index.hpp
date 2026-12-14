#pragma once

#include "stored_media.hpp"
#include "video_reader.hpp"

#include <QUuid>

#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>

namespace motrack
{

struct MovieTimeline;

// The index of a movie inside a project file (docs/native-format.md, "Reading media").

struct StoredMovieIndex
{
    MovieIndex index; ///< Empty if the movie could not be read to its end, as from `buildMovieIndex`.
    MediaFailure failure = MediaFailure::None;
    /// For `WorkspaceSets::mediaDamaged`. A reused index finds no damage, because nothing is read for it.
    std::optional<StoredMediaDamage> damage;
    bool reused = false;
};

/// Indexes the movie of a document, or returns the index of the same movie from before: after a save, in another experiment
/// and in another project of this process. **The same movie** has the same size and digest, the same name, because FFmpeg can
/// use it to choose the format, and the same orientation. The project file does not matter. Only complete indexes are kept,
/// and never one of media with a damaged record.
///
/// Run it on a worker. A save does not disturb it. Nothing is opened for an index that is reused.
[[nodiscard]] StoredMovieIndex
storedMovieIndex(const StoredDocumentMedia& stored, const QUuid& document, VideoOrientation orientation, const std::atomic_bool& cancelled);

/// As for a movie with a file of its own. The timeline of a document stays right after a save, so it is not indexed again.
[[nodiscard]] std::shared_ptr<const MovieTimeline>
retainMovieTimeline(const StoredDocumentMedia& stored, VideoOrientation orientation, MovieIndex& index);
[[nodiscard]] bool matchesMovieTimeline(const MovieTimeline& timeline, const StoredDocumentMedia& stored, VideoOrientation orientation);

/// How much memory the kept indexes may use together. Those that were not used for the longest time go first.
inline constexpr std::size_t MAX_KEPT_INDEX_BYTES = std::size_t{64} * 1024 * 1024;

namespace detail
{
/// For tests: drops all kept indexes, and sets the limit for the next ones.
void clearStoredMovieIndexes(std::size_t maximumBytes = MAX_KEPT_INDEX_BYTES);
} // namespace detail

} // namespace motrack
