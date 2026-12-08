#pragma once

// Pieces of video_reader.cpp, exposed so tests can drive them, and swscale, with synthetic frames.

#include "frame_time_base.hpp"
#include "science/motion/timestamp_precision.hpp"
#include "video_reader.hpp"

#include <QFile>
#include <QImage>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

struct AVFrame;
struct SwsContext;

namespace motrack::detail
{

/// The movie's file and whether reading it has failed (#477). FFmpeg can go on after a failed read: it passes on
/// the packet that the failure cut short, or continues at a later place. So the first failure is final here.
/// Nothing more is read, and the reader reports it instead of using what FFmpeg makes of it.
struct MovieSource
{
    std::unique_ptr<QFile> file;
    /// The size when the file was opened. An end before it is a failure, not the end of the movie.
    qint64 size = 0;
    bool failed = false;
    /// The first place where a read found the end of the file, or -1. A demuxer that reads up to the end can keep a packet
    /// that the end cuts short, without marking it, and return it later as a whole one (#482).
    qint64 endFound = -1;
    /// Whether a read returned bytes behind endFound: the file has grown, even if its size is not known to be larger yet.
    bool grewPastEnd = false;
};

/// No supported movie has data from here on (16 TiB). Some file systems refuse to seek to or read at such positions, which
/// a demuxer can ask for, from damaged data for example.
inline constexpr qint64 POSITION_LIMIT = qint64{1} << 44;
/// Some file systems have no files that are larger than this, and refuse to seek to here. In a file that was smaller when it
/// was opened, and is not known to have reached this size, such a refused seek is no failure.
inline constexpr qint64 FIRST_REFUSABLE_SEEK = (qint64{1} << 32) - 1;

/// FFmpeg's read callback for a MovieSource. From POSITION_LIMIT on, it returns AVERROR_EOF and does not touch the file.
/// Before it, every failed read is a failure of the source, whatever size the file has or reports. So is an end before the
/// size from the opening, and a read that reaches the limit. A read that returns nothing records where in MovieSource::endFound, and one
/// that returns bytes behind it sets MovieSource::grewPastEnd.
[[nodiscard]] int readBytes(void* source, std::uint8_t* buffer, int size);
/// FFmpeg's seek callback for a MovieSource. For AVSEEK_SIZE, it returns the present size, but at least the one from the
/// opening. A position before the start, and modes other than SEEK_SET and AVSEEK_SIZE, give EINVAL. They are no failure of
/// the source, because a demuxer can ask for them. A seek that the file system refuses gives EIO. It is no failure from
/// POSITION_LIMIT on, or from FIRST_REFUSABLE_SEEK on if the size from the opening is known and smaller than that, and the
/// present size is smaller as well. Any other refused seek is a failure.
[[nodiscard]] std::int64_t seekBytes(void* source, std::int64_t offset, int whence);

/// Row stride and allocation size, in bytes, of an RGBA destination for swscale.
struct RgbaLayout
{
    int stride = 0;
    std::size_t bytes = 0;
};

/// Rounds rows up to 64 bytes and keeps 64 spare bytes after the last row, like av_image_alloc with
/// align 64. In the pinned FFmpeg n9.0.2, swscale's x86 SSSE3 YUV-to-RGB converter stores 16 pixels at
/// a time and can write up to 15 pixels past the requested width (#211). FFmpeg master stops at the
/// width since c6af16b; re-evaluate this padding when the pin includes it. Returns nothing for
/// unsupported dimensions.
[[nodiscard]] std::optional<RgbaLayout> paddedRgbaLayout(int width, int height);

/// Converts decoded frames to RGBA without resizing them. Each converter belongs to a single thread.
///
/// Each frame is converted with its own range and YCbCr matrix (#261). FFmpeg's deprecated JPEG-range formats
/// (yuvj420p and the like) are full range; other YUV frames are full range only when their color_range says
/// so. RGB and integer gray frames are full range, as in swscale's own frame API. BT.709, FCC, SMPTE 240M and BT.2020
/// frames use their matrix; every other YUV frame, including one with no colorspace, uses BT.601, swscale's
/// default. The chroma siting is swscale's default. One swscale context is kept for as long as these inputs
/// are unchanged.
class RgbaFrameConverter
{
  public:
    /// Returns an image that owns its padded pixel buffer, so copies may be shared across threads.
    [[nodiscard]] QImage convert(const AVFrame& frame);
    /// Converts into caller memory laid out by paddedRgbaLayout().
    void convertInto(const AVFrame& frame, std::span<std::uint8_t> destination);
    /// The number of swscale contexts this converter has created, for tests of context reuse.
    [[nodiscard]] std::uint64_t contextsCreated() const noexcept
    {
        return m_ContextsCreated;
    }

    /// Every input of a swscale context. swscale rewrites the format and flag options of a context it
    /// initialises, so sws_getCachedContext cannot tell whether a context still fits a frame (#261).
    struct Key
    {
        int width = 0;
        int height = 0;
        int sourceFormat = -1; ///< An AVPixelFormat; a JPEG-range format is replaced by its limited-range format.
        bool fullRange = false;
        int matrix = 0; ///< SWS_CS_* coefficients of the YCbCr source.
        int destinationFormat = -1;
        int flags = 0;

        friend bool operator==(const Key&, const Key&) = default;
    };

  private:
    struct FreeScale
    {
        void operator()(SwsContext* context) const;
    };
    std::unique_ptr<SwsContext, FreeScale> m_Scale;
    Key m_Key;
    std::uint64_t m_ContextsCreated = 0;
};

/// Collects a movie's frames, in presentation order, into its index, and decides which derived times it keeps
/// (#414). A run is the frames with a derived time directly before a frame that has none.
///
/// A run is kept when the decoder stamps the next frame exactly at its end. That checks where the run ends; the
/// spacing inside it rests on the frames' durations. A run is withdrawn, and its frames are untimed, when that
/// timestamp does not confirm it or when the next frame has no time. At the end of the movie nothing can check a
/// run, and an error, from a gap or from rounded durations, would grow with its length. So only a run of one
/// frame is kept there, which is what a decoder leaves unstamped when it is flushed. That frame's time is still
/// wrong if frames are missing just before it.
class MovieIndexBuilder
{
  public:
    /// The most frames at the end of a movie that keep a derived time.
    static constexpr int MAX_UNCHECKED_DERIVED_FRAMES = 1;

    explicit MovieIndexBuilder(FrameTimeBase timeBase);

    [[nodiscard]] int frameCount() const noexcept
    {
        return m_Index.frameCount;
    }

    /// Adds the next frame. Only its times are used.
    void add(const MovieFrame& frame);
    /// Ends the movie and returns its index. Call it once, after the last frame.
    [[nodiscard]] MovieIndex finish();

  private:
    /// Once a frame has no time, the complete series ends and knownTimes takes over the times found so far.
    void endCompleteSeries();
    /// Makes the derived times directly before the next frame unknown.
    void withdrawDerivedRun();

    MovieIndex m_Index;
    FrameTimeBase m_TimeBase;
    science::TimestampPrecision m_Precision;
    std::optional<double> m_Start;
    /// The latest frame time so far, in seconds from the first timed frame.
    std::optional<double> m_Latest;
    /// Each time so far is later than the one before it. Times that are not contradict one another, so none is kept.
    bool m_Ordered = true;
    /// How many frames directly before the next one have a derived time, and the latest time before them.
    int m_DerivedRun = 0;
    std::optional<double> m_LatestBeforeRun;
};

} // namespace motrack::detail
