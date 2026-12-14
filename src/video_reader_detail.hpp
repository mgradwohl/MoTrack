#pragma once

// Pieces of video_reader.cpp, exposed so tests can drive them, and swscale, with synthetic frames.

#include "frame_time_base.hpp"
#include "science/motion/timestamp_precision.hpp"
#include "video_reader.hpp"

#include <QByteArray>
#include <QByteArrayView>
#include <QIODevice>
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

/// The movie's bytes, a QFile or a StoredMedia, and whether reading them has failed (#477). FFmpeg can go on after a failed read: it passes
/// on the packet that the failure cut short, or continues at a later place. So the first failure is final here. Nothing more is read, and
/// the reader reports it instead of using what FFmpeg makes of it.
struct MovieSource
{
    std::unique_ptr<QIODevice> file;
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

/// Reads parts of a movie file beside FFmpeg, whose position in the file it puts back (#415). Each check of how a
/// file ends has its own.
///
/// Nothing can cancel such a check, and the parts it follows can be as small as two bytes, so the number of reads is
/// limited. Time is not, because the index and every reader must reach the same result. These numbers show how much
/// of each format the limit covers. They are worked out from the formats, not measured:
///
/// - Fragmented MP4, one read for each box: 36 hours of one-second fragments of two boxes (`moof` and `mdat`), or
///   14 hours with five boxes in each. If each of 30 frames a second is a fragment of its own, 72 minutes.
/// - Flash Video, one read for each tag, from the last key frame: 59 minutes of 30 pictures and 43 audio tags a
///   second after it.
/// - Matroska without sizes, one read for each block, from the cluster with the last key frame: 54 minutes of 80
///   blocks a second after it. With cluster sizes, one read for each cluster.
/// - OpenDML AVI, two or three reads for each further list of about a gigabyte.
/// - ASF, one read for each object in its header. MPEG streams need only one read.
class FileBytes
{
  public:
    static constexpr int MAX_READS = 262'144;

    /// `file` must be open, and must outlive this.
    explicit FileBytes(QIODevice& file);
    /// Reads `file` as if it ended at `size`.
    FileBytes(QIODevice& file, qint64 size);
    ~FileBytes();
    FileBytes(const FileBytes&) = delete;
    FileBytes& operator=(const FileBytes&) = delete;

    [[nodiscard]] qint64 size() const noexcept
    {
        return m_Size;
    }
    /// `count` bytes from `offset`, or fewer where the file ends. Nothing once it has failed.
    [[nodiscard]] QByteArray read(qint64 offset, qint64 count);
    /// How many times the file was read, at most MAX_READS.
    [[nodiscard]] int reads() const noexcept
    {
        return m_Reads;
    }
    /// The file could not be read, or a check needed more than MAX_READS reads. What was read then says nothing
    /// about where the file ends.
    [[nodiscard]] bool failed() const noexcept
    {
        return m_Failed;
    }
    /// A read of the file failed, which is not the read limit: the file is not readable.
    [[nodiscard]] bool readFailed() const noexcept
    {
        return m_ReadFailed;
    }
    /// Moves the file back to where it was, once; the destructor does it otherwise. False if a read failed or the move back
    /// did: the file is not readable.
    [[nodiscard]] bool restore();

  private:
    QIODevice& m_File;
    qint64 m_Size = 0;
    qint64 m_Position = 0;
    int m_Reads = 0;
    bool m_Failed = false;
    bool m_ReadFailed = false;
    bool m_Restored = false;
};

/// The containers whose parts a check follows one after another.
enum class PartsOf : std::uint8_t
{
    FragmentedMp4,
    Matroska,
    Avi,
    Asf,
    Flash,
};

/// Whether a container's parts show that the file was cut short (#415), as the reader checks it, but always from the
/// first part: the reader starts Matroska and Flash Video at the last key frame. If `file` has failed() afterwards,
/// the result means nothing, and the reader takes it that nothing shows a cut.
[[nodiscard]] bool partsShowCut(PartsOf container, FileBytes& file);

struct ProgramStreamTail
{
    /// The file ends inside a part.
    bool cut = false;
    /// How many places were checked for a part. None is checked twice, so there are at most as many as bytes.
    qsizetype places = 0;
};

/// Whether the last bytes of an MPEG program stream show that the file was cut short (#415). It is made of packs,
/// system headers and packets, which each give their length. The first start code in `tail` from which complete
/// parts lead to its end or beyond it decides. The start codes of these parts cannot occur in video.
[[nodiscard]] ProgramStreamTail checkProgramStreamTail(QByteArrayView tail);

struct TransportStreamTail
{
    /// The file ends inside a packet, or inside the video's last PES packet, whose length says so.
    bool cut = false;
    /// If so, the video's last picture is still known to be whole.
    bool lastPictureWhole = true;
};

/// Whether the last bytes of an MPEG transport stream show that the file was cut short (#415), for the video in
/// packets with this ID. Its packets have one size and each start with the same byte; they carry larger (PES) packets,
/// one or more for each picture, which can give their length.
[[nodiscard]] TransportStreamTail checkTransportStreamTail(QByteArrayView tail, int videoId);

/// A frame at or just before the end of a movie, as far as it matters to whether the frame is shown (#415).
struct EndFrame
{
    /// The decoder's own timestamp, if it has one, and how long the frame is shown, or 0 or less when unknown.
    /// Both are in ticks of the stream's time base. A derived timestamp says nothing about the frames before it.
    std::optional<std::int64_t> ticks;
    std::int64_t duration = 0;
    /// The video packet the frame was decoded from. Packets are numbered from 1 in the order they are read.
    std::uint64_t packet = 0;
    /// FFmpeg says that the frame is corrupt, or that it decoded it with errors or concealed missing data.
    bool damaged = false;
    /// The decoder returned the frame only when it was flushed. Until then it kept the frame back for frames that
    /// are shown earlier but stored later.
    bool heldBack = false;
    /// How many fields are shown again after the frame's own two (AVFrame::repeat_pict). MPEG-2 films use this to
    /// show a frame for longer. `duration` includes them in program and transport streams, if FFmpeg knows the
    /// video's frame rate, but may not in other containers.
    int repeatedFields = 0;
};

/// What is known about the end of a movie file besides its last frames (#415).
struct MovieEnd
{
    /// The container shows that the file was cut short.
    bool cut = false;
    /// The container gives each frame's size, so it shows whether the last frame is whole. Errors in a whole frame
    /// do not come from a cut. Without sizes (MPEG program and transport streams) only the decoder can show it.
    bool framesHaveSizes = false;
    /// The decoder rejected the last packet of a container without frame sizes.
    bool lastPacketRejected = false;
    /// The last packet that was decoded, or 0.
    std::uint64_t lastPacket = 0;
    /// This is MPEG-1 or MPEG-2 video, which has a fixed frame rate, in a program or transport stream. There, FFmpeg
    /// works out how long a frame is shown from the video itself, so a gap between two frames is a missing frame.
    /// Elsewhere, the container gives the duration, which may leave out repeated fields.
    bool fixedFrameRate = false;
    /// The frames were read after a seek.
    bool afterSeek = false;
};

struct EndDecision
{
    /// How many of the frames are shown: the first ones, up to the first one that is not.
    std::size_t kept = 0;
    /// Set when the file was cut short, even if every frame is kept.
    std::optional<MovieCutReason> reason;
};

/// Decides which of the frames that the decoder returned after the last packet are shown (#415). They are given in
/// presentation order, and `previous` is the frame shown just before them. Everything after a frame that is not
/// shown is not shown either. In order:
///
/// - Without frame sizes, the last packet's frame is not shown when the decoder reports damage in it. The frame
///   before it must not be damaged too: some streams make FFmpeg report damage in every frame.
/// - Once the file is known to be cut short, a frame that the decoder held back may follow a missing frame. It is
///   shown only when its own timestamp is exactly where the frame before it ends.
/// - Otherwise, at a fixed frame rate, a held-back frame is not shown when a frame that was stored after it but is
///   shown before it leaves room for at least one more of its own duration between them, to within one tick of
///   rounding. The frames for that gap were to be stored next. If that earlier frame has repeated fields, they are
///   taken to be missing from its duration, so the gap must be longer. Right after a seek there is nothing to
///   compare with, so a held-back frame that other packets followed is not shown.
///
/// Apart from a seek, only the frame directly before counts, so a frame that the index keeps is also returned when
/// it is read after its predecessor.
[[nodiscard]] EndDecision decideEnd(std::span<const EndFrame> frames, const std::optional<EndFrame>& previous, const MovieEnd& end);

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
    /// Ends the movie and returns its index. Call it once, after the last frame. `packetsWithIncreasingTimes`: see
    /// VideoReader, for the whole movie, or 0 if it was cut short.
    [[nodiscard]] MovieIndex finish(std::uint64_t packetsWithIncreasingTimes = 0);

  private:
    /// Once a frame has no time, the complete series ends and knownTimes takes over the times found so far.
    void endCompleteSeries();
    /// Makes the derived times directly before the next frame unknown.
    void withdrawDerivedRun();
    void clearTimes();
    /// Gives the stored times to the frames in the order in which they are shown, if that is certainly right (#460).
    [[nodiscard]] bool reorderStoredTimes();

    MovieIndex m_Index;
    /// The stored time of each frame, while every frame has one.
    std::vector<std::int64_t> m_Stored;
    bool m_AllStored = true;
    std::optional<std::int64_t> m_LastStored;
    /// A frame's stored time is not later than that of the last frame before it that has one, or FFmpeg changed it.
    bool m_StoredContradict = false;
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
