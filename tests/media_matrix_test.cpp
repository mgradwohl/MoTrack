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
        paint(*frame, recipe, static_cast<int>(number));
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

/// Moves the timestamps of the PES packets from number `first` on by `ticks` of the 90 kHz clock. A timestamp is
/// 33 bits in five bytes: four bits that say which it is, then 3, 15 and 15 bits, each followed by a marker bit.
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
            const auto field = at + PES_HEADER_BYTES + (which * 5);
            if (field + 5 > bytes.size())
                return {};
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
        }
    }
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
QByteArray indexFirst(const char* file)
{
    constexpr qsizetype BOX_HEADER = 8;
    const auto movie = fixtureBytes(file);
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
        // Cut at three quarters of the file, which is two bytes into the fourth H.264 frame's data: the index
        // promises more than the file holds.
        const auto cut =
            writeFile(temporary, QString::fromUtf8("cut-index-first-") + QString::fromUtf8(file), movie.first(movie.size() * 3 / 4));
        ASSERT_FALSE(cut.isEmpty());
        if (std::string_view(file) == "h264-mp4-ntsc.mp4")
            EXPECT_EQ(indexOf(cut).frameCount, 0); // Refused: the H.264 decoder rejects the incomplete frame.
    }
}

// #415: a file cut short in a container that is read as a stream opens as a shorter movie, and its last frame can
// repeat an earlier picture (Flash Video, AVI, H.264 in a transport stream) or a frame can be missing (MPEG-2 in a
// transport stream). Whether to refuse such a file or to open it with a warning is that issue's decision; this
// expects a refusal. Each cut here can be told from a whole movie: it ends inside a frame's data or inside a
// box, or it leaves an index that promises more frames than the file holds. A transport stream cut between two
// pictures cannot.
TEST(MediaMatrix, DISABLED_DoesNotOpenAClipCutShortInAStreamingContainerAsAWholeMovie)
{
    const QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    constexpr std::array CUTS{Cut{.file = "h264-mkv.mkv", .percent = 90},
                              Cut{.file = "ffv1-mkv-bgr0.mkv", .percent = 50},
                              Cut{.file = "h264-ts.ts", .percent = 72},
                              Cut{.file = "mpeg2-ts-bframes.ts", .percent = 75},
                              Cut{.file = "h264-mp4-fragmented.mp4", .percent = 75},
                              Cut{.file = "flv1-flv.flv", .percent = 90},
                              Cut{.file = "h264-avi.avi", .percent = 97},
                              Cut{.file = "msmpeg4v3-avi.avi", .percent = 97},
                              Cut{.file = "cinepak-avi.avi", .percent = 97},
                              Cut{.file = "mjpeg-avi.avi", .percent = 75}};
    for (const auto& cut : CUTS)
    {
        SCOPED_TRACE(std::string(cut.file) + " at " + std::to_string(cut.percent) + "%");
        const auto path = cutShort(temporary, cut);
        ASSERT_FALSE(path.isEmpty());
        EXPECT_EQ(indexOf(path).frameCount, 0);
    }
    // With the index first: after the third H.264 frame exactly, 60 bytes before the end of the second Motion
    // JPEG frame, and 56 bytes before the end of the last one, which open as 3, 2 and all 8 frames.
    struct IndexFirstCut
    {
        const char* file = "";
        qsizetype bytes = 0;
    };
    constexpr std::array INDEX_FIRST{IndexFirstCut{.file = "h264-mp4-ntsc.mp4", .bytes = 1630},
                                     IndexFirstCut{.file = "mjpeg-mov-capture.mov", .bytes = 1300},
                                     IndexFirstCut{.file = "mjpeg-mov-capture.mov", .bytes = 3000}};
    for (const auto& cut : INDEX_FIRST)
    {
        SCOPED_TRACE(std::string(cut.file) + " with its index first, " + std::to_string(cut.bytes) + " bytes");
        const auto path = writeFile(temporary,
                                    QString::fromUtf8("%1-bytes-of-%2").arg(cut.bytes).arg(QString::fromUtf8(cut.file)),
                                    indexFirst(cut.file).first(cut.bytes));
        ASSERT_FALSE(path.isEmpty());
        EXPECT_EQ(indexOf(path).frameCount, 0);
    }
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
