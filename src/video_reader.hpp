#pragma once

#include "frame_time_base.hpp"
#include "media_failure.hpp"
#include "movie_cut.hpp"

#include <QImage>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

class QFile;

namespace motrack
{

class StoredMedia;
struct MovieTimeline;

struct MovieFrame
{
    std::uint64_t ordinal;
    /// When the frame is shown, or nothing when that cannot be determined (PresentationClock).
    std::optional<std::chrono::nanoseconds> presentationTime;
    /// The timestamp in ticks of VideoReader::timeBase(), from which presentationTime is rescaled.
    std::optional<std::int64_t> presentationTicks;
    /// The timestamp is the end of the previous frame, because the decoder had none for this frame (#414).
    bool timeDerived = false;
    /// This frame's own timestamp is not known to be where the derived times directly before it end, so nothing
    /// confirms them. readNext() has already returned them; buildMovieIndex() withdraws them.
    bool contradictsDerived = false;
    /// The presentation time that the file stores for this frame, in the same ticks, or nothing. FFmpeg can give
    /// presentationTicks another value if the stored times look wrong (#460).
    std::optional<std::int64_t> storedTicks = {};
    QImage image;
};

/// Gives each frame, in presentation order, its timestamp in ticks of the stream's time base (#414).
///
/// A frame that the decoder stamps keeps that timestamp, always. FFmpeg's decoders leave a frame unstamped when
/// its packet carried no presentation time and no later packet lends it a decoding time: the last frame of a
/// B-frame codec in AVI or of an MPEG program stream, which the decoder returns only when it is flushed, and a
/// frame whose timestamp is missing from a transport stream.
///
/// Such a frame is shown when the previous frame ends, at the previous timestamp plus the previous frame's
/// duration, in whole ticks. An AVI frame lasts one tick of the file's frame rate by definition, and an MPEG
/// stream stamps only some pictures and leaves the others to follow at the frame period of its sequence header.
/// The duration is the one FFmpeg reports for the frame, from the container or from the frame rate in the
/// codec's headers. It is trusted only where the stream has just shown it to be exact: the previous frame must
/// itself have started exactly where its own predecessor ended. Otherwise, and when the previous frame has no
/// timestamp or no duration, the frame has no timestamp. No frame rate is assumed, and a frame is never stamped
/// from a later one.
///
/// Derived timestamps need a later frame to confirm them. When the decoder stamps the frame directly after them
/// anywhere but at their end, as where frames are missing, or the last of them has no duration and so no end, the
/// stamp says so. The clock cannot see the end of the stream and sets no limit on how many frames in a row it
/// derives: detail::MovieIndexBuilder decides which derived times are kept.
class PresentationClock
{
  public:
    struct Stamp
    {
        std::optional<std::int64_t> ticks;
        bool derived = false;
        /// The decoder's timestamp for this frame is not known to be the end of the derived ones directly before it.
        bool contradictsDerived = false;
    };

    /// The timestamp of the next frame. `decoderTicks` is the decoder's timestamp for it, if it has one, and
    /// `durationTicks` how long the frame is shown, or 0 or less when unknown.
    [[nodiscard]] Stamp next(std::optional<std::int64_t> decoderTicks, std::int64_t durationTicks) noexcept;
    /// Forgets the earlier frames, as after a seek.
    void reset() noexcept;

  private:
    /// Where the previous frame ends, when its timestamp and duration are both known.
    std::optional<std::int64_t> m_PreviousEnd;
    /// The previous frame started exactly where its predecessor ended.
    bool m_PreviousOnCadence = false;
    /// The previous frame's timestamp is derived.
    bool m_PreviousDerived = false;
};

class VideoError : public std::runtime_error
{
  public:
    using std::runtime_error::runtime_error;
};

/// Reading the movie's file failed (#477). What FFmpeg decodes after that can be a wrong picture or a frame with
/// another number, so it is never used.
class VideoReadError : public VideoError
{
  public:
    explicit VideoReadError(const std::string& message,
                            MediaFailure failure = MediaFailure::Unreadable,
                            std::optional<std::uint64_t> frame = std::nullopt)
        : VideoError(message), m_Failure(failure), m_Frame(frame)
    {}

    [[nodiscard]] MediaFailure failure() const noexcept
    {
        return m_Failure;
    }
    /// The frame that could not be read, from 0. Nothing while the movie is opened, and after a seek, because the reader
    /// then does not know the frame's number in the movie. The caller knows which one it wanted.
    [[nodiscard]] std::optional<std::uint64_t> frame() const noexcept
    {
        return m_Frame;
    }

  private:
    MediaFailure m_Failure;
    std::optional<std::uint64_t> m_Frame;
};

/// The file was read without an error, and its data is certainly no movie. A recording that was never finished is one.
class NoMovieError : public VideoError
{
  public:
    using VideoError::VideoError;
};

enum class VideoOrientation : std::uint8_t
{
    Encoded,
    Display,
};

struct MovieIndex
{
    int frameCount = 0;
    /// Seconds from the first frame, one for every frame and strictly increasing. Empty when a frame has no time
    /// or the times do not increase: a document has a time for every frame or for none.
    std::vector<double> frameTimes;
    /// The absolute timestamps behind frameTimes, for seeking; empty when frameTimes are, and for StoredTimes::Reordered: a
    /// reader does not return those times, so a frame can only be found by counting from the start.
    std::vector<std::chrono::nanoseconds> presentationTimes;
    /// The video stream's time base, to which frameTimes were quantized before rescaling to nanoseconds, with the
    /// precision inferred from the timestamps themselves (#335). Known exactly when frameTimes are.
    FrameTimeBase timeBase = {};
    /// How many frame times are the end of the previous frame rather than the decoder's own (#414). Such a time
    /// is a whole number of ticks like the others, so the time base and the precision describe it too.
    int derivedTimes = 0;
    /// The frames whose time cannot be determined, by ordinal (#414). When there are any, frameTimes and
    /// presentationTimes are empty and knownTimes keeps the times of the other frames.
    std::vector<int> untimedFrames;
    /// One entry for every frame, nothing for an untimed one; empty unless there are untimed frames.
    std::vector<std::optional<std::chrono::nanoseconds>> knownTimes;
    /// Set when the end of the movie is not whole (#415), usually because the file was cut short. If it is not
    /// set, the file can still have been cut short: some cuts leave no trace (docs/media-formats.md).
    std::optional<MovieCut> cut;
    StoredTimes storedTimes = StoredTimes::Used;
};

/// Decodes a local movie in presentation order, from a file of its own or from inside a project file. Each reader belongs
/// to a single thread.
///
/// After a failed read or seek of the file, or an end before the size it had when it was opened, every call throws
/// VideoReadError, also after a seek and when the file could be read again (#477). Only a new reader can continue.
/// Where the reader finds that the end of the movie is not whole (MovieCut), it does not return a frame there
/// that is incomplete or damaged, that cannot be shown to be whole, or that may follow a missing frame, whether
/// it is reached in order or after a seek (#415). It never compares frames with each other, so a movie of a
/// still scene keeps all of its frames. Damage before the end changes nothing.
/// After a seek, the last frame may also be withheld when it would be the first one returned, because nothing then
/// shows what comes before it. Reading from the start of the movie returns it.
class VideoReader
{
  public:
    explicit VideoReader(const QString& path, VideoOrientation orientation = VideoOrientation::Display);
    /// Reads a file that is not open yet, for example one whose reads fail in a test.
    explicit VideoReader(std::unique_ptr<QFile> file, VideoOrientation orientation = VideoOrientation::Display);
    /// Reads a movie from inside a project file. The result is the same as for its own file. The media has a fixed end, so
    /// it cannot grow. A frame that needs a damaged block gives VideoReadError.
    explicit VideoReader(std::unique_ptr<StoredMedia> media, VideoOrientation orientation = VideoOrientation::Display);
    ~VideoReader();

    VideoReader(const VideoReader&) = delete;
    VideoReader& operator=(const VideoReader&) = delete;

    /// False if a seek could show another frame with the right time, as in MXF files (#564).
    [[nodiscard]] bool canSeek() const noexcept;
    /// Seeks to a keyframe at or before the timestamp and resets decode ordinals. Until a key frame was decoded, no frame is
    /// returned, because it may not be in the movie (#455). If one of those is at the timestamp or later, the next call returns
    /// nothing, although this is not the end of the movie: the wanted frame cannot come any more.
    ///
    /// Returns false, and reads on as if it was not called, if not canSeek().
    ///
    /// A seek can lead behind the key frame that the wanted frame needs (#434). With `before`, it starts that much earlier, and
    /// the wanted frame is still the one at `time`.
    [[nodiscard]] bool seekTo(std::chrono::nanoseconds time, std::chrono::nanoseconds before = {});
    /// Returns the next frame, or an empty value once the decoder has drained or a seek did not lead to its frame.
    [[nodiscard]] std::optional<MovieFrame> readNext();
    /// As readNext(), but only a frame with exactly this time gets its picture. The others on the way have none.
    [[nodiscard]] std::optional<MovieFrame> readTowards(std::chrono::nanoseconds time);
    /// Decodes a frame and returns its ordinal and timestamp without converting its pixels.
    [[nodiscard]] std::optional<MovieFrame> skipNext();
    /// The video stream's time base (seconds per timestamp tick), or unknown when the container reports none. The
    /// timestamps' precision is inferred only by buildMovieIndex, so it is not inferred here.
    [[nodiscard]] FrameTimeBase timeBase() const noexcept;
    /// Set if the end of the movie is not whole (#415), once readNext() or skipNext() has returned nothing. A seek
    /// clears it.
    [[nodiscard]] std::optional<MovieCut> cut() const noexcept;
    /// How many packets with a frame were read so far, if each has a later presentation time than the one stored before it, and
    /// otherwise 0 (#460). If the frames are shown in another order than they are stored, these are the times of decoding.
    [[nodiscard]] std::uint64_t packetsWithIncreasingTimes() const noexcept;
    /// Why every call now throws VideoReadError, for example after buildMovieIndex() returned an empty index.
    [[nodiscard]] MediaFailure failure() const noexcept;

  private:
    /// decodeNext(), with the number of the frame in its errors.
    [[nodiscard]] std::optional<MovieFrame> readFrame(bool convertPixels, std::optional<std::chrono::nanoseconds> only = {});
    /// With `only`, just a frame with that time gets its picture.
    [[nodiscard]] std::optional<MovieFrame> decodeNext(bool convertPixels, std::optional<std::chrono::nanoseconds> only);
    struct Impl;
    std::unique_ptr<Impl> m_Impl;
};

/// Indexes presentation-order frames and monotonic timestamps in seconds from the movie's first frame. A frame
/// the decoder leaves unstamped gets the end of the previous frame where that is exact (PresentationClock) and a
/// later timestamp confirms it, or where it is the last frame (detail::MovieIndexBuilder). One whose time cannot
/// be determined is listed in MovieIndex::untimedFrames, and no time is made up for it.
/// The index is empty if the movie cannot be read to its end, also after a failed read (#477).
[[nodiscard]] MovieIndex buildMovieIndex(const QString& path, VideoOrientation orientation, const std::atomic_bool& cancelled);
/// The same for a reader that has not read a frame yet.
[[nodiscard]] MovieIndex buildMovieIndex(VideoReader& reader, const std::atomic_bool& cancelled);

/// Retain the completed index's absolute timestamps without copying them into each view.
[[nodiscard]] std::shared_ptr<const MovieTimeline>
retainMovieTimeline(const QString& path, VideoOrientation orientation, MovieIndex& index);
[[nodiscard]] bool matchesMovieTimeline(const MovieTimeline& timeline, const QString& path, VideoOrientation orientation);

} // namespace motrack
