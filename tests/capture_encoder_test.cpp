#include "capture_encoder.hpp"

#include "capture_pipeline.hpp"
#include "video_reader.hpp"

#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QTemporaryDir>
#include <QtEndian>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <vector>

namespace
{

using std::chrono::microseconds;

// Independent expectations: each frame time is the camera time relative to the first frame,
// rounded to the 1/90000 s QuickTime track timescale.
constexpr std::array<std::int64_t, 5> CAMERA_TIMES{1'000'000, 1'033'333, 1'070'000, 1'099'000, 1'140'500};
constexpr std::array<double, 5> EXPECTED_SECONDS{0.0, 3000.0 / 90000, 6300.0 / 90000, 8910.0 / 90000, 12645.0 / 90000};

QImage solid(QColor color, int width = 64, int height = 48)
{
    QImage image(width, height, QImage::Format_RGB32);
    image.fill(color);
    return image;
}

void expectColor(QRgb actual, int red, int green, int blue, int tolerance)
{
    EXPECT_NEAR(qRed(actual), red, tolerance);
    EXPECT_NEAR(qGreen(actual), green, tolerance);
    EXPECT_NEAR(qBlue(actual), blue, tolerance);
}

// A 4:2:0 or 4:2:2 frame of one colour in the given plane layout.
struct PlanarFrame
{
    std::vector<std::uint8_t> luma;
    std::vector<std::uint8_t> first;
    std::vector<std::uint8_t> second;
    motrack::CaptureImage image;
};

PlanarFrame planar(motrack::CapturePixelFormat format, std::uint8_t y, std::uint8_t u, std::uint8_t v, int width = 16, int height = 8)
{
    using motrack::CapturePixelFormat;
    PlanarFrame frame;
    frame.image = {.width = width, .height = height, .format = format};
    const auto lumaSize = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    if (format == CapturePixelFormat::Nv12 || format == CapturePixelFormat::Nv21)
    {
        frame.luma.assign(lumaSize, y);
        for (int i = 0; i < width * height / 4; ++i)
        {
            frame.first.push_back(format == CapturePixelFormat::Nv12 ? u : v);
            frame.first.push_back(format == CapturePixelFormat::Nv12 ? v : u);
        }
        frame.image.planes = {frame.luma.data(), frame.first.data(), nullptr};
        frame.image.strides = {width, width, 0};
    }
    else if (format == CapturePixelFormat::Yuyv || format == CapturePixelFormat::Uyvy)
    {
        for (int i = 0; i < width * height / 2; ++i)
        {
            const std::array<std::uint8_t, 4> yuyv{y, u, y, v};
            const std::array<std::uint8_t, 4> uyvy{u, y, v, y};
            const auto& pair = format == CapturePixelFormat::Yuyv ? yuyv : uyvy;
            frame.luma.insert(frame.luma.end(), pair.begin(), pair.end());
        }
        frame.image.planes = {frame.luma.data(), nullptr, nullptr};
        frame.image.strides = {width * 2, 0, 0};
    }
    else
    {
        const auto rows = format == CapturePixelFormat::Yuv422p ? height : height / 2;
        const auto chroma = static_cast<std::size_t>(width / 2) * static_cast<std::size_t>(rows);
        frame.luma.assign(lumaSize, y);
        // YV12 stores V before U.
        frame.first.assign(chroma, format == CapturePixelFormat::Yv12 ? v : u);
        frame.second.assign(chroma, format == CapturePixelFormat::Yv12 ? u : v);
        frame.image.planes = {frame.luma.data(), frame.first.data(), frame.second.data()};
        frame.image.strides = {width, width / 2, width / 2};
    }
    return frame;
}

TEST(CaptureEncoder, RecordsTheCameraFrameTimesThatTheMovieIndexReports)
{
    QTemporaryDir temporary;
    const auto path = temporary.filePath(QString::fromUtf8("capture-測定.mov"));
    const std::array colors{QColor(200, 60, 30), QColor(30, 200, 60), QColor(60, 30, 200), QColor(220, 220, 40), QColor(40, 40, 40)};
    motrack::CaptureSummary summary;
    {
        motrack::CaptureEncoder encoder(path);
        for (std::size_t frame = 0; frame < CAMERA_TIMES.size(); ++frame)
        {
            const auto image = solid(colors.at(frame));
            ASSERT_TRUE(encoder.write(motrack::captureImageFromQImage(image), microseconds{CAMERA_TIMES.at(frame)}));
        }
        summary = encoder.finish();
    }
    EXPECT_EQ(summary.frames, 5);
    EXPECT_EQ(summary.duration, microseconds{140'500});
    const std::atomic_bool cancelled{false};
    const auto index = motrack::buildMovieIndex(path, motrack::VideoOrientation::Display, cancelled);
    ASSERT_EQ(index.frameCount, 5);
    ASSERT_EQ(index.frameTimes.size(), 5u);
    for (std::size_t frame = 0; frame < EXPECTED_SECONDS.size(); ++frame)
        EXPECT_NEAR(index.frameTimes.at(frame), EXPECTED_SECONDS.at(frame), 1e-9) << frame;
    // Camera times use the 1/90000 s ticks (33.333 ms is not a whole millisecond), so they keep it as their precision.
    EXPECT_EQ(index.timeBase,
              (motrack::FrameTimeBase{.numerator = 1,
                                      .denominator = motrack::CaptureEncoder::TIMESCALE,
                                      .precisionNumerator = 1,
                                      .precisionDenominator = motrack::CaptureEncoder::TIMESCALE}));
    motrack::VideoReader reader(path);
    for (const auto& color : colors)
    {
        const auto decoded = reader.readNext();
        ASSERT_TRUE(decoded);
        EXPECT_EQ(decoded->image.size(), QSize(64, 48));
        // Motion JPEG at the fixed quantizer keeps flat colours within a few levels.
        expectColor(decoded->image.pixel(32, 24), color.red(), color.green(), color.blue(), 6);
    }
}

/// A drive that takes `space` bytes beyond the end of the file, and more after `room` was added once.
struct FullDrive
{
    std::int64_t space = 0;
    std::int64_t room = 0;
    int asked = 0;

    motrack::CaptureOutput output()
    {
        return {.makeRoom =
                    [this]
                {
                    ++asked;
                    space += room;
                    return room > 0;
                },
                .write = [this](QFile& file, const char* bytes, std::int64_t size) -> std::int64_t
                {
                    const auto growth = std::max<std::int64_t>(0, file.pos() + size - file.size());
                    const auto fits = growth <= space ? size : std::max<std::int64_t>(0, size - (growth - space));
                    space -= std::min(growth, space);
                    const auto written = file.write(bytes, fits);
                    return fits == size ? written : -1; // Some of it is on the drive, and nobody says how much.
                }};
    }
};

/// A frame that does not compress well, so that the movie soon needs more than FFmpeg's buffer.
QImage noise(int seed)
{
    QImage image(128, 96, QImage::Format_RGB32);
    std::uint32_t value = 12'345u + static_cast<std::uint32_t>(seed);
    for (int y = 0; y < image.height(); ++y)
        for (int x = 0; x < image.width(); ++x)
        {
            value = value * 1'664'525u + 1'013'904'223u;
            image.setPixel(x, y, 0xff000000u | (value >> 8));
        }
    return image;
}

/// Frames with uneven times until the encoder wants to stop, then the end of the movie. The number of frames.
int recordUntilFull(motrack::CaptureEncoder& encoder, int limit)
{
    int frames = 0;
    while (frames < limit && !encoder.madeRoom())
    {
        EXPECT_TRUE(encoder.write(motrack::captureImageFromQImage(noise(frames)), microseconds{frames * 33'000 + frames % 3 * 1'000}));
        ++frames;
    }
    EXPECT_EQ(encoder.finish().frames, frames);
    return frames;
}

void expectWholeMovie(const QString& path, int frames)
{
    const std::atomic_bool cancelled{false};
    const auto index = motrack::buildMovieIndex(path, motrack::VideoOrientation::Display, cancelled);
    ASSERT_EQ(index.frameTimes.size(), static_cast<std::size_t>(frames));
    for (int frame = 0; frame < frames; ++frame)
        EXPECT_NEAR(index.frameTimes.at(static_cast<std::size_t>(frame)), frame * 0.033 + frame % 3 * 0.001, 1.0 / 180'000) << frame;
    motrack::VideoReader reader(path);
    for (int frame = 0; frame < frames; ++frame)
        EXPECT_TRUE(reader.readNext()) << frame;
}

TEST(CaptureEncoder, AFullDriveLosesNoFrameIfRoomCanBeMade)
{
    QTemporaryDir temporary;
    const auto path = temporary.filePath("full.mov");
    std::int64_t whole = 0;
    {
        motrack::CaptureEncoder encoder(path);
        ASSERT_EQ(recordUntilFull(encoder, 40), 40);
        whole = QFileInfo(path).size();
    }
    ASSERT_GT(whole, 200'000);
    // In the first bytes, in the middle of the frames, in the last of them, and in the index.
    for (const auto space : {std::int64_t{0}, std::int64_t{10}, std::int64_t{70'000}, whole / 2, whole - 5'000, whole - 100, whole - 1})
    {
        SCOPED_TRACE(space);
        FullDrive drive{.space = space, .room = 1'000'000};
        motrack::CaptureEncoder encoder(path, drive.output());
        const auto frames = recordUntilFull(encoder, 40);
        EXPECT_EQ(drive.asked, 1);
        EXPECT_TRUE(encoder.madeRoom());
        expectWholeMovie(path, frames);
    }
}

TEST(CaptureEncoder, TheReserveIsEnoughForTheFramesThatWaitInTheEncoder)
{
    // 4K frames that hardly compress, as fast as possible, so that every thread of the encoder holds one.
    QImage image(3840, 2160, QImage::Format_RGB32);
    std::uint32_t value = 1;
    for (int y = 0; y < image.height(); ++y)
        for (auto& pixel : std::span(reinterpret_cast<QRgb*>(image.scanLine(y)), static_cast<std::size_t>(image.width())))
        {
            value = value * 1'664'525u + 1'013'904'223u;
            pixel = 0xff000000u | (value >> 8);
        }
    QTemporaryDir temporary;
    const auto path = temporary.filePath("4k.mov");
    FullDrive drive{.space = 20'000'000, .room = motrack::RECORDING_RESERVE};
    motrack::CaptureEncoder encoder(path, drive.output());
    int frames = 0;
    for (; frames < 30 && !encoder.madeRoom(); ++frames)
        ASSERT_TRUE(encoder.write(motrack::captureImageFromQImage(image), microseconds{frames * 33'000}));
    ASSERT_TRUE(encoder.madeRoom());
    EXPECT_EQ(encoder.finish().frames, frames);
    RecordProperty("reserveLeft", std::to_string(drive.space));
    const std::atomic_bool cancelled{false};
    EXPECT_EQ(motrack::buildMovieIndex(path, motrack::VideoOrientation::Display, cancelled).frameTimes.size(),
              static_cast<std::size_t>(frames));
}

TEST(CaptureEncoder, AFullDriveWithoutRoomIsAnError)
{
    QTemporaryDir temporary;
    for (const std::int64_t room : {0, 10})
    {
        SCOPED_TRACE(room);
        FullDrive drive{.space = 100'000, .room = room};
        motrack::CaptureEncoder encoder(temporary.filePath("full.mov"), drive.output());
        EXPECT_THROW((void)recordUntilFull(encoder, 40), motrack::VideoError);
        EXPECT_EQ(drive.asked, 1);
        EXPECT_FALSE(encoder.madeRoom());
    }
}

TEST(CaptureEncoder, TheIndexNeedsFewBytesForEachFrame)
{
    QTemporaryDir temporary;
    const auto path = temporary.filePath("index.mov");
    constexpr int FRAMES = 5'000;
    {
        motrack::CaptureEncoder encoder(path);
        // Frames of different sizes and times need the most space.
        const std::array images{noise(1), solid(Qt::gray, 128, 96)};
        for (int frame = 0; frame < FRAMES; ++frame)
        {
            const auto& image = images.at(static_cast<std::size_t>(frame % 2));
            ASSERT_TRUE(encoder.write(motrack::captureImageFromQImage(image), microseconds{frame * 33'000 + frame % 2 * 1'000}));
        }
        ASSERT_EQ(encoder.finish().frames, FRAMES);
    }
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    std::int64_t index = 0;
    for (std::int64_t position = 0; position + 8 <= file.size();)
    {
        ASSERT_TRUE(file.seek(position));
        const auto head = file.read(16);
        std::int64_t size = qFromBigEndian<quint32>(head.constData());
        if (size == 1)
            size = qFromBigEndian<qint64>(head.constData() + 8);
        ASSERT_GE(size, 8);
        if (head.mid(4, 4) == "moov")
            index = size;
        position += size;
    }
    RecordProperty("indexBytes", std::to_string(index));
    EXPECT_GT(index, FRAMES * 12); // Otherwise, this test does not measure the worst case.
    EXPECT_LE(index, FRAMES * motrack::CaptureEncoder::INDEX_BYTES_PER_FRAME + 4'096) << index;
}

TEST(CaptureEncoder, WholeMillisecondCameraTimesIndexWithMillisecondPrecision)
{
    // A camera clock of whole milliseconds at 30 fps (0, 33, 67, 100 ms...) written in 1/90000 s ticks, as a
    // Matroska capture remuxed into a finer time base would be: FFmpeg reports the 1/90000 s time base, and the index
    // infers from the timestamps that they are only precise to 1 ms (#335).
    QTemporaryDir temporary;
    const auto path = temporary.filePath("milliseconds.mov");
    constexpr int FRAMES = 8;
    {
        motrack::CaptureEncoder encoder(path);
        for (int frame = 0; frame < FRAMES; ++frame)
        {
            const auto milliseconds = std::llround(frame * 1000.0 / 30.0);
            ASSERT_TRUE(encoder.write(motrack::captureImageFromQImage(solid(QColor(10 * frame, 80, 160))),
                                      microseconds{5'000'000 + milliseconds * 1000}));
        }
        EXPECT_EQ(encoder.finish().frames, FRAMES);
    }
    const std::atomic_bool cancelled{false};
    const auto index = motrack::buildMovieIndex(path, motrack::VideoOrientation::Encoded, cancelled);
    ASSERT_EQ(index.frameCount, FRAMES);
    ASSERT_EQ(index.frameTimes.size(), static_cast<std::size_t>(FRAMES));
    for (int frame = 0; frame < FRAMES; ++frame)
        EXPECT_NEAR(
            index.frameTimes.at(static_cast<std::size_t>(frame)), static_cast<double>(std::llround(frame * 1000.0 / 30.0)) / 1000.0, 1e-9)
            << frame;
    EXPECT_EQ(
        index.timeBase,
        (motrack::FrameTimeBase{
            .numerator = 1, .denominator = motrack::CaptureEncoder::TIMESCALE, .precisionNumerator = 1, .precisionDenominator = 1000}));
    EXPECT_EQ(index.timeBase.resolutionSeconds(), 0.001);
}

TEST(CaptureEncoder, SkipsFramesWhoseTimeDoesNotAdvanceAndRefusesANewFrameSize)
{
    QTemporaryDir temporary;
    const auto path = temporary.filePath("repeats.mov");
    motrack::CaptureEncoder encoder(path);
    const auto image = solid(Qt::gray);
    const auto larger = solid(Qt::gray, 128, 96);
    EXPECT_TRUE(encoder.write(motrack::captureImageFromQImage(image), microseconds{500}));
    EXPECT_FALSE(encoder.write(motrack::captureImageFromQImage(image), microseconds{505})); // Same 1/90000 s tick.
    EXPECT_FALSE(encoder.write(motrack::captureImageFromQImage(image), microseconds{100}));
    // Scaling a resized frame would distort the recorded geometry; the encoder refuses it.
    EXPECT_THROW((void)encoder.write(motrack::captureImageFromQImage(larger), microseconds{20'500}), motrack::VideoError);
    EXPECT_TRUE(encoder.write(motrack::captureImageFromQImage(image), microseconds{20'500}));
    const auto summary = encoder.finish();
    EXPECT_EQ(summary.frames, 2);
    EXPECT_EQ(summary.duration, microseconds{20'000});
    EXPECT_THROW((void)encoder.finish(), motrack::VideoError);
    EXPECT_THROW((void)encoder.write(motrack::captureImageFromQImage(image), microseconds{90'000}), motrack::VideoError);
    const std::atomic_bool cancelled{false};
    const auto index = motrack::buildMovieIndex(path, motrack::VideoOrientation::Display, cancelled);
    ASSERT_EQ(index.frameTimes.size(), 2u);
    EXPECT_NEAR(index.frameTimes.back(), 1800.0 / 90000, 1e-9);
    motrack::VideoReader reader(path);
    (void)reader.readNext();
    const auto second = reader.readNext();
    ASSERT_TRUE(second);
    EXPECT_EQ(second->image.size(), QSize(64, 48));
}

TEST(CaptureEncoder, ReportsUnwritableFilesAndUnusableFrames)
{
    QTemporaryDir temporary;
    EXPECT_THROW((void)motrack::CaptureEncoder(temporary.filePath("missing/clip.mov")), motrack::VideoError);
    {
        motrack::CaptureEncoder empty(temporary.filePath("empty.mov"));
        EXPECT_EQ(empty.finish().frames, 0);
    }
    motrack::CaptureEncoder encoder(temporary.filePath("frames.mov"));
    auto missing = planar(motrack::CapturePixelFormat::Nv12, 81, 90, 240);
    missing.image.planes[1] = nullptr;
    EXPECT_THROW((void)encoder.write(missing.image, microseconds{0}), motrack::VideoError);
    EXPECT_THROW((void)encoder.write(motrack::CaptureImage{}, microseconds{0}), motrack::VideoError);
    EXPECT_EQ(motrack::captureImageFromQImage(QImage(8, 8, QImage::Format_Mono)).width, 0);
}

TEST(CaptureEncoder, RecordsVideoRangeCameraFramesAsFullRangeJpeg)
{
    // The movie stores JPEG (full-range) samples, so a video-range camera frame must be expanded when it is recorded:
    // luma 16 is black, 235 white and 126 mid grey. Layouts that swscale can copy or repack without scaling must not
    // skip that conversion (#373). Decoding the recording gives the grey level a user would measure.
    using motrack::CapturePixelFormat;
    QTemporaryDir temporary;
    const auto recorded = [&temporary](CapturePixelFormat format, std::uint8_t luma, bool fullRange)
    {
        const auto path =
            temporary.filePath(QStringLiteral("range-%1-%2-%3.mov").arg(static_cast<int>(format)).arg(luma).arg(fullRange ? 1 : 0));
        auto frame = planar(format, luma, 128, 128, 64, 48);
        frame.image.fullRange = fullRange;
        {
            motrack::CaptureEncoder encoder(path);
            EXPECT_TRUE(encoder.write(frame.image, microseconds{0}));
            EXPECT_TRUE(encoder.write(frame.image, microseconds{33'333}));
            static_cast<void>(encoder.finish());
        }
        motrack::VideoReader reader(path);
        const auto decoded = reader.readNext();
        return decoded ? decoded->image.pixel(32, 24) : qRgb(255, 0, 255);
    };
    for (const auto format : {CapturePixelFormat::Yuv420p,
                              CapturePixelFormat::Yv12,
                              CapturePixelFormat::Yuv422p,
                              CapturePixelFormat::Nv12,
                              CapturePixelFormat::Nv21,
                              CapturePixelFormat::Yuyv,
                              CapturePixelFormat::Uyvy})
    {
        SCOPED_TRACE(static_cast<int>(format));
        expectColor(recorded(format, 16, false), 0, 0, 0, 3);
        expectColor(recorded(format, 235, false), 255, 255, 255, 3);
        expectColor(recorded(format, 126, false), 128, 128, 128, 3);
        // A full-range source is stored as it is.
        expectColor(recorded(format, 0, true), 0, 0, 0, 3);
        expectColor(recorded(format, 255, true), 255, 255, 255, 3);
        expectColor(recorded(format, 128, true), 128, 128, 128, 3);
    }
}

TEST(CaptureEncoder, BuildsOneScalerContextWhileTheFrameLayoutIsUnchanged)
{
    // swscale rewrites a context's options when it initializes it (a padded RGB layout becomes the alpha layout), so
    // comparing them with the next frame's never matched and every frame built a new context (#369).
    using motrack::CapturePixelFormat;
    QTemporaryDir temporary;
    const QImage padded = solid(QColor(40, 90, 200)); // RGB with a padding byte (Bgrx on little-endian hosts).
    const QImage rgba = padded.convertToFormat(QImage::Format_RGBA8888);
    QImage gray(64, 48, QImage::Format_Grayscale8);
    gray.fill(120);
    const auto yuv = planar(CapturePixelFormat::Nv12, 120, 128, 128, 64, 48);
    for (const auto format : {CapturePixelFormat::Bgrx, CapturePixelFormat::Rgba, CapturePixelFormat::Nv12, CapturePixelFormat::Gray8})
    {
        SCOPED_TRACE(static_cast<int>(format));
        motrack::CaptureEncoder encoder(temporary.filePath(QStringLiteral("contexts-%1.mov").arg(static_cast<int>(format))));
        const auto frame = format == CapturePixelFormat::Nv12    ? yuv.image
                           : format == CapturePixelFormat::Gray8 ? motrack::captureImageFromQImage(gray)
                           : format == CapturePixelFormat::Rgba  ? motrack::captureImageFromQImage(rgba)
                                                                 : motrack::captureImageFromQImage(padded);
        for (int index = 0; index < 5; ++index)
        {
            ASSERT_TRUE(encoder.write(frame, microseconds{index * 33'333}));
        }
        EXPECT_EQ(encoder.contextsCreated(), 1);
        static_cast<void>(encoder.finish());
    }
    // The preview converter keeps its context too, and builds another only when the frame's parameters change.
    motrack::CaptureConverter converter;
    const auto video = planar(CapturePixelFormat::Nv12, 81, 90, 240, 64, 48);
    auto full = planar(CapturePixelFormat::Nv12, 81, 90, 240, 64, 48);
    full.image.fullRange = true;
    for (int index = 0; index < 4; ++index)
    {
        static_cast<void>(converter.toImage(video.image, {}));
    }
    EXPECT_EQ(converter.contextsCreated(), 1);
    static_cast<void>(converter.toImage(full.image, {}));
    static_cast<void>(converter.toImage(full.image, {}));
    EXPECT_EQ(converter.contextsCreated(), 2);
    static_cast<void>(converter.toImage(video.image, QSize(32, 24)));
    EXPECT_EQ(converter.contextsCreated(), 3);
    // Padded RGB and RGBA frames at an odd preview width, where swscale also adds flags of its own.
    for (const auto* image : {&padded, &rgba})
    {
        motrack::CaptureConverter odd;
        for (int index = 0; index < 4; ++index)
        {
            EXPECT_EQ(odd.toImage(motrack::captureImageFromQImage(*image), QSize(33, 48)).width(), 33);
        }
        EXPECT_EQ(odd.contextsCreated(), 1);
    }
}

TEST(CaptureConverter, ConvertsCameraLayoutsAndRangesToPreviewImages)
{
    using motrack::CapturePixelFormat;
    motrack::CaptureConverter converter;
    const auto convert = [&converter](const motrack::CaptureImage& image)
    {
        return converter.toImage(image, {}).pixel(4, 4);
    };
    // BT.601 video-range red, its full-range equivalent, blue in planar layouts (YV12 swaps the chroma
    // planes), and mid grey in the packed layouts.
    expectColor(convert(planar(CapturePixelFormat::Nv12, 81, 90, 240).image), 255, 0, 0, 12);
    auto full = planar(CapturePixelFormat::Nv21, 76, 85, 255);
    full.image.fullRange = true;
    expectColor(convert(full.image), 255, 0, 0, 12);
    expectColor(convert(planar(CapturePixelFormat::Yuv420p, 41, 240, 110).image), 0, 0, 255, 12);
    expectColor(convert(planar(CapturePixelFormat::Yv12, 41, 240, 110).image), 0, 0, 255, 12);
    expectColor(convert(planar(CapturePixelFormat::Yuv422p, 41, 240, 110).image), 0, 0, 255, 12);
    expectColor(convert(planar(CapturePixelFormat::Yuyv, 126, 128, 128).image), 128, 128, 128, 4);
    expectColor(convert(planar(CapturePixelFormat::Uyvy, 126, 128, 128).image), 128, 128, 128, 4);
    QImage gray(8, 8, QImage::Format_Grayscale8);
    gray.fill(200);
    expectColor(convert(motrack::captureImageFromQImage(gray)), 200, 200, 200, 1);
    auto rgba = solid(QColor(10, 120, 250)).convertToFormat(QImage::Format_RGBA8888);
    expectColor(convert(motrack::captureImageFromQImage(rgba)), 10, 120, 250, 1);
    for (const auto format : {CapturePixelFormat::Argb,
                              CapturePixelFormat::Xrgb,
                              CapturePixelFormat::Abgr,
                              CapturePixelFormat::Xbgr,
                              CapturePixelFormat::Rgbx,
                              CapturePixelFormat::Bgrx,
                              CapturePixelFormat::Bgra})
    {
        // Byte order: the alpha or padding byte is opaque, the others are 10, 120 and 250 in name order.
        std::vector<std::uint8_t> pixels;
        for (int pixel = 0; pixel < 8 * 8; ++pixel)
            switch (format)
            {
            case CapturePixelFormat::Argb:
            case CapturePixelFormat::Xrgb:
                pixels.insert(pixels.end(), {255, 10, 120, 250});
                break;
            case CapturePixelFormat::Abgr:
            case CapturePixelFormat::Xbgr:
                pixels.insert(pixels.end(), {255, 250, 120, 10});
                break;
            case CapturePixelFormat::Rgbx:
                pixels.insert(pixels.end(), {10, 120, 250, 255});
                break;
            default:
                pixels.insert(pixels.end(), {250, 120, 10, 255});
                break;
            }
        const motrack::CaptureImage image{.width = 8, .height = 8, .format = format, .planes = {pixels.data()}, .strides = {32}};
        SCOPED_TRACE(static_cast<int>(format));
        expectColor(convert(image), 10, 120, 250, 1);
    }
    const auto large = solid(Qt::white, 64, 48);
    EXPECT_EQ(converter.toImage(motrack::captureImageFromQImage(large), {32, 32}).size(), QSize(32, 24));
    EXPECT_EQ(converter.toImage(motrack::captureImageFromQImage(large), {640, 480}).size(), QSize(64, 48));
}

} // namespace
