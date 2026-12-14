// The supported codec and container matrix (docs/media-formats.md, #73). Every clip under tests/fixtures/media
// shows the same authored pattern, whose pixels encode the frame number, so a wrong, dropped or reordered frame
// is detected. The expectations in clips() are written down from each clip's recipe and its container's rules,
// never read back from the reader under test.

#include "capture_encoder.hpp"
#include "video_reader.hpp"
#include "video_reader_detail.hpp"

#include <QBuffer>
#include <QByteArray>
#include <QByteArrayList>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QtEndian>
#include <QtEnvironmentVariables>
#include <gtest/gtest.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

// ---------------------------------------------------------------------------------------------------------
// The authored pattern: a 4 x 3 grid of flat square blocks.
//
//   red     bit 3   bit 2   green
//   gray96  bit 1   bit 0   gray160
//   blue    ramp    ramp    yellow
//
// A bit block is white when that bit of the frame number is set and black otherwise; a ramp block is the gray
// level 32 + 12 x frame number. The four corner colours identify the orientation.
// ---------------------------------------------------------------------------------------------------------

struct Rgb
{
    int red = 0;
    int green = 0;
    int blue = 0;
};

constexpr int COLUMNS = 4;
constexpr int ROWS = 3;

constexpr Rgb authoredBlock(int column, int row, int number)
{
    constexpr int FULL = 255;
    if (row == 0 && column == 0)
        return {.red = FULL, .green = 0, .blue = 0};
    if (row == 0 && column == COLUMNS - 1)
        return {.red = 0, .green = FULL, .blue = 0};
    if (row == ROWS - 1 && column == 0)
        return {.red = 0, .green = 0, .blue = FULL};
    if (row == ROWS - 1 && column == COLUMNS - 1)
        return {.red = FULL, .green = FULL, .blue = 0};
    if (row == ROWS - 1)
    {
        const int level = 32 + 12 * number;
        return {.red = level, .green = level, .blue = level};
    }
    if (column == 0)
        return {.red = 96, .green = 96, .blue = 96};
    if (column == COLUMNS - 1)
        return {.red = 160, .green = 160, .blue = 160};
    const int bit = (row == 0 ? 2 : 0) + (column == 1 ? 1 : 0);
    const int level = ((number >> bit) & 1) != 0 ? FULL : 0;
    return {.red = level, .green = level, .blue = level};
}

/// How the stored picture is turned for display, clockwise.
enum class Turn : std::uint8_t
{
    None,
    Quarter,
    Half,
    ThreeQuarters,
};

struct Cell
{
    int column = 0;
    int row = 0;
};

/// Where the stored block (column, row) is shown after the turn. A clockwise quarter turn moves the stored top
/// left corner to the top right, so a stored row becomes a displayed column counted from the right.
constexpr Cell displayedCell(Turn turn, int column, int row)
{
    switch (turn)
    {
    case Turn::Quarter:
        return {.column = ROWS - 1 - row, .row = column};
    case Turn::Half:
        return {.column = COLUMNS - 1 - column, .row = ROWS - 1 - row};
    case Turn::ThreeQuarters:
        return {.column = row, .row = COLUMNS - 1 - column};
    case Turn::None:
        break;
    }
    return {.column = column, .row = row};
}

constexpr bool swapsAxes(Turn turn)
{
    return turn == Turn::Quarter || turn == Turn::ThreeQuarters;
}

/// The mean colour of the central half of a displayed block, away from the edges a lossy codec blurs.
Rgb blockMean(const QImage& image, int block, Cell cell)
{
    const int edge = block / 2;
    const int left = cell.column * block + block / 4;
    const int top = cell.row * block + block / 4;
    std::int64_t red = 0;
    std::int64_t green = 0;
    std::int64_t blue = 0;
    for (int y = top; y < top + edge; ++y)
    {
        for (int x = left; x < left + edge; ++x)
        {
            const auto pixel = image.pixel(x, y);
            red += qRed(pixel);
            green += qGreen(pixel);
            blue += qBlue(pixel);
        }
    }
    const auto count = static_cast<double>(edge) * edge;
    return {.red = static_cast<int>(std::lround(static_cast<double>(red) / count)),
            .green = static_cast<int>(std::lround(static_cast<double>(green) / count)),
            .blue = static_cast<int>(std::lround(static_cast<double>(blue) / count))};
}

/// The frame number the four bit blocks of a displayed frame show.
int shownNumber(const QImage& image, int block, Turn turn)
{
    constexpr std::array<Cell, 4> BITS{
        Cell{.column = 2, .row = 1}, Cell{.column = 1, .row = 1}, Cell{.column = 2, .row = 0}, Cell{.column = 1, .row = 0}};
    constexpr int MIDDLE = 3 * 128;
    int number = 0;
    for (std::size_t bit = 0; bit < BITS.size(); ++bit)
    {
        const auto mean = blockMean(image, block, displayedCell(turn, BITS.at(bit).column, BITS.at(bit).row));
        if (mean.red + mean.green + mean.blue > MIDDLE)
            number |= 1 << bit;
    }
    return number;
}

/// The largest difference of any channel of any block from the authored pattern of frame `number`.
int worstDifference(const QImage& image, int block, Turn turn, int number)
{
    int worst = 0;
    for (int row = 0; row < ROWS; ++row)
    {
        for (int column = 0; column < COLUMNS; ++column)
        {
            const auto authored = authoredBlock(column, row, number);
            const auto shown = blockMean(image, block, displayedCell(turn, column, row));
            worst = std::max(
                {worst, std::abs(shown.red - authored.red), std::abs(shown.green - authored.green), std::abs(shown.blue - authored.blue)});
        }
    }
    return worst;
}

QSize displayedSize(int block, Turn turn)
{
    return swapsAxes(turn) ? QSize(ROWS * block, COLUMNS * block) : QSize(COLUMNS * block, ROWS * block);
}

// ---------------------------------------------------------------------------------------------------------
// Generating the clips. Run only on request (see tests/fixtures/media/README.md): the committed bytes are the
// fixtures, and regenerating them changes their checksums.
// ---------------------------------------------------------------------------------------------------------

struct Recipe
{
    const char* file = "";
    const char* muxer = "";
    /// An FFmpeg encoder name, "capture" for motrack::CaptureEncoder, or "png" for PNG frames written by Qt.
    const char* encoder = "";
    AVPixelFormat format = AV_PIX_FMT_NONE;
    int block = 16;
    /// The encoder's frame rate; it sees frame numbers as timestamps.
    AVRational rate{.num = 25, .den = 1};
    /// The time base asked of the muxer and each frame's presentation time in its ticks.
    AVRational timeBase{.num = 1, .den = 25};
    std::vector<std::int64_t> ticks;
    int bFrames = 0;
    int keyInterval = 4;
    Turn turn = Turn::None;
    bool fullRange = false;
    bool bt709 = false;
    /// The picture's rows are painted last row first, for a container that stores them bottom-up.
    bool bottomUp = false;
    const char* encoderOptions = "";
    const char* muxerOptions = "";
    /// The container marks every frame as a key frame, as a faulty program may write it. For tests only, not for a clip.
    bool everyFrameMarked = false;
    /// Every frame shows frame 0's picture, as in a recording of a still scene. For tests only, not for a clip.
    bool still = false;
    /// Every frame is given the first one's duration, whatever its ticks say. For tests only, not for a clip.
    bool sameDurations = false;
};

std::vector<std::int64_t> every(std::int64_t step, int count = 8, std::int64_t first = 0)
{
    std::vector<std::int64_t> ticks(static_cast<std::size_t>(count));
    for (int index = 0; index < count; ++index)
        ticks.at(static_cast<std::size_t>(index)) = first + step * index;
    return ticks;
}

const std::vector<Recipe>& recipes()
{
    // Windows' own H.264 encoder ("H264 Encoder MFT"), through FFmpeg's Media Foundation wrapper.
    constexpr const char* H264 = "rate_control=quality:quality=90";
    static const std::vector<Recipe> all{
        // A camera or phone clip at the NTSC rate.
        {.file = "h264-mp4-ntsc.mp4",
         .muxer = "mp4",
         .encoder = "h264_mf",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 30000, .den = 1001},
         .timeBase = {.num = 1, .den = 30000},
         .ticks = every(1001),
         .encoderOptions = H264},
        // A phone held upright: a quarter turn in the track header, uneven frame intervals, a 1/600 s timescale.
        {.file = "h264-mov-portrait-vfr.mov",
         .muxer = "mov",
         .encoder = "h264_mf",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 30, .den = 1},
         .timeBase = {.num = 1, .den = 600},
         .ticks = {0, 20, 40, 61, 80, 100, 121, 140},
         .turn = Turn::Quarter,
         .encoderOptions = H264,
         .muxerOptions = "video_track_timescale=600"},
        // High profile with two B-frames between references: decoding order 0 3 1 2 6 4 5 7.
        {.file = "h264-mp4-bframes.mp4",
         .muxer = "mp4",
         .encoder = "h264_mf",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 25, .den = 1},
         .timeBase = {.num = 1, .den = 90000},
         .ticks = every(3600),
         .bFrames = 2,
         .keyInterval = 8,
         .encoderOptions = "rate_control=quality:quality=90:profile=100"},
        {.file = "h264-mkv.mkv",
         .muxer = "matroska",
         .encoder = "h264_mf",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 30, .den = 1},
         .timeBase = {.num = 1, .den = 30},
         .ticks = every(1),
         .encoderOptions = H264},
        // A fragmented MP4, as screen recorders and browsers write, turned three quarters.
        {.file = "h264-mp4-fragmented.mp4",
         .muxer = "mp4",
         .encoder = "h264_mf",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 30, .den = 1},
         .timeBase = {.num = 1, .den = 15360},
         .ticks = every(512),
         .turn = Turn::ThreeQuarters,
         .encoderOptions = H264,
         .muxerOptions = "movflags=frag_keyframe+empty_moov+default_base_moof"},
        // A camcorder transport stream, whose timestamps start 1.4 s after zero.
        {.file = "h264-ts.ts",
         .muxer = "mpegts",
         .encoder = "h264_mf",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 30000, .den = 1001},
         .timeBase = {.num = 1, .den = 90000},
         .ticks = every(3003, 8, 126000),
         .encoderOptions = H264},
        {.file = "h264-avi.avi",
         .muxer = "avi",
         .encoder = "h264_mf",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 30, .den = 1},
         .timeBase = {.num = 1, .den = 30},
         .ticks = every(1),
         .encoderOptions = H264},
        // The graphics driver's HEVC encoder (hw_encoding): Windows' software HEVC encoder refused every frame.
        {.file = "hevc-mp4.mp4",
         .muxer = "mp4",
         .encoder = "hevc_mf",
         .format = AV_PIX_FMT_NV12,
         .block = 48,
         .rate = {.num = 30, .den = 1},
         .timeBase = {.num = 1, .den = 600},
         .ticks = every(20),
         .encoderOptions = "hw_encoding=1",
         .muxerOptions = "video_track_timescale=600"},
        // What MoTrack itself records from a camera, with the camera's uneven frame times.
        {.file = "mjpeg-mov-capture.mov",
         .encoder = "capture",
         .timeBase = {.num = 1, .den = 90000},
         .ticks = {0, 3000, 6300, 8910, 12645, 15000, 18300, 21000}},
        // An older still camera's movie mode: full-range 4:2:2 Motion JPEG in AVI.
        {.file = "mjpeg-avi.avi",
         .muxer = "avi",
         .encoder = "mjpeg",
         .format = AV_PIX_FMT_YUVJ422P,
         .rate = {.num = 25, .den = 1},
         .timeBase = {.num = 1, .den = 25},
         .ticks = every(1),
         .fullRange = true},
        {.file = "mjpeg-mov-half-turn.mov",
         .muxer = "mov",
         .encoder = "mjpeg",
         .format = AV_PIX_FMT_YUVJ420P,
         .rate = {.num = 30, .den = 1},
         .timeBase = {.num = 1, .den = 600},
         .ticks = every(20),
         .turn = Turn::Half,
         .fullRange = true,
         .muxerOptions = "video_track_timescale=600"},
        {.file = "mpeg4-mp4-bframes.mp4",
         .muxer = "mp4",
         .encoder = "mpeg4",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 25, .den = 1},
         .timeBase = {.num = 1, .den = 12800},
         .ticks = every(512),
         .bFrames = 2,
         .keyInterval = 8},
        // Matroska's whole-millisecond frame times in an MP4's 1/16000 s ticks, as a remux leaves them (#335).
        {.file = "mpeg4-mp4-millisecond-times.mp4",
         .muxer = "mp4",
         .encoder = "mpeg4",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 30, .den = 1},
         .timeBase = {.num = 1, .den = 16000},
         .ticks = {0, 528, 1072, 1600, 2128, 2672, 3200, 3728}},
        {.file = "mpeg4-avi.avi",
         .muxer = "avi",
         .encoder = "mpeg4",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 24, .den = 1},
         .timeBase = {.num = 1, .den = 24},
         .ticks = every(1)},
        // B-frames in a container that stores no presentation times, one frame in each chunk. DivX and Xvid
        // usually pack a P-frame and a B-frame into one chunk instead, which FFmpeg does not write.
        {.file = "mpeg4-avi-bframes.avi",
         .muxer = "avi",
         .encoder = "mpeg4",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 30, .den = 1},
         .timeBase = {.num = 1, .den = 30},
         .ticks = every(1),
         .bFrames = 2,
         .keyInterval = 8},
        {.file = "msmpeg4v3-avi.avi",
         .muxer = "avi",
         .encoder = "msmpeg4",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 15, .den = 1},
         .timeBase = {.num = 1, .den = 15},
         .ticks = every(1)},
        {.file = "wmv2-asf.wmv",
         .muxer = "asf",
         .encoder = "wmv2",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 25, .den = 1},
         .timeBase = {.num = 1, .den = 1000},
         .ticks = every(40)},
        {.file = "flv1-flv.flv",
         .muxer = "flv",
         .encoder = "flv",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 25, .den = 1},
         .timeBase = {.num = 1, .den = 1000},
         .ticks = every(40)},
        // An early phone clip: H.263 allows only a few picture sizes, here sub-QCIF.
        {.file = "h263-3gp.3gp",
         .muxer = "3gp",
         .encoder = "h263",
         .format = AV_PIX_FMT_YUV420P,
         .block = 32,
         .rate = {.num = 15, .den = 1},
         .timeBase = {.num = 1, .den = 15360},
         .ticks = every(1024)},
        {.file = "mpeg2-ps-bframes.mpg",
         .muxer = "vob",
         .encoder = "mpeg2video",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 25, .den = 1},
         .timeBase = {.num = 1, .den = 90000},
         .ticks = every(3600),
         .bFrames = 2,
         .keyInterval = 8},
        {.file = "mpeg1-ps-ntsc.mpg",
         .muxer = "mpeg",
         .encoder = "mpeg1video",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 30000, .den = 1001},
         .timeBase = {.num = 1, .den = 90000},
         .ticks = every(3003)},
        // Program streams in PES packets smaller than a picture, so that pictures start packets of their own, with
        // their own timestamps, as in a DVD's or a camcorder's stream: all eight pictures of the MPEG-1 clip and seven of
        // the MPEG-2 clip, the last among them. The two clips above are one pack each, with one timestamp for all
        // eight pictures.
        {.file = "mpeg2-ps-bframes-stamped.mpg",
         .muxer = "vob",
         .encoder = "mpeg2video",
         .format = AV_PIX_FMT_YUV420P,
         .block = 32,
         .rate = {.num = 25, .den = 1},
         .timeBase = {.num = 1, .den = 90000},
         .ticks = every(3600),
         .bFrames = 2,
         .keyInterval = 8,
         .muxerOptions = "packetsize=64"},
        {.file = "mpeg1-ps-ntsc-stamped.mpg",
         .muxer = "mpeg",
         .encoder = "mpeg1video",
         .format = AV_PIX_FMT_YUV420P,
         .block = 32,
         .rate = {.num = 30000, .den = 1001},
         .timeBase = {.num = 1, .den = 90000},
         .ticks = every(3003),
         .muxerOptions = "packetsize=64"},
        {.file = "mpeg2-ts-bframes.ts",
         .muxer = "mpegts",
         .encoder = "mpeg2video",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 25, .den = 1},
         .timeBase = {.num = 1, .den = 90000},
         .ticks = every(3600, 8, 63000),
         .bFrames = 2,
         .keyInterval = 8},
        // 10-bit 4:2:2 tagged BT.709, as editing software exports.
        {.file = "prores-mov-10bit.mov",
         .muxer = "mov",
         .encoder = "prores_ks",
         .format = AV_PIX_FMT_YUV422P10LE,
         .rate = {.num = 24, .den = 1},
         .timeBase = {.num = 1, .den = 24000},
         .ticks = every(1000),
         .bt709 = true,
         .encoderOptions = "profile=proxy"},
        {.file = "ffv1-mkv-bgr0.mkv",
         .muxer = "matroska",
         .encoder = "ffv1",
         .format = AV_PIX_FMT_BGR0,
         .rate = {.num = 50, .den = 1},
         .timeBase = {.num = 1, .den = 50},
         .ticks = every(1)},
        // Uncompressed AVI as FFmpeg writes it: the rows top-down, which a negative height in the header says.
        {.file = "rawvideo-avi-bgr24.avi",
         .muxer = "avi",
         .encoder = "rawvideo",
         .format = AV_PIX_FMT_BGR24,
         .block = 8,
         .rate = {.num = 10, .den = 1},
         .timeBase = {.num = 1, .den = 10},
         .ticks = every(1, 4)},
        // Uncompressed AVI as Windows software writes it: a positive height and the rows bottom-up. The muxer's
        // flipped_raw_rgb option writes that header and stores the rows as they are given, so they are painted
        // last row first.
        {.file = "rawvideo-avi-bgr24-bottom-up.avi",
         .muxer = "avi",
         .encoder = "rawvideo",
         .format = AV_PIX_FMT_BGR24,
         .block = 8,
         .rate = {.num = 10, .den = 1},
         .timeBase = {.num = 1, .den = 10},
         .ticks = every(1, 4),
         .bottomUp = true,
         .muxerOptions = "flipped_raw_rgb=1"},
        {.file = "qtrle-mov.mov",
         .muxer = "mov",
         .encoder = "qtrle",
         .format = AV_PIX_FMT_RGB24,
         .rate = {.num = 15, .den = 1},
         .timeBase = {.num = 1, .den = 600},
         .ticks = every(40),
         .muxerOptions = "video_track_timescale=600"},
        {.file = "cinepak-avi.avi",
         .muxer = "avi",
         .encoder = "cinepak",
         .format = AV_PIX_FMT_RGB24,
         .rate = {.num = 15, .den = 1},
         .timeBase = {.num = 1, .den = 15},
         .ticks = every(1)},
        // Older QuickTime and Video for Windows codecs, as archived experiments have them.
        {.file = "svq1-mov.mov",
         .muxer = "mov",
         .encoder = "svq1",
         .format = AV_PIX_FMT_YUV410P,
         .rate = {.num = 15, .den = 1},
         .timeBase = {.num = 1, .den = 600},
         .ticks = every(40),
         .muxerOptions = "video_track_timescale=600"},
        {.file = "rpza-mov.mov",
         .muxer = "mov",
         .encoder = "rpza",
         .format = AV_PIX_FMT_RGB555LE,
         .rate = {.num = 10, .den = 1},
         .timeBase = {.num = 1, .den = 600},
         .ticks = every(60),
         .muxerOptions = "video_track_timescale=600"},
        {.file = "msvideo1-avi.avi",
         .muxer = "avi",
         .encoder = "msvideo1",
         .format = AV_PIX_FMT_RGB555LE,
         .rate = {.num = 15, .den = 1},
         .timeBase = {.num = 1, .den = 15},
         .ticks = every(1)},
        {.file = "huffyuv-avi.avi",
         .muxer = "avi",
         .encoder = "huffyuv",
         .format = AV_PIX_FMT_YUV422P,
         .block = 8,
         .rate = {.num = 20, .den = 1},
         .timeBase = {.num = 1, .den = 20},
         .ticks = every(1)},
        {.file = "msmpeg4v2-avi.avi",
         .muxer = "avi",
         .encoder = "msmpeg4v2",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 12, .den = 1},
         .timeBase = {.num = 1, .den = 12},
         .ticks = every(1)},
        // ASF stores milliseconds, so 30 frames per second are rounded as in Matroska.
        {.file = "wmv1-asf.wmv",
         .muxer = "asf",
         .encoder = "wmv1",
         .format = AV_PIX_FMT_YUV420P,
         .rate = {.num = 30, .den = 1},
         .timeBase = {.num = 1, .den = 30},
         .ticks = every(1)},
        // QuickTime's PNG codec: the pinned FFmpeg is built without zlib and so has no PNG decoder.
        {.file = "png-mov-unsupported.mov",
         .muxer = "mov",
         .encoder = "png",
         .rate = {.num = 10, .den = 1},
         .timeBase = {.num = 1, .den = 600},
         .ticks = every(60, 2),
         .muxerOptions = "video_track_timescale=600"},
    };
    return all;
}

std::string& generatorLog()
{
    static std::string log;
    return log;
}

void collectLog(void* context, int level, const char* format, va_list arguments)
{
    if (level > AV_LOG_WARNING && std::string_view(format).find("MFT name") == std::string_view::npos)
        return;
    std::array<char, 512> line{};
    int prefix = 1;
    av_log_format_line2(context, level, format, arguments, line.data(), static_cast<int>(line.size()), &prefix);
    generatorLog() += std::string("  | ") + line.data();
}

void require(int result, std::string_view operation)
{
    if (result < 0)
    {
        std::array<char, AV_ERROR_MAX_STRING_SIZE> message{};
        av_strerror(result, message.data(), message.size());
        throw std::runtime_error(std::string(operation) + ": " + message.data());
    }
}

struct FreeOutput
{
    void operator()(AVFormatContext* context) const
    {
        avformat_free_context(context);
    }
};

struct FreeIo
{
    void operator()(AVIOContext* context) const
    {
        av_free(context->buffer);
        context->buffer = nullptr;
        avio_context_free(&context);
    }
};

int writeBytes(void* opaque, const std::uint8_t* data, int size)
{
    auto& buffer = *static_cast<QBuffer*>(opaque);
    return buffer.write(reinterpret_cast<const char*>(data), size) == size ? size : AVERROR(EIO);
}

std::int64_t seekBytes(void* opaque, std::int64_t offset, int whence)
{
    auto& buffer = *static_cast<QBuffer*>(opaque);
    const auto mode = whence & ~AVSEEK_FORCE;
    if (mode == AVSEEK_SIZE)
        return buffer.size();
    if (mode != SEEK_SET || offset < 0)
        return AVERROR(EINVAL);
    // QBuffer extends its byte array when a writer seeks past the end, as a muxer reserving space does.
    return buffer.seek(offset) ? offset : AVERROR(EIO);
}

struct FreeCodec
{
    void operator()(AVCodecContext* context) const
    {
        avcodec_free_context(&context);
    }
};

struct FreeFrame
{
    void operator()(AVFrame* frame) const
    {
        av_frame_free(&frame);
    }
};

struct FreePacket
{
    void operator()(AVPacket* packet) const
    {
        av_packet_free(&packet);
    }
};

struct FreeDictionary
{
    void operator()(AVDictionary* dictionary) const
    {
        av_dict_free(&dictionary);
    }
};

using Dictionary = std::unique_ptr<AVDictionary, FreeDictionary>;

Dictionary parseOptions(const char* text)
{
    AVDictionary* options = nullptr;
    require(av_dict_parse_string(&options, text, "=", ":", 0), "Could not parse the options");
    return Dictionary(options);
}

QImage authoredImage(int block, int number)
{
    QImage image(COLUMNS * block, ROWS * block, QImage::Format_RGB32);
    for (int y = 0; y < image.height(); ++y)
    {
        for (int x = 0; x < image.width(); ++x)
        {
            const auto colour = authoredBlock(x / block, y / block, number);
            image.setPixel(x, y, qRgb(colour.red, colour.green, colour.blue));
        }
    }
    return image;
}

/// One sample of a component of the authored colour, computed directly rather than with swscale, which the reader
/// under test uses for the opposite conversion. Y'CbCr is BT.601 or BT.709, in video or full range.
int authoredSample(Rgb colour, int component, const AVPixFmtDescriptor& descriptor, const Recipe& recipe)
{
    const int depth = descriptor.comp[component].depth;
    const int largest = (1 << depth) - 1;
    if ((descriptor.flags & AV_PIX_FMT_FLAG_RGB) != 0)
    {
        const std::array<int, 3> channels{colour.red, colour.green, colour.blue};
        return static_cast<int>(std::lround(channels.at(static_cast<std::size_t>(component)) * largest / 255.0));
    }
    const auto scale = static_cast<double>(1 << (depth - 8));
    const double kr = recipe.bt709 ? 0.2126 : 0.299;
    const double kb = recipe.bt709 ? 0.0722 : 0.114;
    const double luma = (kr * colour.red + (1.0 - kr - kb) * colour.green + kb * colour.blue) / 255.0;
    double value = luma;
    if (component == 1)
        value = (colour.blue / 255.0 - luma) / (2.0 * (1.0 - kb));
    else if (component == 2)
        value = (colour.red / 255.0 - luma) / (2.0 * (1.0 - kr));
    const double sample =
        component == 0 ? (recipe.fullRange ? 255.0 * value : 16.0 + 219.0 * value) : 128.0 + (recipe.fullRange ? 255.0 : 224.0) * value;
    // Full-range chroma reaches 255.5 for pure red and blue; JFIF clamps it.
    return std::min(static_cast<int>(std::lround(sample * scale)), largest);
}

void paint(AVFrame& frame, const Recipe& recipe, int number)
{
    const auto* descriptor = av_pix_fmt_desc_get(recipe.format);
    if (descriptor == nullptr || (descriptor->flags & (AV_PIX_FMT_FLAG_BE | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_BITSTREAM)) != 0)
        throw std::runtime_error("The recipe's pixel format cannot be painted.");
    const bool rgb = (descriptor->flags & AV_PIX_FMT_FLAG_RGB) != 0;
    for (auto* buffer : frame.buf)
    {
        if (buffer != nullptr)
            std::memset(buffer->data, 0, buffer->size);
    }
    for (int component = 0; component < std::min<int>(descriptor->nb_components, 3); ++component)
    {
        const auto& layout = descriptor->comp[component];
        const bool chroma = !rgb && component > 0;
        const int shiftX = chroma ? descriptor->log2_chroma_w : 0;
        const int shiftY = chroma ? descriptor->log2_chroma_h : 0;
        for (int y = 0; y < frame.height >> shiftY; ++y)
        {
            for (int x = 0; x < frame.width >> shiftX; ++x)
            {
                const int row = recipe.bottomUp ? frame.height - 1 - (y << shiftY) : y << shiftY;
                const auto colour = authoredBlock((x << shiftX) / recipe.block, row / recipe.block, number);
                const auto sample = authoredSample(colour, component, *descriptor, recipe) << layout.shift;
                auto* target = frame.data[layout.plane] + static_cast<std::ptrdiff_t>(y) * frame.linesize[layout.plane] +
                               static_cast<std::ptrdiff_t>(x) * layout.step + layout.offset;
                // A sample of more than 8 bits, or one of a 15-bit colour's three, lies in a 16-bit word. The
                // formats are little-endian, as are the hosts.
                const std::size_t bytes = layout.shift + layout.depth > 8 ? 2 : 1;
                std::uint16_t word = 0;
                std::memcpy(&word, target, bytes);
                word = static_cast<std::uint16_t>(word | sample);
                std::memcpy(target, &word, bytes);
            }
        }
    }
}

/// A quarter-turn display matrix as QuickTime stores it: 16.16 fixed point, row vectors.
std::array<std::int32_t, 9> displayMatrix(Turn turn, int width, int height)
{
    constexpr std::int32_t UNIT = 1 << 16;
    constexpr std::int32_t HOMOGENEOUS_UNIT = 1 << 30;
    switch (turn)
    {
    case Turn::Quarter:
        return {0, UNIT, 0, -UNIT, 0, 0, height * UNIT, 0, HOMOGENEOUS_UNIT};
    case Turn::Half:
        return {-UNIT, 0, 0, 0, -UNIT, 0, width * UNIT, height * UNIT, HOMOGENEOUS_UNIT};
    case Turn::ThreeQuarters:
        return {0, -UNIT, 0, UNIT, 0, 0, 0, width * UNIT, HOMOGENEOUS_UNIT};
    case Turn::None:
        break;
    }
    return {UNIT, 0, 0, 0, UNIT, 0, 0, 0, HOMOGENEOUS_UNIT};
}

/// The presentation or decoding time of frame `index` in the recipe's ticks. An encoder that reorders frames
/// starts its decoding times before zero; those continue the first interval backward.
std::int64_t authoredTicks(const Recipe& recipe, std::int64_t index)
{
    if (index < 0)
        return recipe.ticks.at(0) + index * (recipe.ticks.at(1) - recipe.ticks.at(0));
    return recipe.ticks.at(static_cast<std::size_t>(index));
}

class Muxer
{
  public:
    explicit Muxer(const Recipe& recipe) : m_Recipe(recipe)
    {
        AVFormatContext* output = nullptr;
        require(avformat_alloc_output_context2(&output, nullptr, recipe.muxer, nullptr), "Could not create the muxer");
        m_Format.reset(output);
        constexpr int IO_BUFFER_SIZE = 32 * 1024;
        auto* buffer = static_cast<std::uint8_t*>(av_malloc(IO_BUFFER_SIZE));
        if (buffer == nullptr || !m_Movie.open(QIODevice::ReadWrite))
        {
            av_free(buffer);
            throw std::runtime_error("Could not allocate the output buffer.");
        }
        m_Io.reset(avio_alloc_context(buffer, IO_BUFFER_SIZE, 1, &m_Movie, nullptr, writeBytes, seekBytes));
        if (!m_Io)
        {
            av_free(buffer);
            throw std::runtime_error("Could not allocate the output.");
        }
        m_Format->pb = m_Io.get();
        m_Format->flags |= AVFMT_FLAG_CUSTOM_IO;
        m_Stream = avformat_new_stream(m_Format.get(), nullptr);
        if (m_Stream == nullptr || !m_Packet)
            throw std::runtime_error("Could not allocate the stream.");
    }

    [[nodiscard]] AVCodecParameters& parameters() const
    {
        return *m_Stream->codecpar;
    }

    [[nodiscard]] bool wantsGlobalHeader() const
    {
        return (m_Format->oformat->flags & AVFMT_GLOBALHEADER) != 0;
    }

    void start()
    {
        m_Stream->time_base = m_Recipe.timeBase;
        m_Stream->avg_frame_rate = m_Recipe.rate;
        if (m_Recipe.turn != Turn::None)
        {
            const auto matrix = displayMatrix(m_Recipe.turn, m_Stream->codecpar->width, m_Stream->codecpar->height);
            auto* side = av_packet_side_data_new(&m_Stream->codecpar->coded_side_data,
                                                 &m_Stream->codecpar->nb_coded_side_data,
                                                 AV_PKT_DATA_DISPLAYMATRIX,
                                                 sizeof(matrix),
                                                 0);
            if (side == nullptr)
                throw std::runtime_error("Could not allocate the display matrix.");
            std::memcpy(side->data, matrix.data(), sizeof(matrix));
        }
        auto options = parseOptions(m_Recipe.muxerOptions);
        auto* remaining = options.release();
        const auto result = avformat_write_header(m_Format.get(), &remaining);
        options.reset(remaining);
        require(result, "Could not write the header");
    }

    /// Writes a packet whose timestamps count frames, giving it the recipe's times.
    void write(AVPacket& packet)
    {
        const auto presentation = packet.pts;
        const auto last = static_cast<std::int64_t>(m_Recipe.ticks.size()) - 1;
        packet.duration = presentation < last ? authoredTicks(m_Recipe, presentation + 1) - authoredTicks(m_Recipe, presentation)
                                              : authoredTicks(m_Recipe, last) - authoredTicks(m_Recipe, last - 1);
        if (m_Recipe.sameDurations)
            packet.duration = authoredTicks(m_Recipe, 1) - authoredTicks(m_Recipe, 0);
        packet.pts = authoredTicks(m_Recipe, presentation);
        packet.dts = authoredTicks(m_Recipe, packet.dts);
        av_packet_rescale_ts(&packet, m_Recipe.timeBase, m_Stream->time_base);
        packet.stream_index = m_Stream->index;
        require(av_interleaved_write_frame(m_Format.get(), &packet), "Could not write a packet");
    }

    [[nodiscard]] AVPacket& packet() const
    {
        return *m_Packet;
    }

    QByteArray finish()
    {
        require(av_write_trailer(m_Format.get()), "Could not write the trailer");
        avio_flush(m_Io.get());
        require(m_Io->error, "Could not write the movie");
        return m_Movie.data();
    }

  private:
    Recipe m_Recipe;
    QBuffer m_Movie;
    std::unique_ptr<AVIOContext, FreeIo> m_Io;
    std::unique_ptr<AVFormatContext, FreeOutput> m_Format;
    std::unique_ptr<AVPacket, FreePacket> m_Packet{av_packet_alloc()};
    AVStream* m_Stream = nullptr;
};

/// PNG pictures in a QuickTime movie, which the pinned FFmpeg cannot decode: it is built without zlib.
QByteArray encodePngMovie(const Recipe& recipe)
{
    Muxer muxer(recipe);
    auto& parameters = muxer.parameters();
    parameters.codec_type = AVMEDIA_TYPE_VIDEO;
    parameters.codec_id = AV_CODEC_ID_PNG;
    parameters.width = COLUMNS * recipe.block;
    parameters.height = ROWS * recipe.block;
    parameters.format = AV_PIX_FMT_RGB24;
    muxer.start();
    for (std::size_t number = 0; number < recipe.ticks.size(); ++number)
    {
        QByteArray picture;
        QBuffer buffer(&picture);
        if (!buffer.open(QIODevice::WriteOnly) ||
            !authoredImage(recipe.block, static_cast<int>(number)).convertToFormat(QImage::Format_RGB888).save(&buffer, "PNG"))
            throw std::runtime_error("Qt could not write a PNG picture.");
        auto& packet = muxer.packet();
        require(av_new_packet(&packet, static_cast<int>(picture.size())), "Could not allocate a packet");
        std::memcpy(packet.data, picture.constData(), static_cast<std::size_t>(picture.size()));
        packet.pts = static_cast<std::int64_t>(number);
        packet.dts = packet.pts;
        packet.flags |= AV_PKT_FLAG_KEY;
        muxer.write(packet);
    }
    return muxer.finish();
}

/// What MoTrack itself records: motrack::CaptureEncoder's Motion JPEG QuickTime movie.
QByteArray recordCapture(const Recipe& recipe)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("capture.mov");
    {
        motrack::CaptureEncoder encoder(path);
        for (std::size_t number = 0; number < recipe.ticks.size(); ++number)
        {
            const auto image = authoredImage(recipe.block, static_cast<int>(number));
            const auto time = av_rescale_q(recipe.ticks.at(number), recipe.timeBase, AVRational{.num = 1, .den = 1'000'000});
            if (!encoder.write(motrack::captureImageFromQImage(image), std::chrono::microseconds(time)))
                throw std::runtime_error("The capture encoder refused a frame.");
        }
        encoder.finish();
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        throw std::runtime_error("Could not read the recorded movie.");
    return file.readAll();
}

/// The movie a recipe describes, or nothing when this FFmpeg build has no such encoder.
std::optional<QByteArray> generate(const Recipe& recipe)
{
    const std::string_view name = recipe.encoder;
    if (name == "capture")
        return recordCapture(recipe);
    if (name == "png")
        return encodePngMovie(recipe);
    const auto* encoder = avcodec_find_encoder_by_name(recipe.encoder);
    if (encoder == nullptr)
        return std::nullopt;

    Muxer muxer(recipe);
    const std::unique_ptr<AVCodecContext, FreeCodec> codec(avcodec_alloc_context3(encoder));
    const std::unique_ptr<AVFrame, FreeFrame> frame(av_frame_alloc());
    if (!codec || !frame)
        throw std::runtime_error("Could not allocate the encoder.");
    codec->width = COLUMNS * recipe.block;
    codec->height = ROWS * recipe.block;
    codec->pix_fmt = recipe.format;
    codec->time_base = av_inv_q(recipe.rate);
    codec->framerate = recipe.rate;
    codec->gop_size = recipe.keyInterval;
    codec->max_b_frames = recipe.bFrames;
    codec->color_range = recipe.fullRange ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    if (recipe.bt709)
    {
        codec->colorspace = AVCOL_SPC_BT709;
        codec->color_primaries = AVCOL_PRI_BT709;
        codec->color_trc = AVCOL_TRC_BT709;
    }
    // A fixed fine quantizer for FFmpeg's own encoders; the operating system's encoders take a bit rate.
    constexpr int QUANTIZER = 2;
    codec->flags |= AV_CODEC_FLAG_QSCALE;
    codec->global_quality = FF_QP2LAMBDA * QUANTIZER;
    codec->bit_rate = 1'000'000;
    codec->thread_count = 1;
    if (muxer.wantsGlobalHeader())
        codec->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    auto options = parseOptions(recipe.encoderOptions);
    auto* remaining = options.release();
    const auto opened = avcodec_open2(codec.get(), encoder, &remaining);
    options.reset(remaining);
    require(opened, "Could not open the encoder");

    frame->format = codec->pix_fmt;
    frame->width = codec->width;
    frame->height = codec->height;
    frame->color_range = codec->color_range;
    frame->colorspace = codec->colorspace;
    require(av_frame_get_buffer(frame.get(), 0), "Could not allocate the picture");
    // In decoding order; each packet's presentation timestamp is its frame number.
    std::vector<std::unique_ptr<AVPacket, FreePacket>> packets;
    const auto drain = [&]
    {
        for (;;)
        {
            const auto received = avcodec_receive_packet(codec.get(), &muxer.packet());
            if (received == AVERROR(EAGAIN) || received == AVERROR_EOF)
                return;
            require(received, "Could not encode a frame");
            packets.emplace_back(av_packet_clone(&muxer.packet()));
            av_packet_unref(&muxer.packet());
            if (!packets.back())
                throw std::runtime_error("Could not keep an encoded packet.");
        }
    };
    for (std::size_t number = 0; number < recipe.ticks.size(); ++number)
    {
        require(av_frame_make_writable(frame.get()), "Could not reuse the picture");
        paint(*frame, recipe, recipe.still ? 0 : static_cast<int>(number));
        frame->pts = static_cast<std::int64_t>(number);
        frame->quality = codec->global_quality;
        require(avcodec_send_frame(codec.get(), frame.get()), "Could not submit a frame");
        drain();
    }
    require(avcodec_send_frame(codec.get(), nullptr), "Could not flush the encoder");
    drain();
    if (packets.empty())
        throw std::runtime_error("The encoder returned no packets.");
    // FFmpeg's Apple Video encoder marks no packet as a key frame, and the QuickTime muxer would then record
    // every frame as one, although each needs its predecessors. The first frame has none.
    if (std::ranges::none_of(packets, [](const auto& packet) { return (packet->flags & AV_PKT_FLAG_KEY) != 0; }))
        packets.front()->flags |= AV_PKT_FLAG_KEY;

    // Decoding times count packets, starting early enough that no frame is shown before it is decoded. They
    // do not depend on what each encoder reports.
    std::int64_t delay = 0;
    for (std::size_t position = 0; position < packets.size(); ++position)
        delay = std::max(delay, static_cast<std::int64_t>(position) - packets.at(position)->pts);
    require(avcodec_parameters_from_context(&muxer.parameters(), codec.get()), "Could not describe the stream");
    muxer.start();
    generatorLog() += "  decoding order (K: key frame):";
    for (std::size_t position = 0; position < packets.size(); ++position)
    {
        auto& packet = *packets.at(position);
        packet.dts = static_cast<std::int64_t>(position) - delay;
        if (recipe.everyFrameMarked)
            packet.flags |= AV_PKT_FLAG_KEY;
        generatorLog() += " " + std::to_string(packet.pts) + ((packet.flags & AV_PKT_FLAG_KEY) != 0 ? "K" : "");
        muxer.write(packet);
    }
    generatorLog() += '\n';
    return muxer.finish();
}

// ---------------------------------------------------------------------------------------------------------
// The matrix: what the reader and the index must report for each clip.
// ---------------------------------------------------------------------------------------------------------

struct Ratio
{
    std::int32_t numerator = 0;
    std::int32_t denominator = 0;
};

constexpr Ratio per(std::int32_t denominator)
{
    return {.numerator = 1, .denominator = denominator};
}

/// The largest difference allowed between a block's mean colour and the authored colour, in 8-bit levels:
/// none for lossless codecs, and room for quantization and the platforms' different conversion code otherwise.
constexpr int LOSSLESS = 0;
constexpr int LOSSY = 8;
/// Five bits a channel. A level is 8.2 of 255, these encoders may choose the neighbouring level, and a
/// converter may widen five bits to eight with or without repeating the high bits (7 apart at white).
constexpr int FIFTEEN_BIT = 20;

struct Clip
{
    const char* file = "";
    int block = 16;
    Turn turn = Turn::None;
    /// Seconds per timestamp tick of the video stream.
    Ratio timeBase;
    /// The precision the index infers (#335): the time base, or 1 ms when the tick is finer than 1 ms and every
    /// frame is a whole number of milliseconds after the first.
    Ratio precision;
    /// Each frame's presentation timestamp in ticks, as the container stores it. For a clip with an issue below
    /// the ticks count from the first frame, because only the intervals are specified.
    std::vector<std::int64_t> ticks;
    int tolerance = LOSSY;
    /// Seeking to the first frame's time finds that frame. Where it does not, no seek in the clip does.
    bool seekLands = true;
    /// The decoder has no timestamp for the last frame, which is shown when the frame before it ends (#414).
    bool lastTimeDerived = false;
    /// The MoTrack issue that keeps this clip's frame times from being reported, or 0.
    int issue = 0;
};

const std::vector<Clip>& clips()
{
    constexpr Ratio MILLISECOND = per(1000);
    static const std::vector<Clip> all{
        {.file = "h264-mp4-ntsc.mp4", .timeBase = per(30000), .precision = per(30000), .ticks = every(1001)},
        {.file = "h264-mov-portrait-vfr.mov",
         .turn = Turn::Quarter,
         .timeBase = per(600),
         .precision = per(600),
         .ticks = {0, 20, 40, 61, 80, 100, 121, 140}},
        // 25 frames per second is 40 ms a frame, so the 1/90000 s ticks are precise to 1 ms as far as anyone can tell.
        {.file = "h264-mp4-bframes.mp4", .timeBase = per(90000), .precision = MILLISECOND, .ticks = every(3600)},
        // Matroska rounds 1/30 s frame times to whole milliseconds.
        {.file = "h264-mkv.mkv", .timeBase = MILLISECOND, .precision = MILLISECOND, .ticks = {0, 33, 67, 100, 133, 167, 200, 233}},
        {.file = "h264-mp4-fragmented.mp4",
         .turn = Turn::ThreeQuarters,
         .timeBase = per(15360),
         .precision = per(15360),
         .ticks = every(512)},
        {.file = "h264-ts.ts", .timeBase = per(90000), .precision = per(90000), .ticks = every(3003, 8, 126000)},
        {.file = "h264-avi.avi", .timeBase = per(30), .precision = per(30), .ticks = every(1)},
        {.file = "hevc-mp4.mp4", .block = 48, .timeBase = per(600), .precision = per(600), .ticks = every(20)},
        {.file = "mjpeg-mov-capture.mov",
         .timeBase = per(90000),
         .precision = per(90000),
         .ticks = {0, 3000, 6300, 8910, 12645, 15000, 18300, 21000}},
        {.file = "mjpeg-avi.avi", .timeBase = per(25), .precision = per(25), .ticks = every(1)},
        {.file = "mjpeg-mov-half-turn.mov", .turn = Turn::Half, .timeBase = per(600), .precision = per(600), .ticks = every(20)},
        {.file = "mpeg4-mp4-bframes.mp4", .timeBase = per(12800), .precision = MILLISECOND, .ticks = every(512)},
        {.file = "mpeg4-mp4-millisecond-times.mp4",
         .timeBase = per(16000),
         .precision = MILLISECOND,
         .ticks = {0, 528, 1072, 1600, 2128, 2672, 3200, 3728}},
        {.file = "mpeg4-avi.avi", .timeBase = per(24), .precision = per(24), .ticks = every(1)},
        // An AVI stores decoding times only, one tick apart. FFmpeg stamps each frame with the decoding time of the
        // packet after it, so the timestamps start at tick 1; the index counts from the first frame.
        {.file = "mpeg4-avi-bframes.avi", .timeBase = per(30), .precision = per(30), .ticks = every(1, 8, 1), .lastTimeDerived = true},
        {.file = "msmpeg4v3-avi.avi", .timeBase = per(15), .precision = per(15), .ticks = every(1)},
        {.file = "wmv2-asf.wmv", .timeBase = MILLISECOND, .precision = MILLISECOND, .ticks = every(40)},
        {.file = "flv1-flv.flv", .timeBase = MILLISECOND, .precision = MILLISECOND, .ticks = every(40)},
        {.file = "h263-3gp.3gp", .block = 32, .timeBase = per(15360), .precision = per(15360), .ticks = every(1024)},
        // FFmpeg's program stream muxer starts half a second in (45000 ticks). With B-frames the first picture is
        // decoded one frame period before it is shown, and decoding times cannot be negative.
        {.file = "mpeg2-ps-bframes.mpg",
         .timeBase = per(90000),
         .precision = MILLISECOND,
         .ticks = every(3600, 8, 45000 + 3600),
         .lastTimeDerived = true},
        {.file = "mpeg1-ps-ntsc.mpg",
         .timeBase = per(90000),
         .precision = per(90000),
         .ticks = every(3003, 8, 45000),
         .lastTimeDerived = true},
        // The same streams with a timestamp for the last picture: every time is the decoder's own.
        {.file = "mpeg2-ps-bframes-stamped.mpg",
         .block = 32,
         .timeBase = per(90000),
         .precision = MILLISECOND,
         .ticks = every(3600, 8, 45000 + 3600),
         .seekLands = false},
        {.file = "mpeg1-ps-ntsc-stamped.mpg", .block = 32, .timeBase = per(90000), .precision = per(90000), .ticks = every(3003, 8, 45000)},
        // A seek in this stream, as in the program stream above, does not land on a frame the reader can show; the
        // movie worker then decodes from the first frame.
        {.file = "mpeg2-ts-bframes.ts",
         .timeBase = per(90000),
         .precision = MILLISECOND,
         .ticks = every(3600, 8, 63000),
         .seekLands = false},
        {.file = "prores-mov-10bit.mov", .timeBase = per(24000), .precision = per(24000), .ticks = every(1000)},
        {.file = "ffv1-mkv-bgr0.mkv", .timeBase = MILLISECOND, .precision = MILLISECOND, .ticks = every(20), .tolerance = LOSSLESS},
        {.file = "rawvideo-avi-bgr24.avi",
         .block = 8,
         .timeBase = per(10),
         .precision = per(10),
         .ticks = every(1, 4),
         .tolerance = LOSSLESS},
        {.file = "rawvideo-avi-bgr24-bottom-up.avi",
         .block = 8,
         .timeBase = per(10),
         .precision = per(10),
         .ticks = every(1, 4),
         .tolerance = LOSSLESS},
        {.file = "qtrle-mov.mov", .timeBase = per(600), .precision = per(600), .ticks = every(40), .tolerance = LOSSLESS},
        {.file = "cinepak-avi.avi", .timeBase = per(15), .precision = per(15), .ticks = every(1)},
        {.file = "svq1-mov.mov", .timeBase = per(600), .precision = per(600), .ticks = every(40)},
        {.file = "rpza-mov.mov", .timeBase = per(600), .precision = per(600), .ticks = every(60), .tolerance = FIFTEEN_BIT},
        {.file = "msvideo1-avi.avi", .timeBase = per(15), .precision = per(15), .ticks = every(1), .tolerance = FIFTEEN_BIT},
        {.file = "huffyuv-avi.avi", .block = 8, .timeBase = per(20), .precision = per(20), .ticks = every(1)},
        {.file = "msmpeg4v2-avi.avi", .timeBase = per(12), .precision = per(12), .ticks = every(1)},
        {.file = "wmv1-asf.wmv", .timeBase = MILLISECOND, .precision = MILLISECOND, .ticks = {0, 33, 67, 100, 133, 167, 200, 233}},
    };
    return all;
}

/// A valid QuickTime movie in a codec the pinned FFmpeg cannot decode.
constexpr const char* UNSUPPORTED_CLIP = "png-mov-unsupported.mov";

QString fixture(const char* file)
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/media/" + QString::fromUtf8(file);
}

QByteArray fixtureBytes(const char* file)
{
    QFile source(fixture(file));
    return source.open(QIODevice::ReadOnly) ? source.readAll() : QByteArray();
}

QString sha256(const QByteArray& bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

/// A timestamp in nanoseconds, rounded to the nearest with halves upward; every timestamp here is positive.
std::chrono::nanoseconds exactTime(std::int64_t ticks, Ratio base)
{
    constexpr std::int64_t NANOSECONDS = 1'000'000'000;
    return std::chrono::nanoseconds((2 * ticks * base.numerator * NANOSECONDS + base.denominator) / (2 * std::int64_t{base.denominator}));
}

double seconds(std::chrono::nanoseconds time)
{
    return std::chrono::duration<double>(time).count();
}

motrack::MovieIndex indexOf(const QString& path)
{
    const std::atomic_bool cancelled{false};
    return motrack::buildMovieIndex(path, motrack::VideoOrientation::Display, cancelled);
}

/// How many frames a reader returns before the movie ends or the reader refuses it; never more than `limit`.
struct ReadResult
{
    int frames = 0;
    std::string error;
};

ReadResult readAll(const QString& path, int limit)
{
    ReadResult result;
    try
    {
        motrack::VideoReader reader(path);
        while (result.frames < limit && reader.readNext())
            ++result.frames;
    }
    catch (const motrack::VideoError& error)
    {
        result.error = error.what();
    }
    return result;
}

QString writeFile(const QTemporaryDir& directory, const QString& name, const QByteArray& bytes)
{
    auto path = directory.filePath(name);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size())
        return {};
    return path;
}

// SHA256SUMS pins every clip (sha256sum's format), so the expectations below describe known bytes.
TEST(MediaMatrix, FixturesAreTheBytesTheMatrixWasEstablishedWith)
{
    QStringList pinned;
    for (const auto& line : fixtureBytes("SHA256SUMS").split('\n'))
    {
        const auto space = line.indexOf(' ');
        if (space <= 0)
            continue;
        const auto name = line.sliced(space).trimmed();
        EXPECT_EQ(sha256(fixtureBytes(name.constData())), QString::fromLatin1(line.first(space))) << name.constData();
        pinned.push_back(QString::fromUtf8(name));
    }
    EXPECT_EQ(pinned.size(), static_cast<qsizetype>(clips().size()) + 1);
    EXPECT_TRUE(pinned.contains(QString::fromUtf8(UNSUPPORTED_CLIP)));
    for (const auto& clip : clips())
        EXPECT_TRUE(pinned.contains(QString::fromUtf8(clip.file))) << clip.file;
    // Nothing else is in the folder, so a clip cannot be added without its checksum.
    pinned += {"README.md", "SHA256SUMS"};
    for (const auto& name : QDir(fixture("")).entryList(QDir::Files))
        EXPECT_TRUE(pinned.contains(name)) << name.toStdString();
}

void expectFrames(const Clip& clip)
{
    motrack::VideoReader reader(fixture(clip.file));
    const auto base = reader.timeBase();
    EXPECT_EQ(base.numerator, clip.timeBase.numerator);
    EXPECT_EQ(base.denominator, clip.timeBase.denominator);
    EXPECT_FALSE(base.precisionKnown()); // Only the index infers it.
    for (std::size_t number = 0; number < clip.ticks.size(); ++number)
    {
        SCOPED_TRACE(number);
        const auto frame = reader.readNext();
        ASSERT_TRUE(frame.has_value());
        EXPECT_EQ(frame->ordinal, number);
        EXPECT_EQ(frame->image.format(), QImage::Format_RGBA8888);
        ASSERT_EQ(frame->image.size(), displayedSize(clip.block, clip.turn));
        EXPECT_EQ(shownNumber(frame->image, clip.block, clip.turn), static_cast<int>(number));
        EXPECT_LE(worstDifference(frame->image, clip.block, clip.turn, static_cast<int>(number)), clip.tolerance);
        if (clip.issue != 0)
            continue;
        ASSERT_TRUE(frame->presentationTicks.has_value());
        ASSERT_TRUE(frame->presentationTime.has_value());
        EXPECT_EQ(*frame->presentationTicks, clip.ticks.at(number));
        EXPECT_EQ(*frame->presentationTime, exactTime(clip.ticks.at(number), clip.timeBase));
        // Every timestamp is the decoder's own, except the last of the clips that say otherwise.
        EXPECT_EQ(frame->timeDerived, clip.lastTimeDerived && number + 1 == clip.ticks.size());
    }
    EXPECT_FALSE(reader.readNext().has_value());
    EXPECT_FALSE(reader.readNext().has_value());
    EXPECT_FALSE(reader.cut().has_value());
}

TEST(MediaMatrix, ReadsEveryFrameInOrderWithItsPictureAndTimestamp)
{
    for (const auto& clip : clips())
    {
        SCOPED_TRACE(clip.file);
        expectFrames(clip);
    }
}

void expectIndexedTimes(const Clip& clip)
{
    const auto index = indexOf(fixture(clip.file));
    const auto count = clip.ticks.size();
    ASSERT_EQ(index.frameCount, static_cast<int>(count));
    ASSERT_EQ(index.frameTimes.size(), count);
    ASSERT_EQ(index.presentationTimes.size(), count);
    const auto first = exactTime(clip.ticks.front(), clip.timeBase);
    for (std::size_t number = 0; number < count; ++number)
    {
        SCOPED_TRACE(number);
        const auto time = exactTime(clip.ticks.at(number), clip.timeBase);
        // Seconds from the first frame; the index holds whole nanoseconds.
        EXPECT_NEAR(index.frameTimes.at(number), seconds(time - first), 1e-12);
        if (clip.issue == 0)
            EXPECT_EQ(index.presentationTimes.at(number), time);
    }
    EXPECT_EQ(index.timeBase,
              (motrack::FrameTimeBase{.numerator = clip.timeBase.numerator,
                                      .denominator = clip.timeBase.denominator,
                                      .precisionNumerator = clip.precision.numerator,
                                      .precisionDenominator = clip.precision.denominator}));
    EXPECT_EQ(index.derivedTimes, clip.lastTimeDerived ? 1 : 0);
    EXPECT_TRUE(index.untimedFrames.empty());
    EXPECT_TRUE(index.knownTimes.empty());
    EXPECT_FALSE(index.cut.has_value());
}

TEST(MediaMatrix, IndexesEveryFrameTimeWithItsTimeBaseAndPrecision)
{
    for (const auto& clip : clips())
    {
        SCOPED_TRACE(clip.file);
        if (clip.issue == 0)
            expectIndexedTimes(clip);
        else
            EXPECT_EQ(indexOf(fixture(clip.file)).frameCount, static_cast<int>(clip.ticks.size())); // Every frame, without times.
    }
}

// ---------------------------------------------------------------------------------------------------------
// Frames the decoder leaves without a timestamp (#414).
// ---------------------------------------------------------------------------------------------------------

/// What a clock makes of frames given as {decoder timestamp or nothing, duration}: each frame's timestamp, which
/// of them it derived, and which contradict the derived ones directly before them.
struct Shown
{
    std::optional<std::int64_t> ticks;
    std::int64_t duration = 0;
};

struct Clocked
{
    std::vector<std::optional<std::int64_t>> ticks;
    std::vector<bool> derived;
    std::vector<bool> contradicts;
};

Clocked clocked(const std::vector<Shown>& frames, motrack::PresentationClock clock = {})
{
    Clocked result;
    for (const auto& frame : frames)
    {
        const auto stamp = clock.next(frame.ticks, frame.duration);
        result.ticks.push_back(stamp.ticks);
        result.derived.push_back(stamp.derived);
        result.contradicts.push_back(stamp.contradictsDerived);
    }
    return result;
}

using Ticks = std::vector<std::optional<std::int64_t>>;
constexpr std::nullopt_t UNSTAMPED = std::nullopt;

TEST(PresentationClock, KeepsEveryDecoderTimestampWhateverTheDurationsSay)
{
    const auto result = clocked({{.ticks = 0, .duration = 10},
                                 {.ticks = 10, .duration = 99},
                                 {.ticks = 25, .duration = 0},
                                 {.ticks = 30, .duration = -5},
                                 {.ticks = 7, .duration = 1}});
    EXPECT_EQ(result.ticks, (Ticks{0, 10, 25, 30, 7}));
    EXPECT_EQ(result.derived, (std::vector<bool>{false, false, false, false, false}));
}

TEST(PresentationClock, ShowsAnUnstampedFrameWhenThePreviousFrameEnds)
{
    // At the end, as a decoder flushes it: an AVI's ticks and a program stream's frame periods.
    auto result = clocked(
        {{.ticks = 1, .duration = 1}, {.ticks = 2, .duration = 1}, {.ticks = 3, .duration = 1}, {.ticks = UNSTAMPED, .duration = 1}});
    EXPECT_EQ(result.ticks, (Ticks{1, 2, 3, 4}));
    EXPECT_EQ(result.derived, (std::vector<bool>{false, false, false, true}));
    // In the middle; the stamped frame after it then confirms the cadence for the next unstamped one.
    result = clocked({{.ticks = 0, .duration = 3003},
                      {.ticks = 3003, .duration = 3003},
                      {.ticks = UNSTAMPED, .duration = 3003},
                      {.ticks = 9009, .duration = 3003},
                      {.ticks = UNSTAMPED, .duration = 3003}});
    EXPECT_EQ(result.ticks, (Ticks{0, 3003, 6006, 9009, 12012}));
    EXPECT_EQ(result.derived, (std::vector<bool>{false, false, true, false, true}));
    // Several in a row, each lasting as long as it says: the durations need not be equal.
    result = clocked({{.ticks = 0, .duration = 20},
                      {.ticks = 20, .duration = 21},
                      {.ticks = UNSTAMPED, .duration = 19},
                      {.ticks = UNSTAMPED, .duration = 7},
                      {.ticks = UNSTAMPED, .duration = 5}});
    EXPECT_EQ(result.ticks, (Ticks{0, 20, 41, 60, 67}));
    EXPECT_EQ(result.derived, (std::vector<bool>{false, false, true, true, true}));
}

TEST(PresentationClock, LeavesAFrameUntimedRatherThanAssumeItsTime)
{
    // The first frame: there is no previous frame, and a later one never stamps an earlier one.
    EXPECT_EQ(clocked({{.ticks = UNSTAMPED, .duration = 5}, {.ticks = 5, .duration = 5}, {.ticks = 10, .duration = 5}}).ticks,
              (Ticks{UNSTAMPED, 5, 10}));
    // One frame before it: its duration has not been seen to hold.
    EXPECT_EQ(clocked({{.ticks = 0, .duration = 5}, {.ticks = UNSTAMPED, .duration = 5}}).ticks, (Ticks{0, UNSTAMPED}));
    // The previous frame did not start where its predecessor ended, so the durations are not exact here.
    EXPECT_EQ(clocked({{.ticks = 0, .duration = 5}, {.ticks = 7, .duration = 5}, {.ticks = UNSTAMPED, .duration = 5}}).ticks,
              (Ticks{0, 7, UNSTAMPED}));
    // The previous frame has no duration, or a senseless one.
    EXPECT_EQ(clocked({{.ticks = 0, .duration = 5}, {.ticks = 5, .duration = 0}, {.ticks = UNSTAMPED, .duration = 5}}).ticks,
              (Ticks{0, 5, UNSTAMPED}));
    EXPECT_EQ(clocked({{.ticks = 0, .duration = 5}, {.ticks = 5, .duration = -5}, {.ticks = UNSTAMPED, .duration = 5}}).ticks,
              (Ticks{0, 5, UNSTAMPED}));
    // The end of the previous frame is not a representable timestamp.
    constexpr auto LARGEST = std::numeric_limits<std::int64_t>::max();
    EXPECT_EQ(
        clocked({{.ticks = LARGEST - 7, .duration = 5}, {.ticks = LARGEST - 2, .duration = 5}, {.ticks = UNSTAMPED, .duration = 5}}).ticks,
        (Ticks{LARGEST - 7, LARGEST - 2, UNSTAMPED}));
    // An untimed frame gives the next unstamped frame nothing to start from; timestamps that resume do.
    const auto result = clocked({{.ticks = 0, .duration = 5},
                                 {.ticks = UNSTAMPED, .duration = 5},
                                 {.ticks = UNSTAMPED, .duration = 5},
                                 {.ticks = 100, .duration = 5},
                                 {.ticks = 105, .duration = 5},
                                 {.ticks = UNSTAMPED, .duration = 5}});
    EXPECT_EQ(result.ticks, (Ticks{0, UNSTAMPED, UNSTAMPED, 100, 105, 110}));
    EXPECT_EQ(result.derived, (std::vector<bool>{false, false, false, false, false, true}));
}

TEST(PresentationClock, ReportsATimestampThatContradictsTheDerivedOnesBeforeIt)
{
    // The frame after the derived one starts where it ends, so the derived time holds.
    EXPECT_EQ(clocked({{.ticks = 0, .duration = 40},
                       {.ticks = 40, .duration = 40},
                       {.ticks = UNSTAMPED, .duration = 40},
                       {.ticks = 120, .duration = 40}})
                  .contradicts,
              (std::vector<bool>{false, false, false, false}));
    // Frames are missing, before or after the unstamped one: it may be shown at 80, 120 or 160. Only the first
    // stamped frame after the derived ones reports it.
    auto result = clocked({{.ticks = 0, .duration = 40},
                           {.ticks = 40, .duration = 40},
                           {.ticks = UNSTAMPED, .duration = 40},
                           {.ticks = UNSTAMPED, .duration = 40},
                           {.ticks = 240, .duration = 40},
                           {.ticks = 300, .duration = 40}});
    EXPECT_EQ(result.derived, (std::vector<bool>{false, false, true, true, false, false}));
    EXPECT_EQ(result.contradicts, (std::vector<bool>{false, false, false, false, true, false}));
    EXPECT_EQ(result.ticks.at(4), 240);
    // It starts before they end.
    EXPECT_TRUE(clocked({{.ticks = 0, .duration = 40},
                         {.ticks = 40, .duration = 40},
                         {.ticks = UNSTAMPED, .duration = 40},
                         {.ticks = 100, .duration = 40}})
                    .contradicts.back());
    // The derived frame has no duration, so nothing confirms its time.
    EXPECT_TRUE(clocked({{.ticks = 0, .duration = 40},
                         {.ticks = 40, .duration = 40},
                         {.ticks = UNSTAMPED, .duration = 0},
                         {.ticks = 120, .duration = 40}})
                    .contradicts.back());
    // A gap between the decoder's own timestamps contradicts nothing.
    EXPECT_FALSE(clocked({{.ticks = 0, .duration = 40}, {.ticks = 40, .duration = 40}, {.ticks = 200, .duration = 40}}).contradicts.back());
    // Nor does a timestamp after a reset, as after a seek.
    motrack::PresentationClock clock;
    EXPECT_EQ(clock.next(0, 40).ticks, 0);
    EXPECT_EQ(clock.next(40, 40).ticks, 40);
    EXPECT_TRUE(clock.next(UNSTAMPED, 40).derived);
    clock.reset();
    EXPECT_FALSE(clock.next(500, 40).contradictsDerived);
}

/// What the index makes of frames timed in milliseconds. `derived` and `contradicts` are what the clock reported.
struct Added
{
    std::optional<std::int64_t> time;
    bool derived = false;
    bool contradicts = false;
};

motrack::MovieIndex built(const std::vector<Added>& frames)
{
    motrack::detail::MovieIndexBuilder builder({.numerator = 1, .denominator = 1000});
    std::uint64_t ordinal = 0;
    for (const auto& frame : frames)
    {
        builder.add({.ordinal = ordinal++,
                     .presentationTime =
                         frame.time ? std::optional<std::chrono::nanoseconds>(std::chrono::milliseconds(*frame.time)) : std::nullopt,
                     .presentationTicks = frame.time,
                     .timeDerived = frame.derived,
                     .contradictsDerived = frame.contradicts,
                     .image = {}});
    }
    EXPECT_EQ(builder.frameCount(), static_cast<int>(frames.size()));
    return builder.finish();
}

/// The index has every time, in milliseconds, and `derived` of them are derived.
void expectComplete(const motrack::MovieIndex& index, const std::vector<std::int64_t>& times, int derived)
{
    std::vector<std::chrono::nanoseconds> expected;
    expected.reserve(times.size());
    for (const auto time : times)
        expected.emplace_back(std::chrono::milliseconds(time));
    EXPECT_EQ(index.presentationTimes, expected);
    EXPECT_EQ(index.frameTimes.size(), times.size());
    EXPECT_EQ(index.derivedTimes, derived);
    EXPECT_TRUE(index.untimedFrames.empty());
    EXPECT_TRUE(index.knownTimes.empty());
    EXPECT_TRUE(index.timeBase.known());
}

/// The index has no complete series, only these times in milliseconds; the other frames are untimed.
void expectPartial(const motrack::MovieIndex& index, const std::vector<std::optional<std::int64_t>>& times, int derived)
{
    std::vector<std::optional<std::chrono::nanoseconds>> expected;
    std::vector<int> untimed;
    expected.reserve(times.size());
    for (const auto& time : times)
    {
        if (!time)
            untimed.push_back(static_cast<int>(expected.size()));
        expected.push_back(time ? std::optional<std::chrono::nanoseconds>(std::chrono::milliseconds(*time)) : std::nullopt);
    }
    EXPECT_EQ(index.knownTimes, expected);
    EXPECT_EQ(index.untimedFrames, untimed);
    EXPECT_EQ(index.derivedTimes, derived);
    EXPECT_TRUE(index.frameTimes.empty());
    EXPECT_TRUE(index.presentationTimes.empty());
    EXPECT_FALSE(index.timeBase.known());
}

TEST(MovieIndexBuilder, KeepsOneUncheckedDerivedTimeAtTheEnd)
{
    expectComplete(built({{.time = 0}, {.time = 40}, {.time = 80, .derived = true}}), {0, 40, 80}, 1);
    // An earlier run that a timestamp confirmed does not count towards the limit.
    expectComplete(built({{.time = 0},
                          {.time = 40},
                          {.time = 80, .derived = true},
                          {.time = 120, .derived = true},
                          {.time = 160},
                          {.time = 200, .derived = true}}),
                   {0, 40, 80, 120, 160, 200},
                   3);
}

TEST(MovieIndexBuilder, WithdrawsALongerUncheckedRunAtTheEnd)
{
    expectPartial(built({{.time = 0}, {.time = 40}, {.time = 80, .derived = true}, {.time = 120, .derived = true}}),
                  {0, 40, std::nullopt, std::nullopt},
                  0);
    // The confirmed run before it keeps its times.
    expectPartial(built({{.time = 0},
                         {.time = 40},
                         {.time = 80, .derived = true},
                         {.time = 120},
                         {.time = 160, .derived = true},
                         {.time = 200, .derived = true}}),
                  {0, 40, 80, 120, std::nullopt, std::nullopt},
                  1);
}

TEST(MovieIndexBuilder, KeepsARunOfAnyLengthThatTheNextTimestampConfirms)
{
    expectComplete(
        built({{.time = 0}, {.time = 40}, {.time = 80, .derived = true}, {.time = 120, .derived = true}, {.time = 160}, {.time = 200}}),
        {0, 40, 80, 120, 160, 200},
        2);
}

TEST(MovieIndexBuilder, WithdrawsARunThatAnUntimedFrameEnds)
{
    // 70 is earlier than the withdrawn 80 but later than every time that is kept, so the times are in order.
    expectPartial(
        built({{.time = 0}, {.time = 40}, {.time = 80, .derived = true}, {}, {.time = 70}}), {0, 40, std::nullopt, std::nullopt, 70}, 0);
}

TEST(MovieIndexBuilder, WithdrawsAContradictedRunAfterAnUntimedFrame)
{
    // The same for 110, which is earlier than the withdrawn 130, with a frame that was untimed before the run.
    expectPartial(built({{},
                         {.time = 10},
                         {.time = 50},
                         {.time = 90, .derived = true},
                         {.time = 130, .derived = true},
                         {.time = 110, .contradicts = true},
                         {.time = 150}}),
                  {std::nullopt, 10, 50, std::nullopt, std::nullopt, 110, 150},
                  0);
}

TEST(MovieIndexBuilder, KeepsNoTimesThatAreOutOfOrder)
{
    const auto expectNothing = [](const motrack::MovieIndex& index, int frames)
    {
        EXPECT_EQ(index.frameCount, frames);
        EXPECT_TRUE(index.frameTimes.empty());
        EXPECT_TRUE(index.presentationTimes.empty());
        EXPECT_TRUE(index.untimedFrames.empty());
        EXPECT_TRUE(index.knownTimes.empty());
        EXPECT_EQ(index.derivedTimes, 0);
        EXPECT_FALSE(index.timeBase.known());
    };
    // The timestamp is earlier than the run and than the last time before it.
    expectNothing(built({{.time = 0}, {.time = 40}, {.time = 80, .derived = true}, {.time = 30, .contradicts = true}, {.time = 200}}), 5);
    // Derived times at the end, after times that were already out of order, and a run that was open when they were.
    expectNothing(built({{.time = 0}, {.time = 0}, {.time = 40, .derived = true}, {.time = 80, .derived = true}}), 4);
    expectNothing(built({{.time = 0}, {.time = 40, .derived = true}, {.time = 80, .derived = true}, {.time = 80}}), 4);
}

/// The index of frames with these stored times and the times that FFmpeg made of them, in milliseconds.
motrack::MovieIndex
builtFromStored(const std::vector<std::optional<std::int64_t>>& stored, const std::vector<std::int64_t>& guessed, std::uint64_t packets)
{
    motrack::detail::MovieIndexBuilder builder({.numerator = 1, .denominator = 1000});
    for (std::size_t number = 0; number < stored.size(); ++number)
        builder.add({.ordinal = number,
                     .presentationTime = std::chrono::milliseconds(guessed.at(number)),
                     .presentationTicks = guessed.at(number),
                     .storedTicks = stored[number],
                     .image = {}});
    return builder.finish(packets);
}

// Some programs write the time at which a frame is decoded into both fields (#460).
TEST(MovieIndexBuilder, GivesTimesOfDecodingToTheFramesInTheOrderInWhichTheyAreShown)
{
    const std::vector<std::optional<std::int64_t>> stored{0, 66, 33, 133, 100, 166};
    const std::vector<std::int64_t> late{0, 33, 66, 133, 166, 200};
    for (const auto& guessed : {late, std::vector<std::int64_t>{0, 66, 33, 133, 100, 166}})
    {
        const auto index = builtFromStored(stored, guessed, 6);
        EXPECT_EQ(index.storedTimes, motrack::StoredTimes::Reordered);
        ASSERT_EQ(index.frameTimes.size(), 6U);
        const std::vector<double> expected{0.0, 0.033, 0.066, 0.1, 0.133, 0.166};
        for (std::size_t number = 0; number < expected.size(); ++number)
            EXPECT_DOUBLE_EQ(index.frameTimes[number], expected[number]) << number;
        EXPECT_TRUE(index.presentationTimes.empty()); // The reader never returns these times.
        EXPECT_TRUE(index.timeBase.known());
    }
    // They start at any time.
    const auto later = builtFromStored({-40, 40, 0, 80}, {-40, 0, 40, 80}, 4);
    EXPECT_EQ(later.storedTimes, motrack::StoredTimes::Reordered);
    EXPECT_EQ(later.frameTimes, (std::vector<double>{0.0, 0.04, 0.08, 0.12}));
}

TEST(MovieIndexBuilder, KeepsNoTimeIfTheStoredOnesGoBackAndNothingShowsTheRightOnes)
{
    const auto expectRefused = [](const motrack::MovieIndex& index)
    {
        EXPECT_EQ(index.storedTimes, motrack::StoredTimes::Refused);
        EXPECT_EQ(index.frameCount, 4);
        EXPECT_TRUE(index.frameTimes.empty());
        EXPECT_TRUE(index.presentationTimes.empty());
        EXPECT_TRUE(index.knownTimes.empty());
        EXPECT_FALSE(index.timeBase.known());
    };
    const std::vector<std::int64_t> increasing{0, 40, 80, 120};
    expectRefused(builtFromStored({0, 80, 40, 120}, increasing, 0)); // They also go back in the file.
    expectRefused(builtFromStored({0, 80, 40, 160}, increasing, 4)); // A gap: nobody knows between which frames.
    expectRefused(builtFromStored({0, 80, 40, 80}, increasing, 4));  // Two frames with the same time.
    expectRefused(builtFromStored({0, 3, 1, 5}, increasing, 4));     // Steps of 1 and 2 ticks are not the same.
    expectRefused(builtFromStored({0, 80, 40, std::nullopt}, increasing, 4));
    expectRefused(builtFromStored({std::nullopt, 80, 40, 120}, increasing, 4)); // Also after a frame without one.
    expectRefused(builtFromStored({0, 40, 40, 80}, {0, 40, 40, 80}, 4));        // Repeated, but in the right order.
    expectRefused(builtFromStored({20, 20, 40, 60}, increasing, 0));            // FFmpeg's guess hides it (#463).
    expectRefused(builtFromStored({20, std::nullopt, 20, 60}, increasing, 0));
    expectRefused(builtFromStored({0, std::nullopt, 80, 120}, {0, 40, 81, 120}, 0)); // Changed, although they increase.
}

// An edit list hides the first two frames of 0 3 1 2 6 4 5 (the number shown, in the order stored). The other times are still
// evenly spaced, but frame 3 is missing between 2 and 4.
TEST(MovieIndexBuilder, KeepsNoTimeIfAFrameOfTheFileIsNotShown)
{
    const auto index = builtFromStored({2, 3, 5, 6, 4}, {0, 1, 2, 3, 4}, 7);
    EXPECT_EQ(index.storedTimes, motrack::StoredTimes::Refused);
    EXPECT_TRUE(index.frameTimes.empty());
    EXPECT_EQ(builtFromStored({2, 3, 5, 6, 4}, {0, 1, 2, 3, 4}, 5).storedTimes, motrack::StoredTimes::Reordered);
}

TEST(MovieIndexBuilder, ChangesNoStoredTimesThatIncrease)
{
    const auto index = builtFromStored({0, 40, 90, 120}, {0, 40, 90, 120}, 4);
    EXPECT_EQ(index.storedTimes, motrack::StoredTimes::Used);
    EXPECT_EQ(index.frameTimes, (std::vector<double>{0.0, 0.04, 0.09, 0.12}));
    EXPECT_EQ(index.presentationTimes.size(), 4U);
}

TEST(PresentationClock, ForgetsTheEarlierFramesWhenReset)
{
    motrack::PresentationClock clock;
    EXPECT_EQ(clock.next(0, 5).ticks, 0);
    EXPECT_EQ(clock.next(5, 5).ticks, 5);
    clock.reset();
    EXPECT_FALSE(clock.next(UNSTAMPED, 5).ticks.has_value());
    // The frames before the reset do not vouch for the durations after it either.
    EXPECT_EQ(clock.next(20, 5).ticks, 20);
    EXPECT_FALSE(clock.next(UNSTAMPED, 5).ticks.has_value());
}

const Recipe& recipeOf(std::string_view file)
{
    const auto found = std::ranges::find_if(recipes(), [file](const Recipe& recipe) { return file == recipe.file; });
    if (found == recipes().end())
        throw std::runtime_error("No recipe has this file name.");
    return *found;
}

const Clip& clipOf(std::string_view file)
{
    const auto found = std::ranges::find_if(clips(), [file](const Clip& clip) { return file == clip.file; });
    if (found == clips().end())
        throw std::runtime_error("No clip has this file name.");
    return *found;
}

/// The frame times of a clip as its recipe authored them: seconds from the first frame, from the generator's
/// frame times and time base alone.
void expectAuthoredFrameTimes(const Clip& clip)
{
    const auto& recipe = recipeOf(clip.file);
    const auto index = indexOf(fixture(clip.file));
    ASSERT_EQ(index.frameTimes.size(), recipe.ticks.size());
    for (std::size_t number = 0; number < recipe.ticks.size(); ++number)
    {
        const auto authored = static_cast<double>((recipe.ticks.at(number) - recipe.ticks.front()) * recipe.timeBase.num) /
                              static_cast<double>(recipe.timeBase.den);
        // The index keeps whole nanoseconds.
        EXPECT_NEAR(index.frameTimes.at(number), authored, 1e-9) << number;
    }
    EXPECT_EQ(index.derivedTimes, 1);
}

// The clips of #414: B-frames in AVI and MPEG program streams. FFmpeg's decoder returns their last frame only
// when it is flushed and has no timestamp for it, and the index used to drop every frame time for that.
TEST(MediaMatrix, TimesTheLastFrameThatTheDecoderLeavesUnstamped)
{
    int checked = 0;
    for (const auto& clip : clips())
    {
        if (!clip.lastTimeDerived)
            continue;
        SCOPED_TRACE(clip.file);
        ++checked;
        expectAuthoredFrameTimes(clip);
    }
    EXPECT_EQ(checked, 3);
}

constexpr qsizetype PES_HEADER_BYTES = 9;

unsigned char byteAt(const QByteArray& bytes, qsizetype at)
{
    return static_cast<unsigned char>(bytes.at(at));
}

/// Where the video PES packets start: the start code prefix, stream 0xE0, and the marker bits of an MPEG-2 PES
/// header.
std::vector<qsizetype> videoPesPackets(const QByteArray& bytes)
{
    std::vector<qsizetype> packets;
    for (qsizetype at = 0; at + PES_HEADER_BYTES <= bytes.size(); ++at)
    {
        if (byteAt(bytes, at) == 0 && byteAt(bytes, at + 1) == 0 && byteAt(bytes, at + 2) == 1 && byteAt(bytes, at + 3) == 0xE0 &&
            (byteAt(bytes, at + 6) & 0xC0) == 0x80)
            packets.push_back(at);
    }
    return packets;
}

/// A transport stream clip in which the PES packets of the frames from `first` up to, not including, `end` no
/// longer carry timestamps: the two bits that announce them are cleared and their bytes become stuffing, which
/// the standard allows. The pictures are untouched.
QByteArray withoutPesTimestamps(QByteArray bytes, std::size_t first, std::size_t end)
{
    const auto packets = videoPesPackets(bytes);
    if (packets.size() != 8 || end > packets.size())
        return {}; // One packet a frame, or the clip is not what this expects.
    for (std::size_t number = first; number < end; ++number)
    {
        const auto at = packets.at(number);
        const qsizetype optional = byteAt(bytes, at + 8);
        bytes[at + 7] = static_cast<char>(byteAt(bytes, at + 7) & 0x3F);
        for (qsizetype offset = 0; offset < optional && at + PES_HEADER_BYTES + offset < bytes.size(); ++offset)
            bytes[at + PES_HEADER_BYTES + offset] = static_cast<char>(0xFF);
    }
    return bytes;
}

/// The same for one frame of a clip, or for every frame when `frame` is negative.
QByteArray withoutPesTimestamps(const char* file, int frame)
{
    const auto first = frame < 0 ? std::size_t{0} : static_cast<std::size_t>(frame);
    return withoutPesTimestamps(fixtureBytes(file), first, frame < 0 ? std::size_t{8} : first + 1);
}

/// Moves the timestamp at `field` in a PES header by `ticks` of the 90 kHz clock, unless the bytes end inside it. A
/// timestamp is 33 bits in five bytes: four bits that say which it is, then 3, 15 and 15 bits, each followed by a
/// marker bit.
bool movePesTimestamp(QByteArray& bytes, qsizetype field, std::int64_t ticks)
{
    if (field + 5 > bytes.size())
        return false;
    const auto part = [&bytes, field](qsizetype offset)
    {
        return static_cast<std::int64_t>(byteAt(bytes, field + offset));
    };
    const auto value = (((part(0) >> 1) & 0x07) << 30) | (part(1) << 22) | ((part(2) >> 1) << 15) | (part(3) << 7) | (part(4) >> 1);
    const auto moved = value + ticks;
    bytes[field] = static_cast<char>((part(0) & 0xF1) | ((moved >> 29) & 0x0E));
    bytes[field + 1] = static_cast<char>((moved >> 22) & 0xFF);
    bytes[field + 2] = static_cast<char>(((moved >> 14) & 0xFE) | 1);
    bytes[field + 3] = static_cast<char>((moved >> 7) & 0xFF);
    bytes[field + 4] = static_cast<char>(((moved << 1) & 0xFE) | 1);
    return true;
}

/// Moves the timestamps of the PES packets from number `first` on by `ticks` of the 90 kHz clock.
QByteArray withLaterPesTimestampsMoved(QByteArray bytes, std::size_t first, std::int64_t ticks)
{
    const auto packets = videoPesPackets(bytes);
    for (std::size_t number = first; number < packets.size(); ++number)
    {
        const auto at = packets.at(number);
        const int announced = byteAt(bytes, at + 7) >> 6; // 2: a presentation time; 3: a decoding time as well.
        const qsizetype timestamps = announced == 3 ? 2 : announced == 2 ? 1 : 0;
        for (qsizetype which = 0; which < timestamps; ++which)
        {
            if (!movePesTimestamp(bytes, at + PES_HEADER_BYTES + (which * 5), ticks))
                return {};
        }
    }
    return bytes;
}

/// Moves only the presentation time, which comes first, of PES packet `number`.
QByteArray withPresentationTimeMoved(QByteArray bytes, std::size_t number, std::int64_t ticks)
{
    const auto packets = videoPesPackets(bytes);
    if (number >= packets.size() || (byteAt(bytes, packets.at(number) + 7) & 0x80) == 0 ||
        !movePesTimestamp(bytes, packets.at(number) + PES_HEADER_BYTES, ticks))
        return {};
    return bytes;
}

/// Shows the MPEG-2 picture in PES packet `number` for two or three frame periods instead of one. That is what
/// repeat_first_field means in a progressive sequence, such as the clip's, and three with top_field_first as well.
QByteArray withRepeatedPicture(QByteArray bytes, std::size_t number, std::int64_t periods)
{
    constexpr qsizetype FLAGS = 7; // After the start of the picture coding extension, whose ID (8) is at 4.
    constexpr int TOP_FIELD_FIRST = 0x80;
    constexpr int REPEAT_FIRST_FIELD = 0x02;
    const auto packets = videoPesPackets(bytes);
    const auto extension = number < packets.size() ? bytes.indexOf(QByteArray::fromHex("000001b5"), packets.at(number)) : -1;
    if (extension < 0 || extension + FLAGS >= bytes.size() || (byteAt(bytes, extension + 4) & 0xF0) != 0x80)
        return {};
    const int flags = REPEAT_FIRST_FIELD | (periods == 3 ? TOP_FIELD_FIRST : 0);
    bytes[extension + FLAGS] = static_cast<char>(byteAt(bytes, extension + FLAGS) | flags);
    return bytes;
}

constexpr const char* TRANSPORT_CLIP = "h264-ts.ts";

void expectDerivedTimeInTransportStream(const QTemporaryDir& directory, int unstamped)
{
    const auto& clip = clipOf(TRANSPORT_CLIP);
    const auto path =
        writeFile(directory, QString::fromUtf8("frame-%1-unstamped.ts").arg(unstamped), withoutPesTimestamps(TRANSPORT_CLIP, unstamped));
    ASSERT_FALSE(path.isEmpty());
    // Removing a timestamp does not change when the frame is shown: the times are still the clip's.
    const auto index = indexOf(path);
    ASSERT_EQ(index.frameCount, 8);
    ASSERT_EQ(index.presentationTimes.size(), 8U);
    ASSERT_EQ(index.frameTimes.size(), 8U);
    const auto first = exactTime(clip.ticks.front(), clip.timeBase);
    for (std::size_t number = 0; number < 8; ++number)
    {
        const auto time = exactTime(clip.ticks.at(number), clip.timeBase);
        EXPECT_EQ(index.presentationTimes.at(number), time) << number;
        EXPECT_NEAR(index.frameTimes.at(number), seconds(time - first), 1e-12) << number;
    }
    EXPECT_EQ(index.derivedTimes, 1);
    EXPECT_TRUE(index.untimedFrames.empty());
    EXPECT_EQ(index.timeBase, indexOf(fixture(TRANSPORT_CLIP)).timeBase);
    motrack::VideoReader reader(path);
    for (int number = 0; number < 8; ++number)
    {
        const auto frame = reader.readNext();
        ASSERT_TRUE(frame.has_value());
        EXPECT_EQ(frame->timeDerived, number == unstamped) << number;
        EXPECT_EQ(shownNumber(frame->image, clip.block, clip.turn), number);
    }
}

TEST(MediaMatrix, TimesAFrameWhoseTimestampIsMissingInTheMiddleOrAtTheEnd)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    for (const int unstamped : {3, 7})
    {
        SCOPED_TRACE(unstamped);
        expectDerivedTimeInTransportStream(temporary, unstamped);
    }
}

// Two frames in a row, and the next timestamp is exactly where they end.
TEST(MediaMatrix, TimesSeveralFramesThatTheNextTimestampConfirms)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto& clip = clipOf(TRANSPORT_CLIP);
    const auto path = writeFile(temporary, "two-unstamped.ts", withoutPesTimestamps(fixtureBytes(TRANSPORT_CLIP), 3, 5));
    ASSERT_FALSE(path.isEmpty());
    const auto index = indexOf(path);
    ASSERT_EQ(index.presentationTimes.size(), 8U);
    for (std::size_t number = 0; number < 8; ++number)
        EXPECT_EQ(index.presentationTimes.at(number), exactTime(clip.ticks.at(number), clip.timeBase)) << number;
    EXPECT_EQ(index.derivedTimes, 2);
    EXPECT_TRUE(index.untimedFrames.empty());
}

// The timestamps stop before the end of the stream, so nothing checks the times of the frames after them. With
// the timestamps that show a gap gone, a movie with the gap is the same file as one without it.
TEST(MediaMatrix, LeavesSeveralUnstampedFramesAtTheEndUntimed)
{
    constexpr std::int64_t GAP = 9000; // 0.1 s of the 90 kHz clock.
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto& clip = clipOf(TRANSPORT_CLIP);
    for (const std::size_t first : {std::size_t{3}, std::size_t{6}})
    {
        SCOPED_TRACE(first);
        const auto bytes = withoutPesTimestamps(fixtureBytes(TRANSPORT_CLIP), first, 8);
        const auto moved = withLaterPesTimestampsMoved(fixtureBytes(TRANSPORT_CLIP), first, GAP);
        ASSERT_NE(moved, fixtureBytes(TRANSPORT_CLIP));
        ASSERT_EQ(withoutPesTimestamps(moved, first, 8), bytes);
        const auto path = writeFile(temporary, QString::fromUtf8("unstamped-from-%1.ts").arg(first), bytes);
        ASSERT_FALSE(path.isEmpty());
        const auto index = indexOf(path);
        EXPECT_EQ(index.frameCount, 8);
        EXPECT_TRUE(index.frameTimes.empty());
        EXPECT_TRUE(index.presentationTimes.empty());
        EXPECT_EQ(index.derivedTimes, 0);
        EXPECT_EQ(index.untimedFrames.size(), 8 - first);
        ASSERT_EQ(index.knownTimes.size(), 8U);
        for (std::size_t number = 0; number < 8; ++number)
        {
            const auto expected = number < first ? std::optional(exactTime(clip.ticks.at(number), clip.timeBase)) : std::nullopt;
            EXPECT_EQ(index.knownTimes.at(number), expected) << number;
        }
    }
}

// Frame 3 has no timestamp and the frames after it start later than it would end, as where frames are missing.
// Nothing says on which side of the gap frame 3 is shown, so its time is not known.
TEST(MediaMatrix, WithdrawsADerivedTimeThatTheNextTimestampContradicts)
{
    constexpr int UNTIMED = 3;
    constexpr std::int64_t GAP = 9000; // 0.1 s of the 90 kHz clock, longer than a frame of the clip.
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto& clip = clipOf(TRANSPORT_CLIP);
    const auto path =
        writeFile(temporary,
                  "gap-after-unstamped.ts",
                  withLaterPesTimestampsMoved(withoutPesTimestamps(TRANSPORT_CLIP, UNTIMED), static_cast<std::size_t>(UNTIMED) + 1, GAP));
    ASSERT_FALSE(path.isEmpty());
    const auto index = indexOf(path);
    EXPECT_EQ(index.frameCount, 8);
    EXPECT_EQ(index.untimedFrames, (std::vector<int>{UNTIMED}));
    EXPECT_EQ(index.derivedTimes, 0);
    EXPECT_TRUE(index.frameTimes.empty());
    EXPECT_TRUE(index.presentationTimes.empty());
    EXPECT_FALSE(index.timeBase.known());
    ASSERT_EQ(index.knownTimes.size(), 8U);
    for (int number = 0; number < 8; ++number)
    {
        const auto at = static_cast<std::size_t>(number);
        const auto expected = number == UNTIMED ? std::optional<std::chrono::nanoseconds>()
                                                : std::optional(exactTime(clip.ticks.at(at) + (number > UNTIMED ? GAP : 0), clip.timeBase));
        EXPECT_EQ(index.knownTimes.at(at), expected) << number;
    }
    // The reader has already returned the derived time when it finds the contradiction, and says so then.
    motrack::VideoReader reader(path);
    for (int number = 0; number < 8; ++number)
    {
        const auto frame = reader.readNext();
        ASSERT_TRUE(frame.has_value());
        EXPECT_EQ(frame->timeDerived, number == UNTIMED) << number;
        EXPECT_EQ(frame->contradictsDerived, number == UNTIMED + 1) << number;
        EXPECT_EQ(shownNumber(frame->image, clip.block, clip.turn), number);
    }
}

// The first frame has no previous frame to end, so its time cannot be determined. It is reported as untimed and
// the other frames keep their times; nothing is assumed for it.
TEST(MediaMatrix, ReportsAnUntimedFirstFrameAndKeepsTheTimesOfTheOthers)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto& clip = clipOf(TRANSPORT_CLIP);
    const auto path = writeFile(temporary, "first-frame-unstamped.ts", withoutPesTimestamps(TRANSPORT_CLIP, 0));
    ASSERT_FALSE(path.isEmpty());
    const auto index = indexOf(path);
    EXPECT_EQ(index.frameCount, 8);
    EXPECT_EQ(index.untimedFrames, (std::vector<int>{0}));
    ASSERT_EQ(index.knownTimes.size(), 8U);
    EXPECT_FALSE(index.knownTimes.front().has_value());
    for (std::size_t number = 1; number < 8; ++number)
        EXPECT_EQ(index.knownTimes.at(number), exactTime(clip.ticks.at(number), clip.timeBase)) << number;
    EXPECT_EQ(index.derivedTimes, 0);
    // A document has a time for every frame or for none, so the complete series is empty.
    EXPECT_TRUE(index.frameTimes.empty());
    EXPECT_TRUE(index.presentationTimes.empty());
    EXPECT_FALSE(index.timeBase.known());
    // The frames are all there, in order.
    motrack::VideoReader reader(path);
    for (int number = 0; number < 8; ++number)
    {
        const auto frame = reader.readNext();
        ASSERT_TRUE(frame.has_value());
        EXPECT_EQ(frame->presentationTime.has_value(), number > 0) << number;
        EXPECT_FALSE(frame->timeDerived);
        EXPECT_EQ(shownNumber(frame->image, clip.block, clip.turn), number);
    }
}

TEST(MediaMatrix, ReportsEveryFrameAsUntimedWhenTheStreamHasNoTimestamps)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = writeFile(temporary, "no-timestamps.ts", withoutPesTimestamps(TRANSPORT_CLIP, -1));
    ASSERT_FALSE(path.isEmpty());
    const auto index = indexOf(path);
    EXPECT_EQ(index.frameCount, 8);
    EXPECT_EQ(index.untimedFrames, (std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7}));
    EXPECT_EQ(index.knownTimes, (std::vector<std::optional<std::chrono::nanoseconds>>(8)));
    EXPECT_TRUE(index.frameTimes.empty());
    EXPECT_TRUE(index.presentationTimes.empty());
    EXPECT_FALSE(index.timeBase.known());
}

TEST(MediaMatrix, KeepsTheStoredPictureWhenAskedForTheEncodedOrientation)
{
    int turned = 0;
    for (const auto& clip : clips())
    {
        if (clip.turn == Turn::None)
            continue;
        SCOPED_TRACE(clip.file);
        ++turned;
        motrack::VideoReader reader(fixture(clip.file), motrack::VideoOrientation::Encoded);
        const auto frame = reader.readNext();
        if (!frame)
        {
            ADD_FAILURE() << "The clip has no first frame.";
            continue;
        }
        EXPECT_EQ(frame->image.size(), displayedSize(clip.block, Turn::None));
        if (frame->image.size() == displayedSize(clip.block, Turn::None))
            EXPECT_LE(worstDifference(frame->image, clip.block, Turn::None, 0), clip.tolerance);
    }
    EXPECT_EQ(turned, 3); // A quarter, a half and three quarters of a turn.
}

/// Seeks as the movie worker does: to the frame's own time, then forward to the frame with exactly that time.
/// Returns whether the seek landed, that is, whether a frame with that time came and was checked. When it does
/// not land, the worker decodes from the first frame instead.
bool seekLands(const Clip& clip, std::size_t target)
{
    motrack::VideoReader reader(fixture(clip.file));
    const auto time = exactTime(clip.ticks.at(target), clip.timeBase);
    if (!reader.seekTo(time))
        return false;
    for (std::size_t read = 0; read <= clip.ticks.size(); ++read)
    {
        const auto frame = reader.readNext();
        if (!frame || !frame->presentationTime || *frame->presentationTime > time)
            return false;
        if (*frame->presentationTime == time)
        {
            // A frame offered at the requested time must be the requested frame.
            EXPECT_EQ(frame->image.size(), displayedSize(clip.block, clip.turn));
            if (frame->image.size() == displayedSize(clip.block, clip.turn))
            {
                EXPECT_EQ(shownNumber(frame->image, clip.block, clip.turn), static_cast<int>(target));
                EXPECT_LE(worstDifference(frame->image, clip.block, clip.turn, static_cast<int>(target)), clip.tolerance);
            }
            return true;
        }
    }
    return false;
}

TEST(MediaMatrix, AFrameFoundBySeekingToItsTimeIsThatFrame)
{
    for (const auto& clip : clips())
    {
        if (clip.issue != 0)
            continue;
        int landed = 0;
        for (std::size_t target = 0; target < clip.ticks.size(); ++target)
        {
            SCOPED_TRACE(std::string(clip.file) + " frame " + std::to_string(target));
            landed += seekLands(clip, target) ? 1 : 0;
        }
        // The first frame at least, so that a reader whose seeks never land does not pass unnoticed.
        if (clip.seekLands)
        {
            EXPECT_GT(landed, 0) << clip.file;
            EXPECT_TRUE(seekLands(clip, 0)) << clip.file;
        }
    }
}

/// How a complete movie answers when every frame is sought as the movie worker does (#455).
struct SeekResults
{
    int right = 0;
    int wrong = 0;
    int none = 0;
    /// The first frame was found by a seek.
    bool first = false;
};

SeekResults seekToEveryFrame(const QString& path)
{
    std::vector<motrack::MovieFrame> whole;
    motrack::VideoReader reference(path);
    while (auto frame = reference.readNext())
        whole.push_back(std::move(*frame));
    SeekResults results;
    for (const auto& wanted : whole)
    {
        const auto& time = wanted.presentationTime;
        if (!time)
            continue;
        motrack::VideoReader reader(path);
        std::optional<motrack::MovieFrame> found;
        if (reader.seekTo(*time))
        {
            do
                found = reader.readNext();
            while (found && found->presentationTime && found->presentationTime < time);
        }
        if (!found || found->presentationTime != time)
            ++results.none;
        else if (found->image == wanted.image)
        {
            ++results.right;
            results.first = results.first || &wanted == &whole.front();
        }
        else
            ++results.wrong;
    }
    return results;
}

// After a seek, some decoders replace a frame that they did not read with a grey one, and show what they make of it
// with the right time (#455). The matrix clips test the decoders that never mark a key frame, such as qtrle and rpza.
TEST(MediaMatrix, ASeekNeverLeadsToAPictureThatIsNotInTheMovie)
{
    struct Format
    {
        const char* muxer;
        std::vector<const char*> encoders;
    };
    const std::vector<Format> formats{
        {.muxer = "mpegts", .encoders = {"mpeg4", "mpeg2video", "mpeg1video"}},
        {.muxer = "vob", .encoders = {"mpeg2video", "mpeg1video", "mpeg4"}},
        {.muxer = "avi", .encoders = {"mpeg4", "msmpeg4v2", "msmpeg4", "wmv1", "wmv2", "mpeg2video", "h263p", "flv"}},
        {.muxer = "asf", .encoders = {"wmv1", "wmv2", "msmpeg4", "mpeg4"}},
        {.muxer = "matroska", .encoders = {"mpeg4", "mpeg2video", "mpeg1video", "msmpeg4"}},
        {.muxer = "mp4", .encoders = {"mpeg4", "mpeg2video", "mpeg1video"}},
        {.muxer = "mov", .encoders = {"mpeg4", "mpeg2video", "h263p", "svq1"}},
        {.muxer = "flv", .encoders = {"flv"}},
    };
    const QTemporaryDir directory;
    int right = 0;
    for (const auto& format : formats)
        for (const auto* encoder : format.encoders)
            for (const int bFrames : {0, 2})
                for (const auto& [frames, keyInterval] : {std::pair{8, 8}, std::pair{40, 15}, std::pair{31, 10}})
                {
                    const bool hasBFrames = std::string_view(encoder) == "mpeg4" || std::string_view(encoder).starts_with("mpeg");
                    if (bFrames > 0 && !hasBFrames)
                        continue;
                    const auto name = std::format("{} {} B{} {}/{}", format.muxer, encoder, bFrames, frames, keyInterval);
                    SCOPED_TRACE(name);
                    const auto movie = generate({.file = "movie",
                                                 .muxer = format.muxer,
                                                 .encoder = encoder,
                                                 .format = std::string_view(encoder) == "svq1" ? AV_PIX_FMT_YUV410P : AV_PIX_FMT_YUV420P,
                                                 .rate = {.num = 30, .den = 1},
                                                 .timeBase = {.num = 1, .den = 30},
                                                 .ticks = every(1, frames),
                                                 .bFrames = bFrames,
                                                 .keyInterval = keyInterval});
                    ASSERT_TRUE(movie);
                    const auto results = seekToEveryFrame(writeFile(directory, "movie", *movie));
                    EXPECT_EQ(results.wrong, 0);
                    // Most seeks have to work, or stepping back through a long movie gets slow. A transport stream is #434.
                    if (std::string_view(format.muxer) != "mpegts")
                    {
                        EXPECT_TRUE(results.first);
                        EXPECT_GE(results.right, 2 * frames / 3);
                    }
                    right += results.right;
                }
    EXPECT_GT(right, 0);
}

// The decoder knows better which frames need another one.
TEST(MediaMatrix, ASeekIsRightAlsoIfTheContainerMarksEveryFrameAsAKeyFrame)
{
    const QTemporaryDir directory;
    for (const auto* muxer : {"avi", "mov", "matroska"})
        for (const int bFrames : {0, 2})
        {
            SCOPED_TRACE(testing::Message() << muxer << " B" << bFrames);
            const auto movie = generate({.file = "movie",
                                         .muxer = muxer,
                                         .encoder = "mpeg4",
                                         .format = AV_PIX_FMT_YUV420P,
                                         .timeBase = {.num = 1, .den = 25},
                                         .ticks = every(1, 31),
                                         .bFrames = bFrames,
                                         .keyInterval = 10,
                                         .everyFrameMarked = true});
            ASSERT_TRUE(movie);
            const auto results = seekToEveryFrame(writeFile(directory, "movie", *movie));
            EXPECT_EQ(results.wrong, 0);
            if (bFrames == 0) // Otherwise, a seek in the AVI movie leads past the key frame.
                EXPECT_TRUE(results.first);
        }
}

// The movie worker seeks from wherever it has read to. The reader keeps the newest packet back until it has read
// another (#415), and must not decode that packet after the seek.
TEST(MediaMatrix, ReadsTheWholeMovieAfterASeekFromItsMiddle)
{
    int landed = 0;
    for (const auto& clip : clips())
    {
        if (!clip.seekLands)
            continue;
        SCOPED_TRACE(clip.file);
        const auto path = fixture(clip.file);
        std::vector<QImage> whole;
        motrack::VideoReader reference(path);
        while (const auto frame = reference.readNext())
            whole.push_back(frame->image);
        ASSERT_EQ(whole.size(), clip.ticks.size());
        for (const std::size_t read : {std::size_t{1}, whole.size() / 2})
        {
            SCOPED_TRACE(read);
            motrack::VideoReader reader(path);
            for (std::size_t number = 0; number < read; ++number)
                ASSERT_TRUE(reader.readNext().has_value());
            ASSERT_TRUE(reader.seekTo(exactTime(clip.ticks.front(), clip.timeBase)));
            ++landed;
            for (std::size_t number = 0; number < whole.size(); ++number)
            {
                const auto frame = reader.readNext();
                ASSERT_TRUE(frame.has_value()) << number;
                EXPECT_EQ(frame->ordinal, number);
                EXPECT_EQ(frame->image, whole.at(number)) << number;
            }
            EXPECT_FALSE(reader.readNext().has_value());
            EXPECT_FALSE(reader.cut().has_value());
        }
    }
    EXPECT_GT(landed, 0);
}

TEST(MediaMatrix, OpensClipsUnderAPathWithSpacesAndNonAsciiCharacters)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto folder = QString::fromUtf8("vidéos de mesure 测量 影片");
    ASSERT_TRUE(QDir(temporary.path()).mkpath(folder));
    for (const auto* file : {"h264-mp4-ntsc.mp4", "h264-mkv.mkv", "mjpeg-avi.avi"})
    {
        SCOPED_TRACE(file);
        const auto path = temporary.filePath(folder + QString::fromUtf8("/chute libre αβγ 🎬 ") + QString::fromUtf8(file));
        ASSERT_TRUE(QFile::copy(fixture(file), path));
        const auto index = indexOf(path);
        EXPECT_EQ(index.frameCount, 8);
        EXPECT_EQ(index.frameTimes.size(), 8U);
        motrack::VideoReader reader(path);
        const auto frame = reader.readNext();
        ASSERT_TRUE(frame.has_value());
        EXPECT_LE(worstDifference(frame->image, 16, Turn::None, 0), LOSSY);
    }
}

TEST(MediaMatrix, RefusesACodecTheBuildCannotDecodeBeforeDecodingAnything)
{
    if (avcodec_find_decoder(AV_CODEC_ID_PNG) != nullptr)
        GTEST_SKIP() << "This FFmpeg decodes PNG. MoTrack's pinned FFmpeg is built without zlib and cannot.";
    const auto result = readAll(fixture(UNSUPPORTED_CLIP), 1);
    EXPECT_EQ(result.frames, 0);
    // The reader's own words, not FFmpeg's, say what is wrong.
    EXPECT_TRUE(result.error.starts_with("The file has no supported video stream")) << result.error;
    EXPECT_EQ(indexOf(fixture(UNSUPPORTED_CLIP)).frameCount, 0);
}

struct Cut
{
    const char* file = "";
    int percent = 0;
};

QString cutShort(const QTemporaryDir& directory, const Cut& cut)
{
    const auto bytes = fixtureBytes(cut.file);
    return writeFile(directory,
                     QString::fromUtf8("%1-percent-of-%2").arg(cut.percent).arg(QString::fromUtf8(cut.file)),
                     bytes.first(bytes.size() * cut.percent / 100));
}

/// An MP4 or QuickTime clip with its index moved in front of the frames ("fast start"), as files prepared for
/// the web have it: the `moov` box before `mdat`, and every chunk offset larger by the size of the moved box.
/// Nothing if the clip is not laid out as the fixtures are.
QByteArray indexFirst(const QByteArray& movie)
{
    constexpr qsizetype BOX_HEADER = 8;
    const auto word = [](const QByteArray& bytes, qsizetype at)
    {
        return qFromBigEndian<quint32>(bytes.constData() + at);
    };
    qsizetype frames = -1;
    qsizetype index = -1;
    for (qsizetype at = 0; at + BOX_HEADER <= movie.size() && word(movie, at) >= BOX_HEADER; at += word(movie, at))
    {
        const auto type = movie.mid(at + 4, 4);
        if (type == "mdat")
            frames = at;
        else if (type == "moov")
            index = at;
    }
    if (frames < 0 || index < frames || index + word(movie, index) > movie.size())
        return {};
    const qsizetype indexSize = word(movie, index);
    auto moved = movie.mid(index, indexSize);
    for (auto table = moved.indexOf("stco"); table >= 0; table = moved.indexOf("stco", table + 4))
    {
        const auto count = word(moved, table + 8);
        for (quint32 entry = 0; entry < count; ++entry)
        {
            const auto at = table + 12 + 4 * static_cast<qsizetype>(entry);
            qToBigEndian<quint32>(word(moved, at) + static_cast<quint32>(indexSize), moved.data() + at);
        }
    }
    return movie.first(frames) + moved + movie.mid(frames, index - frames) + movie.mid(index + indexSize);
}

QByteArray indexFirst(const char* file)
{
    return indexFirst(fixtureBytes(file));
}

// An MP4, QuickTime or 3GP movie keeps its index after the frames, so a file that stops early has no usable
// index and cannot be read as a shorter movie.
TEST(MediaMatrix, RefusesAnMp4OrQuickTimeMovieCutShort)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    for (const auto* file : {"h264-mp4-ntsc.mp4",
                             "h264-mov-portrait-vfr.mov",
                             "hevc-mp4.mp4",
                             "mjpeg-mov-capture.mov",
                             "prores-mov-10bit.mov",
                             "h263-3gp.3gp"})
    {
        for (const int percent : {50, 75, 90})
        {
            SCOPED_TRACE(std::string(file) + " at " + std::to_string(percent) + "%");
            const auto path = cutShort(temporary, {.file = file, .percent = percent});
            ASSERT_FALSE(path.isEmpty());
            EXPECT_EQ(indexOf(path).frameCount, 0);
            EXPECT_EQ(readAll(path, 64).frames, 0);
        }
    }
}

// The same clip with its index first opens like the original, so the cuts of it below are cuts of a valid movie.
TEST(MediaMatrix, OpensAnMp4WithItsIndexBeforeItsFrames)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    for (const auto* file : {"h264-mp4-ntsc.mp4", "mjpeg-mov-capture.mov"})
    {
        SCOPED_TRACE(file);
        const auto movie = indexFirst(file);
        ASSERT_EQ(movie.size(), fixtureBytes(file).size());
        ASSERT_LT(movie.indexOf("moov"), movie.indexOf("mdat"));
        const auto path = writeFile(temporary, QString::fromUtf8("index-first-") + QString::fromUtf8(file), movie);
        ASSERT_FALSE(path.isEmpty());
        const auto index = indexOf(path);
        const auto original = indexOf(fixture(file));
        EXPECT_EQ(index.frameCount, 8);
        EXPECT_EQ(index.frameTimes, original.frameTimes);
        EXPECT_EQ(index.presentationTimes, original.presentationTimes);
        motrack::VideoReader reader(path);
        for (int number = 0; number < 8; ++number)
        {
            const auto frame = reader.readNext();
            ASSERT_TRUE(frame.has_value());
            EXPECT_EQ(shownNumber(frame->image, 16, Turn::None), number);
        }
        EXPECT_FALSE(reader.readNext().has_value());
        EXPECT_FALSE(reader.cut().has_value());
        EXPECT_FALSE(index.cut.has_value());
    }
}

// ---------------------------------------------------------------------------------------------------------
// Movie files that were cut short (#415).
// ---------------------------------------------------------------------------------------------------------

/// What a reader returns from where it is to the end of the movie, and why it stopped early if it did.
struct Rest
{
    std::vector<motrack::MovieFrame> frames;
    std::string error;
};

Rest readRest(motrack::VideoReader& reader)
{
    Rest rest;
    try
    {
        while (auto frame = reader.readNext())
            rest.frames.push_back(std::move(*frame));
    }
    catch (const motrack::VideoError& error)
    {
        rest.error = error.what();
    }
    return rest;
}

/// Every frame of a complete movie. Except in a still scene, each shows its own number, so no two are equal.
std::vector<motrack::MovieFrame> wholeMovie(const QString& path)
{
    motrack::VideoReader reader(path);
    auto whole = readRest(reader);
    EXPECT_TRUE(whole.error.empty()) << whole.error;
    EXPECT_FALSE(reader.cut().has_value());
    return std::move(whole.frames);
}

/// Seeks to a frame of the whole movie and reads on to the end, as the movie worker does. Only the frames that were
/// kept may appear, and once the frame sought is found, all of the kept frames after it must follow it.
void expectOnlyKeptFramesAfterSeeking(const QString& path,
                                      const std::vector<motrack::MovieFrame>& whole,
                                      std::size_t kept,
                                      std::size_t target)
{
    const auto time = whole.at(target).presentationTime;
    if (!time)
        return;
    motrack::VideoReader reader(path);
    if (!reader.seekTo(*time))
        return;
    EXPECT_FALSE(reader.cut().has_value());
    const auto rest = readRest(reader);
    const auto found = std::ranges::find_if(rest.frames, [time](const auto& frame) { return frame.presentationTime == time; });
    for (const auto& frame : rest.frames)
    {
        const auto shown = std::ranges::find_if(whole, [&frame](const auto& other) { return other.image == frame.image; });
        EXPECT_LT(std::ranges::distance(whole.begin(), shown), static_cast<std::ptrdiff_t>(kept));
    }
    if (found == rest.frames.end() || !rest.error.empty())
        return; // The worker reads from the first frame instead.
    ASSERT_LT(target, kept);
    ASSERT_EQ(std::ranges::distance(found, rest.frames.end()), static_cast<std::ptrdiff_t>(kept - target));
    for (std::size_t number = target; number < kept; ++number)
        EXPECT_EQ(found[static_cast<std::ptrdiff_t>(number - target)].image, whole.at(number).image) << number;
}

/// Checks that exactly the first `kept` frames of the whole movie are returned by reading in order, by skipping, by
/// the index and after every seek, and that the cut is reported in the same way each time.
void expectCut(const QString& path,
               const std::vector<motrack::MovieFrame>& whole,
               const std::optional<motrack::MovieCut>& expected,
               int kept)
{
    ASSERT_FALSE(path.isEmpty());
    const auto count = static_cast<std::size_t>(kept);
    ASSERT_LE(count, whole.size());
    const auto expectReport = [&expected](const std::optional<motrack::MovieCut>& cut)
    {
        ASSERT_EQ(cut.has_value(), expected.has_value());
        if (cut && expected)
        {
            EXPECT_EQ(cut->reason, expected->reason);
            EXPECT_EQ(cut->framesKept, expected->framesKept);
            EXPECT_EQ(cut->framesDropped, expected->framesDropped);
        }
    };
    motrack::VideoReader reader(path);
    EXPECT_FALSE(reader.cut().has_value());
    const auto rest = readRest(reader);
    EXPECT_EQ(rest.error, "");
    ASSERT_EQ(rest.frames.size(), count);
    for (std::size_t number = 0; number < count; ++number)
    {
        EXPECT_EQ(rest.frames.at(number).image, whole.at(number).image) << number;
        EXPECT_EQ(rest.frames.at(number).ordinal, number);
    }
    expectReport(reader.cut());
    EXPECT_FALSE(reader.readNext().has_value()); // The end stays the end.
    EXPECT_FALSE(reader.skipNext().has_value());
    // Looking at the end of the file does not disturb the reader: after a seek, it reads the same movie again.
    if (count > 0 && whole.front().presentationTime && reader.seekTo(*whole.front().presentationTime))
    {
        EXPECT_FALSE(reader.cut().has_value());
        const auto again = readRest(reader);
        if (again.error.empty() && !again.frames.empty() && again.frames.front().image == whole.front().image)
        {
            ASSERT_EQ(again.frames.size(), count);
            for (std::size_t number = 0; number < count; ++number)
                EXPECT_EQ(again.frames.at(number).image, whole.at(number).image) << number;
            expectReport(reader.cut());
        }
    }

    motrack::VideoReader skipping(path);
    for (std::size_t number = 0; number < count; ++number)
        ASSERT_TRUE(skipping.skipNext().has_value()) << number;
    EXPECT_FALSE(skipping.skipNext().has_value());
    expectReport(skipping.cut());

    const auto index = indexOf(path);
    EXPECT_EQ(index.frameCount, kept);
    expectReport(index.cut);

    for (std::size_t target = 0; target < whole.size(); ++target)
    {
        SCOPED_TRACE("seek to frame " + std::to_string(target));
        expectOnlyKeptFramesAfterSeeking(path, whole, count, target);
    }
}

motrack::MovieCut cutReport(int kept, int dropped, motrack::MovieCutReason reason = motrack::MovieCutReason::FileEndsEarly)
{
    return {.reason = reason, .framesKept = kept, .framesDropped = dropped};
}

/// The first bytes of a clip, how many whole frames they hold, and how many more the reader gets but leaves out.
struct CutClip
{
    const char* file = "";
    qsizetype bytes = 0;
    int kept = 0;
    int dropped = 0;
    motrack::MovieCutReason reason = motrack::MovieCutReason::FileEndsEarly;
    /// The clip's index is moved before its frames first (indexFirst()).
    bool indexFirst = false;
};

// The cuts of #415 with the corrections in its comments, then one for each other way a wrong frame was shown. A cut
// clip keeps exactly the frames that are whole and directly follow one another, whatever the reader is asked.
TEST(MediaMatrix, KeepsOnlyTheWholeFramesOfAMovieCutShortAndReportsTheCut)
{
    using enum motrack::MovieCutReason;
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    constexpr std::array CUTS{
        // 90%: inside frame 6. The Matroska reader passes on no part of it.
        CutClip{.file = "h264-mkv.mkv", .bytes = 1769, .kept = 6},
        // 50%: inside frame 3.
        CutClip{.file = "ffv1-mkv-bgr0.mkv", .bytes = 1238, .kept = 3},
        // 72%: inside a packet of frame 4, which the decoder filled in with frame 3.
        CutClip{.file = "h264-ts.ts", .bytes = 2707, .kept = 4, .dropped = 1},
        // 75%: inside a packet of the tables after frame 4. Frame 6 was stored before frame 4, and frame 5 is missing.
        // Frame 4's picture has no length and nothing of the video follows it, so it is not known to be whole: its
        // packet is filled up, but that can happen in the middle of a picture too.
        CutClip{.file = "mpeg2-ts-bframes.ts", .bytes = 2115, .kept = 4, .dropped = 2},
        // 75%: inside the header of the second fragment.
        CutClip{.file = "h264-mp4-fragmented.mp4", .bytes = 1821, .kept = 4},
        // 90%: inside frame 6, which repeated frame 5.
        CutClip{.file = "flv1-flv.flv", .bytes = 623, .kept = 6, .dropped = 1},
        // Inside the length after frame 5's tag, and inside the header of frame 6's tag. When only the last byte of the
        // header is missing, FFmpeg takes its last two bytes for part of a frame, which must not count as one.
        CutClip{.file = "flv1-flv.flv", .bytes = 595, .kept = 6},
        CutClip{.file = "flv1-flv.flv", .bytes = 600, .kept = 6},
        CutClip{.file = "flv1-flv.flv", .bytes = 607, .kept = 6},
        // 90%: inside the header of frame 3's chunk. 97%: inside frame 6, a damaged copy of frame 5.
        CutClip{.file = "h264-avi.avi", .bytes = 6507, .kept = 3},
        CutClip{.file = "h264-avi.avi", .bytes = 7013, .kept = 6, .dropped = 1},
        // 97%: inside frame 6, which repeated frame 5.
        CutClip{.file = "msmpeg4v3-avi.avi", .bytes = 5996, .kept = 6, .dropped = 1},
        // 97%: inside frame 7, which repeated frame 6. The decoder reports nothing; only the container does.
        CutClip{.file = "cinepak-avi.avi", .bytes = 7511, .kept = 7, .dropped = 1},
        // 75%: directly after frame 0.
        CutClip{.file = "mjpeg-avi.avi", .bytes = 5940, .kept = 1},
        // With the index first: directly after frame 2, 60 bytes before the end of frame 1, 56 bytes before the end
        // of frame 7, and two bytes into frame 3, which the H.264 decoder rejects.
        CutClip{.file = "h264-mp4-ntsc.mp4", .bytes = 1630, .kept = 3, .indexFirst = true},
        CutClip{.file = "mjpeg-mov-capture.mov", .bytes = 1300, .kept = 1, .dropped = 1, .indexFirst = true},
        CutClip{.file = "mjpeg-mov-capture.mov", .bytes = 3000, .kept = 7, .dropped = 1, .indexFirst = true},
        CutClip{.file = "h264-mp4-ntsc.mp4", .bytes = 1632, .kept = 3, .dropped = 1, .indexFirst = true},
        // Six bytes into the second fragment, which show only its size and the start of its name; and directly after
        // its header, where its frames have no data at all.
        CutClip{.file = "h264-mp4-fragmented.mp4", .bytes = 1739, .kept = 4},
        CutClip{.file = "h264-mp4-fragmented.mp4", .bytes = 1853, .kept = 4},
        // Inside frame 6 in the second fragment.
        CutClip{.file = "h264-mp4-fragmented.mp4", .bytes = 2200, .kept = 6, .dropped = 1},
        // After frame 4, with frame 6 stored before it: frame 5's chunk has only part of its header.
        CutClip{.file = "mpeg4-avi-bframes.avi", .bytes = 6085, .kept = 5, .dropped = 1},
        // Inside frame 7. FFmpeg shortens it without marking it.
        CutClip{.file = "wmv2-asf.wmv", .bytes = 1000, .kept = 7, .dropped = 1},
        // One byte before the end of frame 2, which was decoded slightly wrong without an error.
        CutClip{.file = "mpeg1-ps-ntsc-stamped.mpg", .bytes = 529, .kept = 2, .dropped = 1},
        // Inside frame 2, which was decoded wrong without an error. Frame 3 was stored before it.
        CutClip{.file = "mpeg2-ps-bframes.mpg", .bytes = 338, .kept = 2, .dropped = 2},
        // Exactly between two packets after frame 4, where only the time of frame 6 shows that frame 5 is missing.
        CutClip{.file = "mpeg2-ts-bframes.ts", .bytes = 2256, .kept = 5, .dropped = 1, .reason = FrameMissing},
        // Exactly between the two packets of frame 4: the container shows no cut, and the decoder fills in the rest.
        CutClip{.file = "h264-ts.ts", .bytes = 2632, .kept = 4, .dropped = 1, .reason = LastFrameDamaged},
    };
    for (const auto& cut : CUTS)
    {
        SCOPED_TRACE(std::string(cut.file) + (cut.indexFirst ? " with its index first, " : ", ") + std::to_string(cut.bytes) + " bytes");
        const auto movie = cut.indexFirst ? indexFirst(cut.file) : fixtureBytes(cut.file);
        ASSERT_GT(movie.size(), cut.bytes);
        const auto path = writeFile(temporary, QString::fromUtf8(cut.file), movie.first(cut.bytes));
        expectCut(path, wholeMovie(fixture(cut.file)), cutReport(cut.kept, cut.dropped, cut.reason), cut.kept);
    }
}

// Nothing in these files differs from a shorter movie that was finished, so they open normally. Every frame is whole
// and in its place.
TEST(MediaMatrix, OpensACutThatLeavesACompleteMovieWithoutAWarning)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    constexpr std::array CUTS{
        CutClip{.file = "h264-ts.ts", .bytes = 2820, .kept = 5},              // Between two pictures, at a packet boundary.
        CutClip{.file = "mpeg2-ts-bframes.ts", .bytes = 2632, .kept = 7},     // The same, where no frame is missing.
        CutClip{.file = "flv1-flv.flv", .bytes = 597, .kept = 6},             // After frame 5's tag and its length.
        CutClip{.file = "h264-mp4-fragmented.mp4", .bytes = 1733, .kept = 4}, // After the first fragment.
    };
    for (const auto& cut : CUTS)
    {
        SCOPED_TRACE(cut.file);
        const auto path = writeFile(temporary, QString::fromUtf8(cut.file), fixtureBytes(cut.file).first(cut.bytes));
        expectCut(path, wholeMovie(fixture(cut.file)), std::nullopt, cut.kept);
    }
}

// These cuts lose part of what follows the frames: an AVI's index, a Matroska file's, an ASF file's or a fragmented
// MP4's. Every frame is still there.
TEST(MediaMatrix, OpensAMovieWhoseCutLosesNoFramesWithoutAWarning)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    for (const auto* file :
         {"h264-avi.avi", "mpeg4-avi-bframes.avi", "cinepak-avi.avi", "h264-mkv.mkv", "wmv2-asf.wmv", "h264-mp4-fragmented.mp4"})
    {
        SCOPED_TRACE(file);
        const auto movie = fixtureBytes(file);
        const auto whole = wholeMovie(fixture(file));
        const auto path = writeFile(temporary, QString::fromUtf8(file), movie.first(movie.size() - 10));
        expectCut(path, whole, std::nullopt, static_cast<int>(whole.size()));
    }
}

/// What opening a complete movie must give: every frame of it, and no cut.
void expectComplete(const QString& path, int frames)
{
    ASSERT_FALSE(path.isEmpty());
    motrack::VideoReader reader(path);
    const auto rest = readRest(reader);
    EXPECT_EQ(rest.error, "");
    EXPECT_EQ(static_cast<int>(rest.frames.size()), frames);
    EXPECT_FALSE(reader.cut().has_value());
    const auto index = indexOf(path);
    EXPECT_EQ(index.frameCount, frames);
    EXPECT_FALSE(index.cut.has_value());
}

// When no frame is left, the movie is refused, and only the index's report says why. A file that cannot be read and
// an index that was cancelled have no frames either, but no report.
TEST(MediaMatrix, ReportsTheCutOfAMovieWithNoFramesLeft)
{
    constexpr const char* CLIP = "h264-mp4-bframes.mp4";
    struct Cut
    {
        qsizetype bytes = 0;
        int dropped = 0;
    };
    // Frame 0 is bytes 935 to 1399, and frame 3 comes next. First, frame 0 is incomplete. Then it is whole, but
    // frame 3 is not. The decoder holds frame 0 back, so nothing shows that no frame comes before it.
    constexpr std::array CUTS{Cut{.bytes = 1135, .dropped = 1}, Cut{.bytes = 1410, .dropped = 2}};
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto movie = indexFirst(CLIP);
    ASSERT_EQ(movie.size(), 1783);
    const auto whole = wholeMovie(fixture(CLIP));
    for (const auto& cut : CUTS)
    {
        SCOPED_TRACE(cut.bytes);
        const auto path = writeFile(temporary, "nothing-left.mp4", movie.first(cut.bytes));
        const auto index = indexOf(path);
        EXPECT_EQ(index.frameCount, 0);
        EXPECT_TRUE(index.frameTimes.empty());
        EXPECT_TRUE(index.presentationTimes.empty());
        EXPECT_TRUE(index.cut.has_value());
        expectCut(path, whole, cutReport(0, cut.dropped), 0);
        const std::atomic_bool cancelled{true};
        EXPECT_FALSE(motrack::buildMovieIndex(path, motrack::VideoOrientation::Display, cancelled).cut.has_value());
    }
    const auto unreadable = indexOf(writeFile(temporary, "not-a-movie.mp4", "not a movie"));
    EXPECT_EQ(unreadable.frameCount, 0);
    EXPECT_FALSE(unreadable.cut.has_value());
}

// Files can be followed by other data, such as padding or what a phone adds after the movie. It is not part of the
// movie, so it does not show that the movie was cut short, even if it looks like the start of something.
TEST(MediaMatrix, ReportsNoCutInACompleteClipWithOrWithoutOtherDataAfterIt)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const std::array<QByteArray, 6> others{QByteArray(),
                                           QByteArray(1, '\0'),
                                           QByteArray(3, '\0'),
                                           QByteArray(1000, '\0'),
                                           QByteArray(1000, '\xFF'),
                                           QByteArray("A note that another program added after the movie.\n")};
    for (const auto& clip : clips())
    {
        const auto movie = fixtureBytes(clip.file);
        const auto whole = wholeMovie(fixture(clip.file));
        ASSERT_EQ(whole.size(), clip.ticks.size());
        for (std::size_t number = 0; number < others.size(); ++number)
        {
            SCOPED_TRACE(std::string(clip.file) + " with data " + std::to_string(number));
            const auto path = writeFile(temporary, QString::fromUtf8(clip.file), movie + others.at(number));
            expectComplete(path, static_cast<int>(clip.ticks.size()));
            motrack::VideoReader reader(path);
            for (const auto& frame : whole)
            {
                const auto read = reader.readNext();
                ASSERT_TRUE(read.has_value());
                EXPECT_EQ(read->image, frame.image);
            }
        }
    }
    for (const auto* file :
         {"vfr.mp4", "../corpus/fixtures/linked-mov/constant-rate.mov", "../corpus/fixtures/linked-movie/constant-rate.avi"})
    {
        SCOPED_TRACE(file);
        expectComplete(QString::fromUtf8(MOTRACK_FIXTURES) + '/' + QString::fromUtf8(file), 4);
    }
}

/// Data that looks like the start of a Flash tag, except that its stream ID is not 0 or that it is too short to be
/// sure. The tag would go on beyond the end of the file. None of it holds a frame in the codec of a Flash clip.
std::vector<QByteArray> dataLikeFlashTags()
{
    const auto hex = [](const char* text)
    {
        return QByteArray::fromHex(text);
    };
    return {
        // A type, a length, a time, a stream ID, and some content. The codec of the video is unknown.
        hex("087fffff00014000000001") + "audio",
        hex("097fffff00014000000100") + hex("2f") + "video",
        hex("127fffff00014000010000") + "script data",
        hex("0800000800014000000001"), // Nothing after the header.
        "Hello, world",                // "H" has the type of audio in its lower bits.
        // Too short for a header: one byte, upper bits, a length of 1 MiB or more, or a stream ID that is not 0.
        hex("08"),
        hex("09"),
        hex("12"),
        "Hello",
        hex("2900000a"),
        "\tA note",
        hex("091000000001"),
        hex("090000100001400001"),
        hex("09000010000140000001"),
    };
}

// Data after a complete Flash movie can look like another tag, whose content would go on beyond the end of the file.
TEST(MediaMatrix, TakesNoOtherDataAfterAFlashMovieForATag)
{
    constexpr const char* CLIP = "flv1-flv.flv";
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto movie = fixtureBytes(CLIP);
    const auto whole = wholeMovie(fixture(CLIP));
    for (const auto& other : dataLikeFlashTags())
    {
        SCOPED_TRACE(other.toHex().toStdString());
        expectCut(writeFile(temporary, "other.flv", movie + other), whole, std::nullopt, 8);
    }
}

// FFmpeg does not check a tag's stream ID. It returns such data in the movie's codec as an incomplete frame, which
// only a stream ID of 0 makes part of the movie.
TEST(MediaMatrix, TakesNoOtherDataForAFrameOfAFlashMovie)
{
    constexpr const char* CLIP = "flv1-flv.flv";
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto movie = fixtureBytes(CLIP);
    const auto whole = wholeMovie(fixture(CLIP));
    for (const auto* content : {"22", "12"}) // The start of a predicted frame and of a key frame, both H.263.
    {
        SCOPED_TRACE(content);
        const auto start = QByteArray::fromHex(content) + "video";
        const auto other = QByteArray::fromHex("097fffff00014000000001") + start;
        expectCut(writeFile(temporary, "other.flv", movie + other), whole, std::nullopt, 8);
        const auto frame = QByteArray::fromHex("0900001000014000000000") + start;
        expectCut(writeFile(temporary, "frame.flv", movie + frame), whole, cutReport(8, 1), 8);
    }
}

// What a Flash file's last bytes show, without FFmpeg: the tags before them are whole.
TEST(ContainerParts, TellsACutFlashTagFromOtherData)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto movie = fixtureBytes("flv1-flv.flv");
    ASSERT_FALSE(movie.isEmpty());
    const auto showsCut = [&temporary, &movie](const QByteArray& after)
    {
        QFile file(writeFile(temporary, "tags.flv", movie + after));
        if (!file.open(QIODevice::ReadOnly))
        {
            ADD_FAILURE() << "Could not open the file.";
            return false;
        }
        motrack::detail::FileBytes bytes(file);
        const bool cut = motrack::detail::partsShowCut(motrack::detail::PartsOf::Flash, bytes);
        EXPECT_FALSE(bytes.failed());
        return cut;
    };
    EXPECT_FALSE(showsCut({}));
    for (const auto& other : dataLikeFlashTags())
        EXPECT_FALSE(showsCut(other)) << other.toHex().toStdString();
    // Real tags: audio, video, script data, and encrypted audio, whose header must be whole. Their content is cut.
    for (const auto* header : {"0800001000014000000000", "0900001000014000000000", "1200001000014000000000", "2800001000014000000000"})
    {
        const auto tag = QByteArray::fromHex(header);
        EXPECT_TRUE(showsCut(tag)) << header;
        EXPECT_TRUE(showsCut(tag + "content")) << header;
    }
    // A header that is cut itself, from its second byte on.
    for (const auto* header : {"0800001000014000000000", "0900001000014000000000", "1200001000014000000000"})
    {
        const auto tag = QByteArray::fromHex(header);
        EXPECT_FALSE(showsCut(tag.first(1))) << header;
        for (qsizetype size = 2; size < tag.size(); ++size)
            EXPECT_TRUE(showsCut(tag.first(size))) << header << ", " << size << " bytes";
    }
}

// A recording of a still scene. Its frames are all equal, and predicted ones hold almost nothing, as when FFmpeg
// repeats a frame in place of a missing one. Only the incomplete frame may be left out when the file is cut short.
TEST(MediaMatrix, KeepsIdenticalFramesOfAStillScene)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    int generated = 0;
    for (const auto* file : {"mpeg4-avi.avi",
                             "mpeg4-avi-bframes.avi",
                             "flv1-flv.flv",
                             "msmpeg4v3-avi.avi",
                             "cinepak-avi.avi",
                             "mpeg2-ts-bframes.ts",
                             "mpeg1-ps-ntsc-stamped.mpg"})
    {
        SCOPED_TRACE(file);
        auto recipe = recipeOf(file);
        recipe.still = true;
        const auto movie = generate(recipe);
        if (!movie)
            continue;
        ++generated;
        const auto path = writeFile(temporary, QString::fromUtf8("still-") + QString::fromUtf8(file), *movie);
        expectComplete(path, 8);
        const auto whole = wholeMovie(path);
        // Cut near the end: never more frames than the movie has, and never a different picture.
        constexpr int STILL_CUTS = 20;
        constexpr qsizetype STEP = 23;
        for (int cut = 1; cut <= STILL_CUTS && cut * STEP < movie->size(); ++cut)
        {
            const auto bytes = movie->size() - cut * STEP;
            SCOPED_TRACE(bytes);
            ASSERT_TRUE(QFile::resize(path, bytes));
            const auto index = indexOf(path);
            EXPECT_LE(index.frameCount, 8);
            if (index.cut)
                EXPECT_EQ(index.cut->framesKept, index.frameCount);
            if (index.frameCount == 0)
                continue;
            motrack::VideoReader reader(path);
            const auto rest = readRest(reader);
            EXPECT_EQ(static_cast<int>(rest.frames.size()), index.frameCount);
            for (const auto& frame : rest.frames)
            {
                const auto& other = whole.at(static_cast<std::size_t>(frame.ordinal));
                EXPECT_EQ(shownNumber(frame.image, recipe.block, Turn::None), 0);
                EXPECT_EQ(frame.image, other.image);
            }
        }
    }
    EXPECT_GT(generated, 0);

    // Uncompressed: the four pictures of the movie are made the same.
    constexpr const char* RAW = "rawvideo-avi-bgr24.avi";
    constexpr qsizetype PICTURE = qsizetype{32} * 24 * 3;
    auto movie = fixtureBytes(RAW);
    const auto first = movie.indexOf("00dc", movie.indexOf("movi")) + 8;
    const auto picture = movie.sliced(first, PICTURE);
    for (int number = 1; number < 4; ++number)
        movie.replace(first + number * (PICTURE + 8), PICTURE, picture);
    const auto path = writeFile(temporary, "still.avi", movie);
    expectComplete(path, 4);
    const auto whole = wholeMovie(path);
    for (const auto& frame : whole)
        EXPECT_EQ(frame.image, whole.front().image);
    ASSERT_TRUE(QFile::resize(path, first + 2 * (PICTURE + 8) + 100)); // Inside the third picture.
    const auto index = indexOf(path);
    EXPECT_EQ(index.frameCount, 2);
    ASSERT_TRUE(index.cut.has_value());
    EXPECT_EQ(index.cut->framesDropped, 1);
}

/// A clip whose bytes from `at` on are replaced. Nothing if they are not there, so that a wrong offset is noticed.
QByteArray withBytes(QByteArray movie, qsizetype at, const QByteArray& bytes)
{
    if (at < 0 || at + bytes.size() > movie.size())
        return {};
    return movie.replace(at, bytes.size(), bytes);
}

/// The size field of the first Matroska element with this ID, replaced by one of the same length that says that the
/// size is unknown: only one bits after the bits that give the length.
QByteArray withUnknownElementSize(const QByteArray& movie, const char* id)
{
    const auto name = QByteArray::fromHex(id);
    const auto at = movie.indexOf(name);
    if (at < 0 || at + name.size() >= movie.size())
        return {};
    const auto size = at + name.size();
    int length = 1;
    while (length < 8 && (byteAt(movie, size) & (0x80 >> (length - 1))) == 0)
        ++length;
    QByteArray unknown(length, '\xFF');
    unknown[0] = static_cast<char>(0xFF >> (length - 1));
    return withBytes(movie, size, unknown);
}

// Recorders that are stopped early or that stream their output never fill in the sizes. Such a file is complete if
// it ends after a whole part of the container, and cut short if it ends inside one.
TEST(MediaMatrix, FindsACutInAFileThatDoesNotGiveItsSize)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());

    // Matroska: the segment has no size, and then the cluster with its frames has none either.
    constexpr const char* MATROSKA = "h264-mkv.mkv";
    const auto matroska = wholeMovie(fixture(MATROSKA));
    const auto noSegmentSize = withUnknownElementSize(fixtureBytes(MATROSKA), "18538067");
    const auto noSizes = withUnknownElementSize(noSegmentSize, "1F43B675");
    for (const auto& movie : {noSegmentSize, noSizes})
    {
        SCOPED_TRACE(movie == noSizes ? "no segment or cluster size" : "no segment size");
        ASSERT_FALSE(movie.isEmpty());
        ASSERT_NE(movie, fixtureBytes(MATROSKA));
        const auto path = writeFile(temporary, "unknown.mkv", movie);
        expectCut(path, matroska, std::nullopt, 8);
        // Inside frame 6.
        ASSERT_TRUE(QFile::resize(path, 1769));
        expectCut(path, matroska, cutReport(6, 0), 6);
    }
    // After a whole frame, the cluster without a size may be complete. With one, it was to hold more.
    ASSERT_TRUE(QFile::resize(writeFile(temporary, "between.mkv", noSizes), 1682));
    expectCut(temporary.filePath("between.mkv"), matroska, std::nullopt, 6);
    ASSERT_TRUE(QFile::resize(writeFile(temporary, "between.mkv", noSegmentSize), 1682));
    expectCut(temporary.filePath("between.mkv"), matroska, cutReport(6, 0), 6);

    // AVI: neither the RIFF list nor the list of frames has a size, and the header does not give the number of
    // frames.
    constexpr const char* AVI = "msmpeg4v3-avi.avi";
    const auto frames = wholeMovie(fixture(AVI));
    auto avi = withBytes(fixtureBytes(AVI), 4, QByteArray(4, '\xFF'));
    avi = withBytes(avi, avi.indexOf("movi") - 4, QByteArray(4, '\xFF'));
    avi = withBytes(avi, avi.indexOf("strh") + 40, QByteArray(4, '\0'));
    ASSERT_FALSE(avi.isEmpty());
    const auto aviPath = writeFile(temporary, "unknown.avi", avi);
    expectCut(aviPath, frames, std::nullopt, 8);
    ASSERT_TRUE(QFile::resize(aviPath, 5996)); // Inside frame 6, which FFmpeg marks.
    expectCut(aviPath, frames, cutReport(6, 1), 6);
    ASSERT_TRUE(QFile::resize(aviPath, 5982)); // After frame 5, where nothing shows that there was more.
    expectCut(aviPath, frames, std::nullopt, 6);

    // ASF: marked as a live broadcast, whose size of the data means nothing, or with a size that was never
    // filled in. Neither has an index after its data packets.
    constexpr const char* ASF = "wmv2-asf.wmv";
    const auto windows = wholeMovie(fixture(ASF));
    const auto asf = fixtureBytes(ASF);
    const auto properties = asf.indexOf(QByteArray::fromHex("a1dcab8c47a9cf118ee400c00c205365"));
    ASSERT_GT(properties, 0);
    const auto data = asf.indexOf(QByteArray::fromHex("3626b2758e66cf11a6d900aa0062ce6c"));
    ASSERT_GT(data, properties);
    const auto packetSize = qFromLittleEndian<quint32>(asf.constData() + properties + 92);
    const auto broadcast =
        withBytes(withBytes(asf, properties + 88, QByteArray(1, '\x01')), data + 16, QByteArray::fromHex("ffffff7f00000000"));
    const auto unfinished = withBytes(asf, data + 16, QByteArray(8, '\0'));
    for (const auto& movie : {broadcast, unfinished})
    {
        SCOPED_TRACE(movie == broadcast ? "live broadcast" : "size not filled in");
        ASSERT_FALSE(movie.isEmpty());
        const auto asfPath = writeFile(temporary, "unknown.wmv", movie.first(data + 50 + packetSize));
        expectCut(asfPath, windows, std::nullopt, 8);
        ASSERT_TRUE(QFile::resize(asfPath, 1000)); // Inside frame 7, which FFmpeg shortens without marking it.
        expectCut(asfPath, windows, cutReport(7, 1), 7);
    }
}

// An AVI whose list of frames gives too large a size, as some programs write it. It has every frame that its header
// promises, so it is complete.
TEST(MediaMatrix, ReportsNoCutInAnAviWithAWrongSizeThatHasAllItsFrames)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    for (const auto* file : {"mpeg4-avi.avi", "mpeg4-avi-bframes.avi", "mjpeg-avi.avi"})
    {
        SCOPED_TRACE(file);
        auto movie = fixtureBytes(file);
        const auto size = movie.indexOf("movi") - 4;
        ASSERT_GT(size, 0);
        qToLittleEndian<quint32>(0x00FFFFFF, movie.data() + size);
        const auto path = writeFile(temporary, QString::fromUtf8(file), movie);
        expectCut(path, wholeMovie(fixture(file)), std::nullopt, 8);
    }
}

// An OpenDML file has a list of frames for each gigabyte or so, each in its own RIFF list.
TEST(MediaMatrix, FindsACutInAnAviWithSeveralListsOfFrames)
{
    constexpr qsizetype CHUNK = qsizetype{32} * 24 * 3 + 8;
    const auto little = [](qsizetype value)
    {
        QByteArray bytes(4, '\0');
        qToLittleEndian(static_cast<quint32>(value), bytes.data());
        return bytes;
    };
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto single = fixtureBytes("rawvideo-avi-bgr24.avi");
    const auto whole = wholeMovie(fixture("rawvideo-avi-bgr24.avi"));
    const auto chunks = single.indexOf("movi") + 4;
    ASSERT_EQ(single.sliced(chunks, 4), "00dc");
    // Two frames in each list, and no index.
    auto first = single.first(chunks + 2 * CHUNK);
    first = withBytes(first, chunks - 8, little(4 + 2 * CHUNK));
    first = withBytes(first, 4, little(first.size() - 8));
    ASSERT_FALSE(first.isEmpty());
    const auto second =
        "RIFF" + little(16 + 2 * CHUNK) + "AVIXLIST" + little(4 + 2 * CHUNK) + "movi" + single.sliced(chunks + 2 * CHUNK, 2 * CHUNK);
    const auto path = writeFile(temporary, "opendml.avi", first + second);
    expectCut(path, whole, std::nullopt, 4);
    // Directly after frame 2, inside the headers of the second list, and inside its RIFF list's header.
    ASSERT_TRUE(QFile::resize(path, first.size() + 24 + CHUNK));
    expectCut(path, whole, cutReport(3, 0), 3);
    ASSERT_TRUE(QFile::resize(path, first.size() + 18));
    expectCut(path, whole, cutReport(2, 0), 2);
    ASSERT_TRUE(QFile::resize(path, first.size() + 6));
    expectCut(path, whole, cutReport(2, 0), 2);
    // Exactly between the two, nothing says that another list was to follow.
    ASSERT_TRUE(QFile::resize(path, first.size()));
    expectCut(path, whole, std::nullopt, 2);
}

// Files over 4 GB need 64-bit box sizes, which must be followed to the fragments after such a box.
TEST(MediaMatrix, FindsACutAfterABoxWithA64BitSize)
{
    constexpr qsizetype SECOND_FRAGMENT = 1733;
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto movie = fixtureBytes("h264-mp4-fragmented.mp4");
    ASSERT_EQ(movie.sliced(SECOND_FRAGMENT + 4, 4), "moof");
    const auto box = QByteArray::fromHex("00000001") + "free" + QByteArray::fromHex("0000000000000018") + QByteArray(8, '\0');
    const auto whole = wholeMovie(fixture("h264-mp4-fragmented.mp4"));
    const auto path = writeFile(temporary, "large-box.mp4", movie.first(SECOND_FRAGMENT) + box + movie.sliced(SECOND_FRAGMENT));
    expectComplete(path, 8);
    ASSERT_TRUE(QFile::resize(path, SECOND_FRAGMENT + box.size() + 60)); // Inside the header of the second fragment.
    expectCut(path, whole, cutReport(4, 0), 4);
}

// FFmpeg splits MPEG-1 video in QuickTime into pictures itself, so it marks the picture before the incomplete one.
TEST(MediaMatrix, LeavesOutTheIncompletePictureWhenFFmpegMarksTheOneBeforeIt)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    auto recipe = recipeOf("mpeg1-ps-ntsc.mpg");
    recipe.muxer = "mov";
    recipe.muxerOptions = "";
    const auto generated = generate(recipe);
    if (!generated)
        GTEST_SKIP() << "This FFmpeg has no MPEG-1 encoder.";
    const auto movie = indexFirst(*generated);
    ASSERT_FALSE(movie.isEmpty());
    const auto path = writeFile(temporary, "mpeg1.mov", movie);
    const auto whole = wholeMovie(path);
    ASSERT_EQ(whole.size(), 8U);
    expectCut(path, whole, std::nullopt, 8);
    ASSERT_TRUE(QFile::resize(path, movie.size() - 3)); // Three bytes before the end of frame 7.
    expectCut(path, whole, cutReport(7, 1), 7);
}

// Blu-ray and AVCHD put a timestamp before each packet of a transport stream, and some broadcast recordings a
// checksum after it.
TEST(MediaMatrix, FindsACutInEveryLayoutOfATransportStream)
{
    constexpr qsizetype PACKET = 188;
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto plain = fixtureBytes("mpeg2-ts-bframes.ts");
    ASSERT_EQ(plain.size() % PACKET, 0);
    const auto whole = wholeMovie(fixture("mpeg2-ts-bframes.ts"));
    struct Layout
    {
        qsizetype before = 0;
        qsizetype after = 0;
    };
    constexpr std::array LAYOUTS{Layout{}, Layout{.before = 4}, Layout{.after = 16}};
    for (const auto& layout : LAYOUTS)
    {
        const auto length = layout.before + PACKET + layout.after;
        SCOPED_TRACE(length);
        QByteArray stream;
        for (qsizetype at = 0; at < plain.size(); at += PACKET)
            stream += QByteArray(layout.before, '\x01') + plain.sliced(at, PACKET) + QByteArray(layout.after, '\x02');
        const auto path = writeFile(temporary, QString::fromUtf8("packets-of-%1.ts").arg(length), stream);
        expectCut(path, whole, std::nullopt, 8);
        // Inside packet 11, a table after frame 4. Frame 4's own packet is filled up, which does not show that its
        // picture is whole (stuffing can come in the middle of one), so it is left out.
        ASSERT_TRUE(QFile::resize(path, (11 * length) + layout.before + 47));
        expectCut(path, whole, cutReport(4, 2), 4);
        // The bytes before a packet's first byte do not show that there was to be another packet. The time of
        // frame 6 still shows that frame 5 is missing.
        ASSERT_TRUE(QFile::resize(path, (11 * length) + layout.before));
        expectCut(path, whole, cutReport(5, 1, motrack::MovieCutReason::FrameMissing), 5);
    }
}

// A film can show a frame for two or three periods, which only the video says. This complete stream ends with such a
// frame, or with the one after it, and then with frame 6, which was stored before both. FFmpeg's durations include
// the repeats in a transport stream, so no frame is missing.
TEST(MediaMatrix, ReportsNoMissingFrameAfterARepeatedOneInATransportStream)
{
    constexpr const char* CLIP = "mpeg2-ts-bframes.ts";
    constexpr qsizetype CLIP_SIZE = 2820;
    constexpr qsizetype SEVEN_FRAMES = 2632; // Stored as 0, 3, 1, 2, 6, 4 and 5.
    constexpr std::size_t FRAME_6 = 4;       // Where these frames are stored.
    constexpr std::size_t FRAME_4 = 5;
    constexpr std::size_t FRAME_5 = 6;
    constexpr std::int64_t PERIOD = 3600;
    constexpr std::int64_t TIME_5 = 81'000;
    constexpr std::int64_t TIME_6 = TIME_5 + PERIOD;
    struct Film
    {
        const char* name = "";
        std::size_t repeated = 0;
        std::int64_t periods = 0;
        /// Frame 5 has no timestamp. FFmpeg gives it one, from how long frame 4 is shown.
        bool inferred = false;
    };
    constexpr std::array FILMS{
        Film{.name = "frame 5 for two periods", .repeated = FRAME_5, .periods = 2},
        Film{.name = "frame 5 for three periods", .repeated = FRAME_5, .periods = 3},
        Film{.name = "frame 4 for two periods, and frame 5 without a timestamp", .repeated = FRAME_4, .periods = 2, .inferred = true},
    };
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    auto whole = wholeMovie(fixture(CLIP));
    ASSERT_EQ(whole.size(), 8U);
    whole.pop_back();
    for (const auto& film : FILMS)
    {
        SCOPED_TRACE(film.name);
        const auto longer = (film.periods - 1) * PERIOD;
        auto stream = fixtureBytes(CLIP);
        if (film.inferred)
            stream = withoutPesTimestamps(stream, FRAME_5, FRAME_5 + 1);
        stream = withPresentationTimeMoved(withRepeatedPicture(stream, film.repeated, film.periods), FRAME_6, longer);
        ASSERT_EQ(stream.size(), CLIP_SIZE);
        const auto path = writeFile(temporary, "film.ts", stream.first(SEVEN_FRAMES));
        const auto frames = wholeMovie(path);
        ASSERT_EQ(frames.size(), 7U);
        EXPECT_EQ(frames.at(5).presentationTicks, film.inferred ? TIME_5 + longer : TIME_5);
        EXPECT_FALSE(frames.at(5).timeDerived);
        EXPECT_EQ(frames.at(6).presentationTicks, TIME_6 + longer);
        EXPECT_FALSE(frames.at(6).timeDerived);
        for (std::size_t number = 0; number < frames.size(); ++number)
            EXPECT_EQ(frames.at(number).image, whole.at(number).image) << number;
        expectCut(path, frames, std::nullopt, 7); // With the film's own times, which differ from the clip's.
    }
    // Without a repeat, the same gap before frame 6 is a missing frame.
    const auto gap = withPresentationTimeMoved(fixtureBytes(CLIP), FRAME_6, PERIOD);
    ASSERT_EQ(gap.size(), CLIP_SIZE);
    expectCut(writeFile(temporary, "gap.ts", gap.first(SEVEN_FRAMES)), whole, cutReport(6, 1, motrack::MovieCutReason::FrameMissing), 6);
}

// In other containers, the container gives a frame's duration, which may leave out repeats. Here, frame 5 is shown
// for two periods, but its duration is one. FFmpeg's encoder cannot mark it as repeated, so nothing explains the
// gap before frame 6, which was stored before frame 5. The file is still complete.
TEST(MediaMatrix, ReportsNoMissingFrameWhereTheContainerGivesTheDurations)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    auto recipe = recipeOf("mpeg2-ts-bframes.ts");
    recipe.timeBase = {.num = 1, .den = 1000};
    recipe.ticks = {0, 40, 80, 120, 160, 200, 280};
    recipe.sameDurations = true;
    for (const auto* muxer : {"matroska", "mp4"})
    {
        SCOPED_TRACE(muxer);
        recipe.muxer = muxer;
        const auto movie = generate(recipe);
        if (!movie)
            GTEST_SKIP() << "This FFmpeg has no MPEG-2 encoder.";
        const auto path = writeFile(temporary, QString::fromUtf8(muxer), *movie);
        const auto whole = wholeMovie(path);
        ASSERT_EQ(whole.size(), 7U);
        for (std::size_t number = 0; number < whole.size(); ++number)
            EXPECT_EQ(shownNumber(whole.at(number).image, recipe.block, Turn::None), static_cast<int>(number));
        const auto times = indexOf(path).presentationTimes;
        ASSERT_EQ(times.size(), 7U);
        EXPECT_EQ(times.back() - times.front(), std::chrono::milliseconds(280));
        expectCut(path, whole, std::nullopt, 7);
    }
}

// A picture in a transport stream can give its length. One that is shorter was cut, even between two packets, where
// the container shows nothing else. A picture as long as it says is whole.
TEST(MediaMatrix, FindsACutBetweenTwoPacketsOfAPictureThatGivesItsLength)
{
    constexpr qsizetype LENGTH_FIELD = 4;
    constexpr quint16 BEFORE_LENGTH = 6; // The length does not count the bytes up to its own end.
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    auto stream = fixtureBytes(TRANSPORT_CLIP);
    const auto pictures = videoPesPackets(stream);
    ASSERT_EQ(pictures.size(), 8U);
    // Frame 4 is 176 and 29 bytes in its two packets, and frame 7 is 84 bytes in one.
    qToBigEndian<quint16>(176 + 29 - BEFORE_LENGTH, stream.data() + pictures.at(4) + LENGTH_FIELD);
    qToBigEndian<quint16>(84 - BEFORE_LENGTH, stream.data() + pictures.at(7) + LENGTH_FIELD);
    const auto whole = wholeMovie(fixture(TRANSPORT_CLIP));
    const auto path = writeFile(temporary, "lengths.ts", stream);
    expectCut(path, whole, std::nullopt, 8);
    ASSERT_TRUE(QFile::resize(path, 2632)); // Between the two packets of frame 4.
    expectCut(path, whole, cutReport(4, 1), 4);
}

// Without its last byte, this picture is decoded slightly wrong, and the decoder reports nothing. Its first packet
// is not filled up, so the picture goes on in the packet that is cut, and only the container shows it. The second
// packet holds just that byte: zeros before the picture, which MPEG-1 allows, fill up the first one.
TEST(MediaMatrix, LeavesOutAPictureWithoutItsLastByteThatTheDecoderAccepts)
{
    constexpr qsizetype PACKET = 188;
    constexpr qsizetype HEADER = 4;
    constexpr std::size_t PICTURE = 2;
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    auto recipe = recipeOf("mpeg1-ps-ntsc-stamped.mpg");
    recipe.muxer = "mpegts";
    recipe.muxerOptions = "";
    const auto generated = generate(recipe);
    if (!generated)
        GTEST_SKIP() << "This FFmpeg has no MPEG-1 encoder.";
    const auto& stream = *generated;
    const auto pictures = videoPesPackets(stream);
    ASSERT_EQ(pictures.size(), 8U);
    // The picture is in one packet, whose end it fills.
    const auto start = pictures.at(PICTURE);
    const auto packet = start / PACKET * PACKET;
    ASSERT_GT(pictures.at(PICTURE + 1), packet + PACKET);
    const auto pesHeader = stream.sliced(start, PES_HEADER_BYTES + byteAt(stream, start + 8));
    const auto picture = stream.sliced(start + pesHeader.size(), packet + PACKET - start - pesHeader.size());
    const auto counter = byteAt(stream, packet + 3) & 0x0F;
    auto second = stream.sliced(packet, HEADER);
    second[1] = static_cast<char>(byteAt(second, 1) & 0xBF);      // Not the start of a PES packet.
    second[3] = static_cast<char>(0x30 | ((counter + 1) & 0x0F)); // Filling and data.
    second += static_cast<char>(PACKET - HEADER - 2);             // The length of the filling after this byte,
    second += '\0';                                               // its flags, and the filling itself.
    second += QByteArray(PACKET - second.size() - 1, '\xFF') + picture.last(1);
    ASSERT_EQ(second.size(), PACKET);

    const auto path = writeFile(temporary, "complete.ts", stream);
    auto whole = wholeMovie(path);
    ASSERT_EQ(whole.size(), 8U);
    whole.erase(whole.begin() + PICTURE + 1, whole.end());
    // Null packets, which carry nothing: FFmpeg does not recognize a transport stream of fewer than 2040 bytes.
    const auto nothing = (QByteArray::fromHex("471fff10") + QByteArray(PACKET - HEADER, '\xFF')).repeated(12);
    // A clock reference takes the place where the filling would be, but does not fill up the packet.
    for (const auto& clock : {QByteArray(), QByteArray::fromHex("0710000000007e00")})
    {
        SCOPED_TRACE(clock.isEmpty() ? "no clock reference" : "with a clock reference");
        const auto zeros = PACKET - HEADER - clock.size() - pesHeader.size() - (picture.size() - 1);
        ASSERT_GE(zeros, 0);
        auto first = stream.sliced(packet, HEADER);
        first[3] = static_cast<char>((clock.isEmpty() ? 0x10 : 0x30) | counter); // Data, after the clock if there is one.
        first += clock + pesHeader + QByteArray(zeros, '\0') + picture.chopped(1);
        ASSERT_EQ(first.size(), PACKET);
        const auto before = stream.first(packet) + nothing + first;
        const auto shortened = writeFile(temporary, "last-byte.ts", before + second);
        expectCut(shortened, whole, std::nullopt, 3);
        ASSERT_TRUE(QFile::resize(shortened, before.size() + 47));
        expectCut(shortened, whole, cutReport(2, 1), 2);
    }
}

// The last picture of a stream without frame sizes can be too damaged to decode at all. Only that picture is left
// out. Before #415, the whole movie was refused.
TEST(MediaMatrix, LeavesOutALastPictureThatTheDecoderRejects)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    auto stream = fixtureBytes(TRANSPORT_CLIP);
    const auto pictures = videoPesPackets(stream);
    ASSERT_EQ(pictures.size(), 8U);
    const auto slice = stream.indexOf(QByteArray::fromHex("00000161"), pictures.at(7));
    ASSERT_GT(slice, pictures.at(7));
    stream[slice + 3] = '\x7F'; // Unit type 31 instead of 1, which is not defined, so the picture has no slice.
    expectCut(writeFile(temporary, "rejected.ts", stream),
              wholeMovie(fixture(TRANSPORT_CLIP)),
              cutReport(7, 1, motrack::MovieCutReason::LastFrameDamaged),
              7);
}

// Damage before the end changes nothing: the reader returns every frame, as it did before, and reports no cut. The
// decoders report the damage, or the demuxer marks it, in the same ways as at a cut.
TEST(MediaMatrix, ReportsNoCutForDamageBeforeTheEnd)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());

    // Transport stream: the counter in a packet of frame 3 is wrong, as where packets were lost. FFmpeg marks it.
    constexpr qsizetype PACKET = 188;
    auto transport = fixtureBytes(TRANSPORT_CLIP);
    const auto pictures = videoPesPackets(transport);
    ASSERT_EQ(pictures.size(), 8U);
    const auto counter = (pictures.at(3) / PACKET * PACKET) + 3;
    transport[counter] = static_cast<char>(byteAt(transport, counter) ^ 0x08);
    expectCut(writeFile(temporary, "lost-packets.ts", transport), wholeMovie(fixture(TRANSPORT_CLIP)), std::nullopt, 8);

    // A picture in the middle has some of its data overwritten. Its frame and those predicted from it may look
    // wrong, but none is left out. In containers with frame sizes, that is so even for the last frame.
    struct Damage
    {
        const char* file = "";
        int frame = 0;
    };
    constexpr std::array DAMAGES{Damage{.file = "mpeg4-avi.avi", .frame = 2},
                                 Damage{.file = "mpeg4-avi.avi", .frame = 7},
                                 Damage{.file = "msmpeg4v3-avi.avi", .frame = 5},
                                 Damage{.file = "msmpeg4v3-avi.avi", .frame = 7},
                                 Damage{.file = "cinepak-avi.avi", .frame = 3}};
    for (const auto& damage : DAMAGES)
    {
        SCOPED_TRACE(std::string(damage.file) + " frame " + std::to_string(damage.frame));
        auto movie = fixtureBytes(damage.file);
        auto chunk = movie.indexOf("movi") + 4;
        for (int frame = 0; frame < damage.frame; ++frame)
        {
            const auto size = qFromLittleEndian<quint32>(movie.constData() + chunk + 4);
            chunk += 8 + static_cast<qsizetype>(size) + static_cast<qsizetype>(size & 1U);
        }
        const auto size = static_cast<qsizetype>(qFromLittleEndian<quint32>(movie.constData() + chunk + 4));
        ASSERT_EQ(movie.sliced(chunk + 2, 2), "dc");
        movie = withBytes(movie, chunk + 8 + (size * 2 / 3), QByteArray(size / 3, '\x55'));
        ASSERT_FALSE(movie.isEmpty());
        ASSERT_NE(movie, fixtureBytes(damage.file));
        expectComplete(writeFile(temporary, "damaged.avi", movie), 8);
    }
}

// A sample of what every cut of every clip does. However many frames are left, they are the first ones of the whole
// movie, in order and without a difference.
TEST(MediaMatrix, NeverShowsAWrongFrameWhereverAClipIsCut)
{
    constexpr qsizetype CUTS = 16;
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    for (const auto& clip : clips())
    {
        const auto movie = fixtureBytes(clip.file);
        const auto whole = wholeMovie(fixture(clip.file));
        const auto path = writeFile(temporary, QString::fromUtf8(clip.file), movie);
        ASSERT_FALSE(path.isEmpty());
        for (qsizetype cut = 1; cut <= CUTS; ++cut)
        {
            // Closer together near the end, because some files start with a long header.
            const auto bytes = movie.size() - (movie.size() * 9 / 10 * cut * cut / (CUTS * CUTS)) - (cut % 3);
            SCOPED_TRACE(std::string(clip.file) + ", " + std::to_string(bytes) + " bytes");
            ASSERT_TRUE(QFile::resize(path, bytes));
            Rest rest;
            std::optional<motrack::MovieCut> report;
            try
            {
                motrack::VideoReader reader(path);
                rest = readRest(reader);
                report = reader.cut();
            }
            catch (const motrack::VideoError&)
            {
                continue; // Refused.
            }
            ASSERT_LE(rest.frames.size(), whole.size());
            for (std::size_t number = 0; number < rest.frames.size(); ++number)
                EXPECT_EQ(rest.frames.at(number).image, whole.at(number).image) << number;
            const auto index = indexOf(path);
            EXPECT_EQ(static_cast<std::size_t>(index.frameCount), rest.error.empty() ? rest.frames.size() : 0);
            if (rest.error.empty() && report)
                EXPECT_EQ(report->framesKept, index.frameCount);
        }
    }
}

// ---------------------------------------------------------------------------------------------------------
// How much work the checks of a file's end may do (#415). Nothing can cancel them.
// ---------------------------------------------------------------------------------------------------------

using motrack::detail::FileBytes;
using motrack::detail::PartsOf;

constexpr std::array ALL_PARTS{PartsOf::FragmentedMp4, PartsOf::Matroska, PartsOf::Avi, PartsOf::Asf, PartsOf::Flash};

/// A file that the check of this container follows in `parts` small steps. At its end, one more part is complete, or
/// says that it goes on beyond the end of the file.
QByteArray fileOfParts(PartsOf container, qsizetype parts, bool cut)
{
    const auto hex = [](const char* text)
    {
        return QByteArray::fromHex(text);
    };
    const auto number = [](quint64 value)
    {
        QByteArray bytes(8, '\0');
        qToLittleEndian(value, bytes.data());
        return bytes;
    };
    switch (container)
    {
    case PartsOf::FragmentedMp4:
        // Boxes that are only a size and a type: `moof`, then `free`, and `moof` again.
        return hex("00000008") + "moof" + (hex("00000008") + "free").repeated(parts) + hex(cut ? "00000064" : "00000008") + "moof";
    case PartsOf::Matroska:
        // A segment and a cluster without sizes, padding without content, and a block of ten bytes that are missing.
        return hex("1a45dfa380") + hex("1853806701ffffffffffffff") + hex("1f43b67501ffffffffffffff") + hex("ec80").repeated(parts) +
               hex(cut ? "a38a" : "");
    case PartsOf::Avi:
        // A RIFF list without a size, padding without content, and a list of frames that is empty or too long.
        return "RIFF" + hex("ffffffff") + "AVI " + ("JUNK" + hex("00000000")).repeated(parts) + "LIST" +
               hex(cut ? "e8030000" : "04000000") + "movi";
    case PartsOf::Asf:
        // A header of objects without content, and a data object of 124 bytes that says so, or that it has 1000.
        return hex("3026b2758e66cf11a6d900aa0062ce6c") + number(30 + 24 * static_cast<quint64>(parts)) + QByteArray(6, '\0') +
               (QByteArray(16, '\0') + number(24)).repeated(parts) + hex("3626b2758e66cf11a6d900aa0062ce6c") + number(cut ? 1000 : 124) +
               QByteArray(100, '\0');
    case PartsOf::Flash:
        // Audio tags without content, each followed by its length, and the header of one whose content is missing.
        return "FLV" + hex("010500000009") + hex("00000000") + hex("08000000000000000000000000000b").repeated(parts) +
               hex(cut ? "0800006400000000000000" : "");
    }
    return {};
}

// However small its parts are, a file cannot make a check read more than its limit. The check then shows nothing,
// although this file is cut short.
TEST(ContainerParts, StopsAtTheLimitOfReads)
{
    constexpr qsizetype PARTS = qsizetype{4} * FileBytes::MAX_READS;
    constexpr qint64 POSITION = 5;
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    for (const auto container : ALL_PARTS)
    {
        SCOPED_TRACE(static_cast<int>(container));
        QFile file(writeFile(temporary, "parts", fileOfParts(container, PARTS, true)));
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        ASSERT_TRUE(file.seek(POSITION));
        {
            FileBytes bytes(file);
            static_cast<void>(motrack::detail::partsShowCut(container, bytes));
            EXPECT_TRUE(bytes.failed());
            EXPECT_EQ(bytes.reads(), FileBytes::MAX_READS);
            EXPECT_TRUE(bytes.read(0, 1).isEmpty()); // Nothing more is read.
        }
        EXPECT_EQ(file.pos(), POSITION); // FFmpeg's position is put back.
    }
}

// A file with many parts, but within the limit, is followed to its end.
TEST(ContainerParts, FollowsEveryPartWithinTheLimitOfReads)
{
    constexpr int PARTS = 100'000;
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    for (const auto container : ALL_PARTS)
    {
        for (const bool cut : {true, false})
        {
            SCOPED_TRACE(std::to_string(static_cast<int>(container)) + (cut ? " cut" : " complete"));
            QFile file(writeFile(temporary, "parts", fileOfParts(container, PARTS, cut)));
            ASSERT_TRUE(file.open(QIODevice::ReadOnly));
            FileBytes bytes(file);
            EXPECT_EQ(motrack::detail::partsShowCut(container, bytes), cut);
            EXPECT_FALSE(bytes.failed());
            // One read for each part, and a few for the rest of the file.
            EXPECT_GE(bytes.reads(), PARTS);
            EXPECT_LE(bytes.reads(), PARTS + 4);
        }
    }
}

// 256 KB of end codes, the smallest part there is, that lead to something else. Following them again from each one
// would look at about two billion places.
QByteArray hex(const char* text)
{
    return QByteArray::fromHex(text);
}

// Matroska can put its index, tags and seek head between clusters. A cluster cut short after them still shows the cut;
// only the end of what follows the frames does not.
TEST(ContainerParts, MatroskaLooksPastAnIndexBetweenClusters)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto header = hex("1a45dfa380");
    const auto unsized = hex("1853806701ffffffffffffff");
    const auto sized = hex("18538067010000000000ffff");         // Promises more than the file holds.
    const auto cluster = hex("1f43b67585") + hex("e78100a380"); // A timestamp and an empty block.
    const auto cues = hex("1c53bb6b820000");
    const auto cutCluster = hex("1f43b6758a") + hex("e78100"); // Says 10 bytes and has 3.
    const auto cutCues = hex("1c53bb6b8a0000");
    struct Case
    {
        const char* name;
        QByteArray bytes;
        bool cut;
    };
    for (const auto& [name, bytes, cut] :
         {Case{.name = "cluster after an index", .bytes = header + unsized + cluster + cues + cutCluster, .cut = true},
          Case{.name = "sized, cluster after an index", .bytes = header + sized + cluster + cues + cutCluster, .cut = true},
          Case{.name = "cut index", .bytes = header + unsized + cluster + cutCues, .cut = false},
          Case{.name = "sized, cut index", .bytes = header + sized + cluster + cutCues, .cut = false},
          Case{.name = "sized, whole index", .bytes = header + sized + cluster + cues, .cut = false},
          Case{.name = "sized, clusters after an index", .bytes = header + sized + cluster + cues + cluster, .cut = true}})
    {
        SCOPED_TRACE(name);
        QFile file(writeFile(temporary, "parts.mkv", bytes));
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        FileBytes check(file);
        EXPECT_EQ(motrack::detail::partsShowCut(motrack::detail::PartsOf::Matroska, check), cut);
        EXPECT_FALSE(check.failed());
    }
}

namespace
{
/// A transport stream packet of 188 bytes, its payload filled up with zeros, after an adaptation field of `stuffing`
/// bytes when it has one.
QByteArray transportPacket(int id, bool startsPes, const QByteArray& payload, std::optional<int> stuffing = std::nullopt)
{
    QByteArray packet;
    packet.append(char{0x47});
    packet.append(static_cast<char>((startsPes ? 0x40 : 0) | ((id >> 8) & 0x1F)));
    packet.append(static_cast<char>(id & 0xFF));
    if (stuffing)
    {
        packet.append(char{0x30});
        packet.append(static_cast<char>(*stuffing + 1));
        packet.append(char{0x00});
        packet.append(QByteArray(*stuffing, '\xFF'));
    }
    else
    {
        packet.append(char{0x10});
    }
    packet.append(payload.first(std::min(payload.size(), 188 - packet.size())));
    packet.append(QByteArray(188 - packet.size(), '\0'));
    return packet;
}

/// The start of a video PES packet that gives its length, or none.
QByteArray pesStart(int length = 0)
{
    return hex("000001e0") + QByteArray(1, static_cast<char>(length >> 8)) + QByteArray(1, static_cast<char>(length & 0xFF)) +
           hex("800000");
}
} // namespace

// The video's last picture is whole only when its PES packet is known to be: by its length, or because the packet that
// the file ends in starts the next one. Bytes that fill up a packet can come in the middle of a picture.
TEST(TransportStreamTail, StuffingDoesNotShowThatThePictureIsWhole)
{
    constexpr int VIDEO = 0x100;
    constexpr int AUDIO = 0x101;
    const auto others = transportPacket(0, true, {}).repeated(3);
    // A picture in an unsized PES packet, whose second small packet is filled up although it goes on.
    const auto picture = transportPacket(VIDEO, true, pesStart()) + transportPacket(VIDEO, false, {}, 40);
    const auto partial = [](int id, bool startsPes)
    {
        return transportPacket(id, startsPes, {}).first(20);
    };
    struct Case
    {
        const char* name;
        QByteArray bytes;
        bool cut;
        bool whole;
    };
    for (const auto& [name, bytes, cut, whole] :
         {Case{.name = "goes on in the cut packet", .bytes = others + picture + partial(VIDEO, false), .cut = true, .whole = false},
          Case{.name = "the next one starts", .bytes = others + picture + partial(VIDEO, true), .cut = true, .whole = true},
          Case{.name = "cut in another stream", .bytes = others + picture + partial(AUDIO, true), .cut = true, .whole = false},
          Case{.name = "sized and complete",
               .bytes = others + transportPacket(VIDEO, true, pesStart(178)) + partial(AUDIO, true),
               .cut = true,
               .whole = true},
          Case{.name = "sized and short", .bytes = others + transportPacket(VIDEO, true, pesStart(400)), .cut = true, .whole = false},
          Case{.name = "ends after a whole packet", .bytes = others + picture, .cut = false, .whole = true}})
    {
        SCOPED_TRACE(name);
        const auto tail = motrack::detail::checkTransportStreamTail(bytes, VIDEO);
        EXPECT_EQ(tail.cut, cut);
        EXPECT_EQ(tail.lastPictureWhole, whole);
    }
}

TEST(ProgramStreamTail, ChecksNoPlaceTwice)
{
    constexpr qsizetype PLACES = 65'536;
    const auto tail = motrack::detail::checkProgramStreamTail(QByteArray::fromHex("000001b9").repeated(PLACES - 1) + "none");
    EXPECT_FALSE(tail.cut);
    EXPECT_EQ(tail.places, PLACES);
}

// Parts that lead nowhere must not hide a cut that others show, or show one themselves.
TEST(ProgramStreamTail, TriesEveryStartThatCanStillShowACut)
{
    struct Case
    {
        const char* name = nullptr;
        QByteArray bytes;
        bool cut = false;
        qsizetype places = 0;
    };
    const auto end = QByteArray::fromHex("000001b9");
    const auto startCode = QByteArray::fromHex("000001");
    const auto leadsNowhere = end.repeated(1000) + "none"; // 1001 places
    const auto packet = QByteArray::fromHex("000001e0000a") + "0123456789";
    const std::vector<Case> cases{
        {.name = "nothing", .bytes = {}, .cut = false, .places = 0},
        {.name = "a whole packet", .bytes = packet, .cut = false, .places = 1},
        {.name = "a cut packet", .bytes = packet.chopped(1), .cut = true, .places = 1},
        {.name = "a whole packet after a chain that fails", .bytes = leadsNowhere + packet, .cut = false, .places = 1002},
        {.name = "a cut packet after a chain that fails", .bytes = leadsNowhere + packet.chopped(1), .cut = true, .places = 1002},
        // The first packet's data has another start code, from which the next part is cut.
        {.name = "a cut inside a packet whose chain fails",
         .bytes = QByteArray::fromHex("000001e00008000001bd00640000") + "none",
         .cut = true,
         .places = 3},
        // The same, but from the second start code an end code leads to one that the first chain already followed.
        {.name = "two chains that join and fail",
         .bytes = QByteArray::fromHex("000001e00006ffff000001b9") + end + "none",
         .cut = false,
         .places = 4},
        {.name = "a start code at the end after a part", .bytes = end + startCode, .cut = true, .places = 2},
        {.name = "a start code at the end after something else", .bytes = "none" + startCode, .cut = false, .places = 1},
        {.name = "a start code at the end after a chain that fails", .bytes = leadsNowhere + startCode, .cut = false, .places = 1002},
        {.name = "a start code at the end after a part, after a chain that fails",
         .bytes = leadsNowhere + end + startCode,
         .cut = true,
         .places = 1003},
    };
    for (const auto& expected : cases)
    {
        SCOPED_TRACE(expected.name);
        const auto tail = motrack::detail::checkProgramStreamTail(expected.bytes);
        EXPECT_EQ(tail.cut, expected.cut);
        EXPECT_EQ(tail.places, expected.places);
    }
}

/// Padding elements without content. A check needs one read for each.
QByteArray matroskaPadding(qsizetype elements)
{
    return QByteArray::fromHex("ec80").repeated(elements);
}

/// More parts than a check may read.
constexpr qsizetype TOO_MANY_PARTS = qsizetype{4} * FileBytes::MAX_READS;

/// The Matroska clip in pieces, without the index after its only cluster. Its segment says that it has 4 GiB, so any
/// file made from these pieces is cut short. All are empty if the clip is not what this expects.
struct MatroskaPieces
{
    QByteArray beforeCluster;
    /// All eight frames. The first is a key frame.
    QByteArray cluster;
    /// Where the segment's content starts. Places inside the segment count from here.
    qsizetype content = 0;
};

MatroskaPieces matroskaPieces()
{
    constexpr qsizetype ID_SIZE = 4;
    constexpr qsizetype SIZE_SIZE = 8;
    auto movie = fixtureBytes("h264-mkv.mkv");
    const auto segment = movie.indexOf(QByteArray::fromHex("18538067"));
    const auto cluster = movie.indexOf(QByteArray::fromHex("1f43b675"));
    // The index comes after the cluster. Its ID is also in the seek head before the cluster.
    const auto index = movie.indexOf(QByteArray::fromHex("1c53bb6b"), cluster);
    if (segment < 0 || cluster < segment || index < cluster || byteAt(movie, segment + ID_SIZE) != 0x01)
        return {};
    movie = withBytes(movie, segment + ID_SIZE, QByteArray::fromHex("0100000100000000"));
    return {
        .beforeCluster = movie.first(cluster), .cluster = movie.sliced(cluster, index - cluster), .content = segment + ID_SIZE + SIZE_SIZE};
}

// The limit of reads through the reader. After the cluster with all the frames comes padding. With too much of it,
// the check stops early. What it returns then, here that the file is cut short, must not count.
TEST(MediaMatrix, ReportsNoCutWhenACheckReachesItsLimit)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto movie = matroskaPieces();
    ASSERT_FALSE(movie.cluster.isEmpty());
    for (const bool withinLimit : {true, false})
    {
        SCOPED_TRACE(withinLimit ? "within the limit" : "beyond the limit");
        const auto padding = matroskaPadding(withinLimit ? 1000 : TOO_MANY_PARTS);
        const auto path = writeFile(temporary, "padding.mkv", movie.beforeCluster + movie.cluster + padding);
        ASSERT_FALSE(path.isEmpty());
        const auto result = indexOf(path);
        EXPECT_EQ(result.frameCount, 8);
        EXPECT_EQ(result.cut.has_value(), withinLimit);
    }
}

/// How many frames the index and a reader that seeks to the first frame return, and whether both report a cut.
void expectSameEndAfterASeek(const QString& path, int frames, bool cut)
{
    ASSERT_FALSE(path.isEmpty());
    const auto index = indexOf(path);
    EXPECT_EQ(index.frameCount, frames);
    EXPECT_EQ(index.cut.has_value(), cut);
    ASSERT_FALSE(index.presentationTimes.empty());
    motrack::VideoReader reader(path);
    ASSERT_TRUE(reader.seekTo(index.presentationTimes.front()));
    const auto rest = readRest(reader);
    EXPECT_EQ(rest.error, "");
    EXPECT_EQ(static_cast<int>(rest.frames.size()), frames);
    EXPECT_EQ(reader.cut().has_value(), cut);
}

// A check starts at the last key frame, so it finds a cut after it even when more parts than it may read come before
// it. Only a correct position of that frame's packet leads there.
TEST(MediaMatrix, FindsACutAfterMorePartsThanACheckMayRead)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());

    // Flash: empty audio tags come before frame 4, a key frame. The file ends inside the header of frame 6's tag.
    constexpr qsizetype FRAME_4 = 452;
    constexpr qsizetype INSIDE_FRAME_6 = 600;
    constexpr qsizetype TAG_HEADER = 11;
    const auto flash = fixtureBytes("flv1-flv.flv");
    ASSERT_GT(flash.size(), INSIDE_FRAME_6);
    ASSERT_EQ(byteAt(flash, FRAME_4), 0x09);
    ASSERT_EQ(byteAt(flash, FRAME_4 + TAG_HEADER), 0x12); // A key frame in H.263.
    const auto tags = QByteArray::fromHex("08000000000000000000000000000b").repeated(TOO_MANY_PARTS);
    expectSameEndAfterASeek(
        writeFile(temporary, "parts.flv", flash.first(FRAME_4) + tags + flash.sliced(FRAME_4, INSIDE_FRAME_6 - FRAME_4)), 6, true);

    // Matroska, with H.264: the same frames again in a second cluster, 255 ms after the start, after the padding.
    constexpr qsizetype CLUSTER_TIME = 14;
    const auto movie = matroskaPieces();
    ASSERT_GT(movie.cluster.size(), CLUSTER_TIME);
    ASSERT_EQ(movie.cluster.sliced(CLUSTER_TIME - 2, 3), QByteArray::fromHex("e78100"));
    const auto second = withBytes(movie.cluster, CLUSTER_TIME, QByteArray(1, '\xFF'));
    expectSameEndAfterASeek(
        writeFile(temporary, "parts.mkv", movie.beforeCluster + movie.cluster + matroskaPadding(TOO_MANY_PARTS) + second), 16, true);
}

/// How many bytes a Matroska file's own index, its cues, takes with this many entries from matroskaCue().
constexpr qsizetype cuesSize(qsizetype entries)
{
    return 5 + (17 * entries);
}

/// An entry of the cues: a time in milliseconds, and the place of its cluster in the segment's content.
QByteArray matroskaCue(quint16 time, qsizetype cluster)
{
    std::array<char, 2> timeBytes{};
    std::array<char, 4> placeBytes{};
    qToBigEndian(time, timeBytes.data());
    qToBigEndian(static_cast<quint32>(cluster), placeBytes.data());
    return QByteArray::fromHex("bb8fb382") + QByteArray(timeBytes.data(), timeBytes.size()) + QByteArray::fromHex("b789f78101f184") +
           QByteArray(placeBytes.data(), placeBytes.size());
}

/// The pieces' start, followed by cues with these entries (at most seven). The seek head says where the cues are.
QByteArray startWithCues(const MatroskaPieces& movie, const QByteArray& entries)
{
    const auto cuesEntry = QByteArray::fromHex("53ab841c53bb6b53ac82"); // The ID of the cues, and a place of two bytes.
    const auto entry = movie.beforeCluster.indexOf(cuesEntry);
    if (entry < 0 || entries.size() > 126)
        return {};
    std::array<char, 2> place{};
    qToBigEndian(static_cast<quint16>(movie.beforeCluster.size() - movie.content), place.data());
    return withBytes(movie.beforeCluster, entry + cuesEntry.size(), QByteArray(place.data(), place.size())) +
           QByteArray::fromHex("1c53bb6b") + QByteArray(1, static_cast<char>(0x80 | entries.size())) + entries;
}

/// A cluster of 100 bytes that starts at 600 ms. The file ends after its time, so it has no frames.
QByteArray cutMatroskaCluster()
{
    return QByteArray::fromHex("1f43b675e4e7820258");
}

// FFmpeg reads a Matroska file's cues only when it first seeks. Here, they also point at a last cluster that the file
// ends inside, before any frame, and after too much padding. A check that starts there finds the cut. One that starts
// at the last key frame reaches its limit, and that is what every reader does.
TEST(MediaMatrix, ChecksTheEndFromTheSamePlaceAfterASeek)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto movie = matroskaPieces();
    ASSERT_FALSE(movie.cluster.isEmpty());
    const auto first = movie.beforeCluster.size() + cuesSize(2) - movie.content;
    // Without the padding, a check finds the cut from either place.
    for (const auto& padding : {QByteArray(), matroskaPadding(TOO_MANY_PARTS)})
    {
        SCOPED_TRACE(padding.isEmpty() ? "no padding" : "too much padding");
        const auto last = first + movie.cluster.size() + padding.size();
        const auto start = startWithCues(movie, matroskaCue(0, first) + matroskaCue(600, last));
        ASSERT_EQ(start.size() - movie.content, first);
        expectSameEndAfterASeek(
            writeFile(temporary, "cues.mkv", start + movie.cluster + padding + cutMatroskaCluster()), 8, padding.isEmpty());
    }
}

// A seek to a cluster without frames leads straight to the end. The reader then knows no key frame, so its check
// starts at the first part and reaches its limit. Once it has read the last key frame, it checks again from there.
TEST(MediaMatrix, ChecksTheEndAgainAfterASeekThatLedToNoFrame)
{
    constexpr qsizetype CLUSTER_TIME = 14;
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto movie = matroskaPieces();
    ASSERT_GT(movie.cluster.size(), CLUSTER_TIME);
    const auto padding = matroskaPadding(TOO_MANY_PARTS);
    const auto first = movie.beforeCluster.size() + cuesSize(3) - movie.content;
    const auto second = first + movie.cluster.size() + padding.size();
    const auto last = second + movie.cluster.size();
    const auto start = startWithCues(movie, matroskaCue(0, first) + matroskaCue(255, second) + matroskaCue(600, last));
    ASSERT_EQ(start.size() - movie.content, first);
    const auto path =
        writeFile(temporary,
                  "no-frame.mkv",
                  start + movie.cluster + padding + withBytes(movie.cluster, CLUSTER_TIME, QByteArray(1, '\xFF')) + cutMatroskaCluster());
    ASSERT_FALSE(path.isEmpty());
    motrack::VideoReader reader(path);
    ASSERT_TRUE(reader.seekTo(std::chrono::milliseconds(600)));
    EXPECT_FALSE(reader.readNext().has_value());
    ASSERT_TRUE(reader.seekTo(std::chrono::milliseconds(0)));
    const auto rest = readRest(reader);
    EXPECT_EQ(rest.error, "");
    EXPECT_EQ(rest.frames.size(), 16U);
    EXPECT_TRUE(reader.cut().has_value());
}

// ---------------------------------------------------------------------------------------------------------
// Which of the frames at the end of a movie are shown (#415).
// ---------------------------------------------------------------------------------------------------------

using motrack::MovieCutReason;
using motrack::detail::EndFrame;
using motrack::detail::MovieEnd;

/// A frame of 10 ticks that starts at `ticks`, or that the decoder left without a timestamp.
EndFrame endFrame(std::optional<std::int64_t> ticks, std::uint64_t packet, bool heldBack = true, bool damaged = false)
{
    return {.ticks = ticks, .duration = 10, .packet = packet, .damaged = damaged, .heldBack = heldBack};
}

void expectDecision(const std::vector<EndFrame>& frames,
                    const std::optional<EndFrame>& previous,
                    const MovieEnd& end,
                    std::size_t kept,
                    std::optional<MovieCutReason> reason)
{
    const auto decision = motrack::detail::decideEnd(frames, previous, end);
    EXPECT_EQ(decision.kept, kept);
    EXPECT_EQ(decision.reason, reason);
}

TEST(DecideEnd, KeepsEveryFrameWhenNothingShowsACut)
{
    expectDecision({}, std::nullopt, {}, 0, std::nullopt);
    // Held-back frames without a timestamp, after a gap, or first in the movie. A codec without a fixed frame rate
    // may have any interval between two frames.
    expectDecision({endFrame(std::nullopt, 5)}, endFrame(30, 6), {.lastPacket = 6}, 1, std::nullopt);
    expectDecision({endFrame(90, 5), endFrame(200, 7)}, endFrame(30, 6), {.lastPacket = 7}, 2, std::nullopt);
    expectDecision({endFrame(0, 1)}, std::nullopt, {.lastPacket = 1, .fixedFrameRate = true}, 1, std::nullopt);
    // A whole frame that the decoder reports errors in was not damaged by a cut.
    expectDecision({endFrame(40, 5, false, true)}, endFrame(30, 4), {.framesHaveSizes = true, .lastPacket = 5}, 1, std::nullopt);
    // Damage in an earlier frame that the decoder only now returns is not at the end.
    expectDecision({endFrame(40, 4, true, true), endFrame(50, 5)}, endFrame(30, 3), {.lastPacket = 5}, 2, std::nullopt);
    // Some streams make FFmpeg report errors in every frame.
    expectDecision({endFrame(40, 5, false, true)}, endFrame(30, 4, false, true), {.lastPacket = 5}, 1, std::nullopt);
}

TEST(DecideEnd, DropsTheDamagedFrameOfTheLastPacketAndEverythingAfterIt)
{
    constexpr auto DAMAGED = MovieCutReason::LastFrameDamaged;
    expectDecision({endFrame(40, 5, false, true)}, endFrame(30, 4), {.lastPacket = 5}, 0, DAMAGED);
    expectDecision({endFrame(40, 6, false, true), endFrame(50, 5)}, endFrame(30, 4), {.lastPacket = 6}, 0, DAMAGED);
    expectDecision({endFrame(40, 5, false, true)}, std::nullopt, {.lastPacket = 5}, 0, DAMAGED);
    // The stream stops in that frame, so a frame before it that the decoder held back may follow a missing one.
    expectDecision({endFrame(40, 5), endFrame(50, 6, true, true)}, endFrame(30, 4), {.lastPacket = 6}, 1, DAMAGED);
    expectDecision({endFrame(60, 5), endFrame(80, 6, true, true)}, endFrame(30, 4), {.lastPacket = 6}, 0, DAMAGED);
    // The decoder rejected the last packet and returned nothing for it.
    expectDecision({endFrame(60, 5)}, endFrame(30, 6), {.lastPacketRejected = true, .lastPacket = 7}, 0, DAMAGED);
    // When the container shows the cut as well, that is the reason.
    expectDecision({endFrame(40, 5, false, true)}, endFrame(30, 4), {.cut = true, .lastPacket = 5}, 0, MovieCutReason::FileEndsEarly);
}

TEST(DecideEnd, KeepsAHeldBackFrameOfACutMovieOnlyWhereThePreviousFrameEnds)
{
    constexpr auto EARLY = MovieCutReason::FileEndsEarly;
    constexpr MovieEnd CUT{.cut = true, .framesHaveSizes = true, .lastPacket = 6};
    expectDecision({}, endFrame(30, 4), CUT, 0, EARLY);
    // A frame that was not held back follows the one before it, whatever the timestamps say.
    expectDecision({endFrame(90, 6, false), endFrame(std::nullopt, 6, false)}, endFrame(30, 4), CUT, 2, EARLY);
    expectDecision({endFrame(40, 5)}, endFrame(30, 4), CUT, 1, EARLY);
    expectDecision({endFrame(40, 5), endFrame(50, 6)}, endFrame(30, 4), CUT, 2, EARLY);
    // After a gap, and then nothing that follows it.
    expectDecision({endFrame(50, 5), endFrame(60, 6)}, endFrame(30, 4), CUT, 0, EARLY);
    expectDecision({endFrame(40, 5), endFrame(60, 6)}, endFrame(30, 4), CUT, 1, EARLY);
    // Too early, one tick late, without a timestamp, after a frame without one, without a duration, or first.
    expectDecision({endFrame(39, 5)}, endFrame(30, 4), CUT, 0, EARLY);
    expectDecision({endFrame(41, 5)}, endFrame(30, 4), CUT, 0, EARLY);
    expectDecision({endFrame(std::nullopt, 5)}, endFrame(30, 4), CUT, 0, EARLY);
    expectDecision({endFrame(40, 5)}, endFrame(std::nullopt, 4), CUT, 0, EARLY);
    expectDecision({endFrame(30, 5)}, EndFrame{.ticks = 30, .duration = 0, .packet = 4}, CUT, 0, EARLY);
    expectDecision({endFrame(40, 5)}, std::nullopt, CUT, 0, EARLY);
    // The end of the previous frame cannot be represented.
    constexpr auto LATEST = std::numeric_limits<std::int64_t>::max();
    expectDecision({endFrame(LATEST, 5)}, endFrame(LATEST - 5, 4), CUT, 0, EARLY);
}

TEST(DecideEnd, FindsAMissingFrameAtAFixedFrameRateFromTheOrderOfStorage)
{
    constexpr auto MISSING = MovieCutReason::FrameMissing;
    constexpr MovieEnd FIXED{.lastPacket = 6, .fixedFrameRate = true};
    // Stored after the held-back frame and shown before it, with room for one or more frames between them. Times
    // rounded to whole ticks can be one tick apart.
    expectDecision({endFrame(50, 5)}, endFrame(30, 6), FIXED, 0, MISSING);
    expectDecision({endFrame(49, 5)}, endFrame(30, 6), FIXED, 0, MISSING);
    expectDecision({endFrame(90, 5), endFrame(100, 7)}, endFrame(30, 6), FIXED, 0, MISSING);
    // No room for a frame: no gap, less than a frame, and an overlap.
    expectDecision({endFrame(40, 5)}, endFrame(30, 6), FIXED, 1, std::nullopt);
    expectDecision({endFrame(48, 5)}, endFrame(30, 6), FIXED, 1, std::nullopt);
    expectDecision({endFrame(35, 5)}, endFrame(30, 6), FIXED, 1, std::nullopt);
    // Not proven: the earlier frame was stored first, as without B-frames, or has no timestamp.
    expectDecision({endFrame(50, 6)}, endFrame(30, 5), FIXED, 1, std::nullopt);
    expectDecision({endFrame(std::nullopt, 5)}, endFrame(30, 6), FIXED, 1, std::nullopt);
    expectDecision({endFrame(50, 5)}, endFrame(std::nullopt, 6), FIXED, 1, std::nullopt);
    // One tick a frame leaves no room for rounding.
    expectDecision({EndFrame{.ticks = 4, .duration = 1, .packet = 5, .heldBack = true}},
                   EndFrame{.ticks = 3, .duration = 1, .packet = 6},
                   FIXED,
                   1,
                   std::nullopt);
    // Right after a seek nothing was shown before the frame. Packets followed it, and their frames come first.
    constexpr MovieEnd SOUGHT{.lastPacket = 6, .fixedFrameRate = true, .afterSeek = true};
    expectDecision({endFrame(50, 5)}, std::nullopt, SOUGHT, 0, MISSING);
    expectDecision({endFrame(50, 6)}, std::nullopt, SOUGHT, 1, std::nullopt);
    expectDecision({endFrame(40, 5)}, endFrame(30, 6), SOUGHT, 1, std::nullopt);
}

// MPEG-2 can repeat a frame's fields, to show it for 1.5, 2 or 3 frame periods of 10 ticks here. Whether or not its
// duration includes that, the frame that follows it directly is not taken to follow a gap.
TEST(DecideEnd, TakesNoRepeatedFieldsForAMissingFrame)
{
    constexpr auto MISSING = MovieCutReason::FrameMissing;
    constexpr MovieEnd FIXED{.lastPacket = 6, .fixedFrameRate = true};
    constexpr std::int64_t PERIOD = 10;
    const auto repeated = [](std::int64_t ticks, std::int64_t duration, int fields)
    {
        return EndFrame{.ticks = ticks, .duration = duration, .packet = 6, .repeatedFields = fields};
    };
    for (const int fields : {1, 2, 4})
    {
        SCOPED_TRACE(fields);
        const auto shown = PERIOD * (2 + fields) / 2;
        expectDecision({endFrame(30 + shown, 5)}, repeated(30, PERIOD, fields), FIXED, 1, std::nullopt);
        expectDecision({endFrame(30 + shown, 5)}, repeated(30, shown, fields), FIXED, 1, std::nullopt);
    }
    // A gap that is long enough even if the duration leaves out the repeats, and one tick less. The frame ends at 51
    // or 71 at the latest, and the gap must have room for one more of its own duration.
    expectDecision({endFrame(60, 5)}, repeated(30, PERIOD, 2), FIXED, 0, MISSING);
    expectDecision({endFrame(59, 5)}, repeated(30, PERIOD, 2), FIXED, 1, std::nullopt);
    expectDecision({endFrame(90, 5)}, repeated(30, 2 * PERIOD, 2), FIXED, 0, MISSING);
    expectDecision({endFrame(89, 5)}, repeated(30, 2 * PERIOD, 2), FIXED, 1, std::nullopt);
    // The latest end cannot be represented.
    constexpr auto LATEST = std::numeric_limits<std::int64_t>::max();
    expectDecision({endFrame(LATEST, 5)}, repeated(0, LATEST / 2, 4), FIXED, 1, std::nullopt);
    expectDecision({endFrame(LATEST, 5)}, repeated(LATEST - 30, PERIOD, 4), FIXED, 1, std::nullopt);
    // In a cut movie, the next frame must still start exactly where the duration says.
    constexpr MovieEnd CUT{.cut = true, .lastPacket = 6};
    expectDecision({endFrame(50, 5)}, repeated(30, 2 * PERIOD, 2), CUT, 1, MovieCutReason::FileEndsEarly);
    expectDecision({endFrame(50, 5)}, repeated(30, PERIOD, 2), CUT, 0, MovieCutReason::FileEndsEarly);
}

TEST(MediaMatrix, RefusesFilesThatAreNotMovies)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    // Deterministic noise: a linear congruential sequence (Numerical Recipes' constants).
    QByteArray noise;
    std::uint32_t state = 73;
    constexpr int NOISE_BYTES = 64 * 1024;
    for (int index = 0; index < NOISE_BYTES; ++index)
    {
        state = state * 1664525U + 1013904223U;
        noise.push_back(static_cast<char>(state >> 24));
    }
    QByteArray picture;
    QBuffer buffer(&picture);
    ASSERT_TRUE(buffer.open(QIODevice::WriteOnly));
    ASSERT_TRUE(authoredImage(16, 0).save(&buffer, "BMP"));
    const std::array<std::pair<QString, QByteArray>, 5> files{
        std::pair{QString("empty.mp4"), QByteArray()},
        std::pair{QString("text.mov"), QByteArray("This is a text file, not a movie.\n").repeated(200)},
        std::pair{QString("noise.avi"), noise},
        std::pair{QString("picture.mp4"), picture},
        std::pair{QString("project.mkv"), fixtureBytes("../point-mass.trk")}};
    for (const auto& [name, bytes] : files)
    {
        SCOPED_TRACE(name.toStdString());
        const auto path = writeFile(temporary, name, bytes);
        ASSERT_FALSE(path.isEmpty());
        const auto result = readAll(path, 1);
        EXPECT_EQ(result.frames, 0);
        EXPECT_FALSE(result.error.empty());
        EXPECT_EQ(indexOf(path).frameCount, 0);
    }
}

// The containers and decoders of the rows docs/media-formats.md marks as supported, which any FFmpeg MoTrack can
// be built against has: the pinned one and a system FFmpeg from 6.1. What else the pinned build contains is in the
// generator's report, not asserted here.
TEST(MediaMatrix, BuildHasTheDemuxersAndDecodersOfTheSupportedRows)
{
    QByteArrayList demuxers;
    void* state = nullptr;
    while (const auto* demuxer = av_demuxer_iterate(&state))
        demuxers += QByteArray(demuxer->name).split(',');
    for (const auto& name : QByteArray("mov mp4 3gp matroska avi asf flv mpeg mpegts").split(' '))
        EXPECT_TRUE(demuxers.contains(name)) << name.constData();
    for (const auto& name :
         QByteArray("h264 hevc mjpeg mpeg4 msmpeg4v2 msmpeg4 wmv1 wmv2 flv h263 mpeg1video mpeg2video prores ffv1 rawvideo "
                    "qtrle cinepak svq1 rpza msvideo1 huffyuv")
             .split(' '))
        EXPECT_NE(avcodec_find_decoder_by_name(name.constData()), nullptr) << name.constData();
}

/// What the reader and the index report for a movie, as text for the generator's report.
std::string describe(const QString& path, int block, Turn turn)
{
    std::string text;
    try
    {
        motrack::VideoReader reader(path);
        const auto base = reader.timeBase();
        text += "  time base " + std::to_string(base.numerator) + "/" + std::to_string(base.denominator) + "\n";
        while (const auto frame = reader.readNext())
        {
            text += "  frame " + std::to_string(frame->ordinal) + " ticks " +
                    (frame->presentationTicks ? std::to_string(*frame->presentationTicks) : std::string("none")) + " size " +
                    std::to_string(frame->image.width()) + "x" + std::to_string(frame->image.height());
            if (frame->image.size() == displayedSize(block, turn))
            {
                const auto number = shownNumber(frame->image, block, turn);
                text += " shows " + std::to_string(number) + " worst " + std::to_string(worstDifference(frame->image, block, turn, number));
            }
            text += '\n';
        }
    }
    catch (const motrack::VideoError& error)
    {
        text += std::string("  VideoError: ") + error.what() + "\n";
    }
    const auto index = indexOf(path);
    text += "  index: " + std::to_string(index.frameCount) + " frames, " + std::to_string(index.frameTimes.size()) + " times, base " +
            std::to_string(index.timeBase.numerator) + "/" + std::to_string(index.timeBase.denominator) + ", precision " +
            std::to_string(index.timeBase.precisionNumerator) + "/" + std::to_string(index.timeBase.precisionDenominator) + "\n";
    return text;
}

std::string describeBuild()
{
    const auto version = avcodec_version();
    std::string text = "libavcodec " + std::to_string(version >> 16) + "." + std::to_string((version >> 8) & 0xff) + "." +
                       std::to_string(version & 0xff) + "\n" + avcodec_configuration() + "\n\nvideo decoders:";
    void* state = nullptr;
    while (const auto* codec = av_codec_iterate(&state))
    {
        if (av_codec_is_decoder(codec) != 0 && codec->type == AVMEDIA_TYPE_VIDEO)
            text += std::string(" ") + codec->name;
    }
    text += "\n\nvideo encoders:";
    state = nullptr;
    while (const auto* codec = av_codec_iterate(&state))
    {
        if (av_codec_is_encoder(codec) != 0 && codec->type == AVMEDIA_TYPE_VIDEO)
            text += std::string(" ") + codec->name;
    }
    text += "\n\ndemuxers:";
    state = nullptr;
    while (const auto* demuxer = av_demuxer_iterate(&state))
        text += std::string(" ") + demuxer->name;
    return text + "\n\n";
}

// Writes every clip this machine can encode, and report.txt with what the build contains and what the reader
// makes of each clip, into the directory MOTRACK_MEDIA_FIXTURE_OUTPUT names. tests/fixtures/media/README.md
// says when to use it. The expectations in clips() are not taken from that report.
TEST(MediaMatrixFixtures, RegeneratesTheClipsOnRequest)
{
    const auto output = qEnvironmentVariable("MOTRACK_MEDIA_FIXTURE_OUTPUT");
    if (output.isEmpty())
        GTEST_SKIP() << "Set MOTRACK_MEDIA_FIXTURE_OUTPUT to a directory to regenerate the media fixtures.";
    const QDir directory(output);
    ASSERT_TRUE(directory.mkpath("."));
    auto report = describeBuild();
    for (const auto& recipe : recipes())
    {
        report += std::string(recipe.file) + " (" + recipe.encoder + ")\n";
        generatorLog().clear();
        av_log_set_callback(collectLog);
        std::optional<QByteArray> movie;
        std::string failure;
        try
        {
            movie = generate(recipe);
        }
        catch (const std::exception& error)
        {
            failure = error.what();
        }
        av_log_set_callback(av_log_default_callback);
        report += generatorLog();
        if (!movie)
        {
            report += "  not generated: " + (failure.empty() ? std::string("this FFmpeg has no such encoder") : failure) + "\n";
            continue;
        }
        const auto path = directory.filePath(QString::fromUtf8(recipe.file));
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(file.write(*movie), movie->size());
        file.close();
        report += "  " + std::to_string(movie->size()) + " bytes, sha256 " + sha256(*movie).toStdString() + "\n";
        report += describe(path, recipe.block, recipe.turn);
    }
    QFile file(directory.filePath("report.txt"));
    ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(QByteArray::fromStdString(report));
}

} // namespace
