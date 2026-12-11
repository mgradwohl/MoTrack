#include "library/content_kind.hpp"
#include "library/file_names.hpp"
#include "utf8_path.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
namespace library = motrack::library;
using library::ContentGroup;
using library::ContentKind;
using library::SniffedContent;
using namespace std::string_literals;
using namespace std::string_view_literals;

/// The first SNIFF_BYTES of a fixture, as the service passes them.
std::string fixtureStart(std::string_view relative)
{
    std::ifstream stream(motrack::utf8Path(MOTRACK_FIXTURES) / motrack::utf8Path(relative), std::ios::binary);
    EXPECT_TRUE(stream.good()) << relative;
    std::string bytes(library::SNIFF_BYTES, '\0');
    stream.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    bytes.resize(static_cast<std::size_t>(stream.gcount()));
    return bytes;
}

SniffedContent sniffed(ContentKind kind, std::string_view extension)
{
    return {.kind = kind, .extension = extension};
}

std::string xmlControl(std::string_view className)
{
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<object class=\"" + std::string(className) + "\">\n</object>\n";
}

std::string bmpHeader(std::uint32_t informationSize)
{
    std::string bytes = "BM";
    bytes.resize(14, '\0');
    for (int shift = 0; shift < 32; shift += 8)
    {
        bytes += static_cast<char>((informationSize >> static_cast<unsigned>(shift)) & 0xFFU);
    }
    return bytes;
}

/// Packets of `size` bytes with the sync byte after `prefix` bytes, as the movie reader's three layouts have them.
std::string transportStream(std::size_t packets, std::size_t size = 188, std::size_t prefix = 0)
{
    std::string bytes;
    for (std::size_t packet = 0; packet < packets; ++packet)
    {
        std::string one(size, '\xFF');
        std::fill_n(one.begin(), prefix, '\0');
        one[prefix] = '\x47';
        bytes += one;
    }
    return bytes;
}
} // namespace

TEST(LibraryContentKind, RealFilesAreRecognized)
{
    const std::vector<std::pair<std::string_view, SniffedContent>> files = {
        {"movie.trk", sniffed(ContentKind::TrackerExperiment, ".trk")},
        {"point-mass.trk", sniffed(ContentKind::TrackerExperiment, ".trk")},
        {"archive.trz", sniffed(ContentKind::Zip, ".zip")},
        {"vfr.mp4", sniffed(ContentKind::QuickTime, ".mp4")},
        {"media/h264-mp4-ntsc.mp4", sniffed(ContentKind::QuickTime, ".mp4")},
        {"media/h264-mp4-fragmented.mp4", sniffed(ContentKind::QuickTime, ".mp4")},
        {"media/h264-mov-portrait-vfr.mov", sniffed(ContentKind::QuickTime, ".mov")},
        {"media/mjpeg-mov-capture.mov", sniffed(ContentKind::QuickTime, ".mov")},
        {"media/h263-3gp.3gp", sniffed(ContentKind::QuickTime, ".mp4")},
        {"media/h264-mkv.mkv", sniffed(ContentKind::Matroska, ".mkv")},
        {"media/h264-avi.avi", sniffed(ContentKind::Avi, ".avi")},
        {"media/wmv2-asf.wmv", sniffed(ContentKind::Asf, ".wmv")},
        {"media/flv1-flv.flv", sniffed(ContentKind::Flv, ".flv")},
        {"media/mpeg1-ps-ntsc.mpg", sniffed(ContentKind::MpegProgramStream, ".mpg")},
        {"media/h264-ts.ts", sniffed(ContentKind::MpegTransportStream, ".ts")},
        {"media/mpeg2-ts-bframes.ts", sniffed(ContentKind::MpegTransportStream, ".ts")},
        {"library/collection-tree.xml", sniffed(ContentKind::LibraryCollection, ".xml")},
        {"library/library-my.xml", sniffed(ContentKind::LibraryFile, ".xml")},
        {"library/html/osp-generated.html", sniffed(ContentKind::Html, ".html")},
        {"media/README.md", sniffed(ContentKind::Unknown, "")},
        {"media/SHA256SUMS", sniffed(ContentKind::Unknown, "")},
    };
    for (const auto& [file, expected] : files)
    {
        EXPECT_EQ(library::sniffContent(fixtureStart(file)), expected) << file;
    }
}

TEST(LibraryContentKind, EverySignatureIsRecognizedAndItsPrefixIsNot)
{
    std::string mxf = "\x06\x0E\x2B\x34\x02\x05\x01\x01\x0D\x01\x02\x01\x01"s;
    const std::vector<std::pair<std::string, SniffedContent>> starts = {
        {"PK\x03\x04", sniffed(ContentKind::Zip, ".zip")},
        {"PK\x05\x06", sniffed(ContentKind::Zip, ".zip")},
        {"%PDF-", sniffed(ContentKind::Pdf, ".pdf")},
        {"\x89PNG\r\n\x1A\n", sniffed(ContentKind::Png, ".png")},
        {"\xFF\xD8\xFF", sniffed(ContentKind::Jpeg, ".jpg")},
        {"GIF87a", sniffed(ContentKind::Gif, ".gif")},
        {"GIF89a", sniffed(ContentKind::Gif, ".gif")},
        {bmpHeader(40), sniffed(ContentKind::Bmp, ".bmp")},
        {bmpHeader(124), sniffed(ContentKind::Bmp, ".bmp")},
        {"\0\0\0\x18"
         "ftypisom"s,
         sniffed(ContentKind::QuickTime, ".mp4")},
        {"\0\0\0\x14"
         "ftypqt  "s,
         sniffed(ContentKind::QuickTime, ".mov")},
        {"\0\0\0\x08"
         "wide\0\0\0\0"s,
         sniffed(ContentKind::QuickTime, ".mp4")},
        {"\x1A\x45\xDF\xA3"s, sniffed(ContentKind::Matroska, ".mkv")},
        {"\x1A\x45\xDF\xA3\x9F\x42\x86\x81\x01\x42\x82\x84webm"s, sniffed(ContentKind::Matroska, ".webm")},
        {"RIFF\0\0\0\0AVI "s, sniffed(ContentKind::Avi, ".avi")},
        {"\x30\x26\xB2\x75\x8E\x66\xCF\x11\xA6\xD9\x00\xAA\x00\x62\xCE\x6C"s, sniffed(ContentKind::Asf, ".wmv")},
        {"FLV\x01", sniffed(ContentKind::Flv, ".flv")},
        {"\0\0\x01\xBA"s, sniffed(ContentKind::MpegProgramStream, ".mpg")},
        {transportStream(3).substr(0, (2 * 188) + 1), sniffed(ContentKind::MpegTransportStream, ".ts")},
        {transportStream(3, 192, 4).substr(0, 4 + (2 * 192) + 1), sniffed(ContentKind::MpegTransportStream, ".ts")},
        {transportStream(3, 204).substr(0, (2 * 204) + 1), sniffed(ContentKind::MpegTransportStream, ".ts")},
        {"OggS", sniffed(ContentKind::Ogg, ".ogv")},
        {".RMF", sniffed(ContentKind::RealMedia, ".rm")},
        {mxf, sniffed(ContentKind::Mxf, ".mxf")},
        {"YUV4MPEG2 ", sniffed(ContentKind::Y4m, ".y4m")},
    };
    for (const auto& [start, expected] : starts)
    {
        EXPECT_EQ(library::sniffContent(start), expected) << start;
        // Each start is its signature's shortest: any shorter start is something else (WebM's is Matroska's ".mkv").
        for (std::size_t length = 0; length < start.size(); ++length)
        {
            EXPECT_NE(library::sniffContent(std::string_view(start).substr(0, length)), expected) << start << " cut to " << length;
        }
    }
    // Near misses.
    EXPECT_EQ(library::sniffContent(bmpHeader(41)).kind, ContentKind::Unknown) << "an unknown BMP header size";
    EXPECT_EQ(library::sniffContent("BM, a text").kind, ContentKind::Unknown);
    EXPECT_EQ(library::sniffContent(transportStream(2)).kind, ContentKind::Unknown) << "two packets are not enough";
    EXPECT_EQ(library::sniffContent(transportStream(3, 192)).kind, ContentKind::Unknown) << "192-byte packets need their timestamp";
    // The EBML header's DocType in any size encoding (RFC 8794), padded or not; any other DocType, or one after the end
    // of the header, is Matroska.
    const std::vector<std::pair<std::string, std::string_view>> ebml = {
        {"\x1A\x45\xDF\xA3\x8C\x42\x86\x81\x01\x42\x82\x40\x04webm"s, ".webm"},
        {"\x1A\x45\xDF\xA3\x40\x0B\x42\x86\x81\x01\x42\x82\x84webm"s, ".webm"},
        {"\x1A\x45\xDF\xA3\x8A\x42\x82\x86webm\0\0\x42\x86\x81\x01"s, ".webm"},
        {"\x1A\x45\xDF\xA3\x8F\x42\x86\x81\x01\x42\x82\x88matroska"s, ".mkv"},
        {"\x1A\x45\xDF\xA3\x8C\x42\x86\x81\x01\x42\x82\x85webmx"s, ".mkv"},
        {"\x1A\x45\xDF\xA3\x84\x42\x86\x81\x01\x42\x82\x84webm"s, ".mkv"},
        {"\x1A\x45\xDF\xA3\x00"s, ".mkv"},
    };
    for (std::size_t index = 0; index < ebml.size(); ++index)
    {
        EXPECT_EQ(library::sniffContent(ebml[index].first), sniffed(ContentKind::Matroska, ebml[index].second)) << "EBML case " << index;
    }
    auto broken = transportStream(5);
    broken[std::size_t{188} * 3] = 'x';
    EXPECT_EQ(library::sniffContent(broken).kind, ContentKind::Unknown);
    EXPECT_EQ(library::sniffContent("RIFF\0\0\0\0WAVE"s).kind, ContentKind::Unknown) << "audio is not a movie";
    EXPECT_EQ(library::sniffContent("%pdf-1.7").kind, ContentKind::Unknown);
    EXPECT_EQ(library::sniffContent(" %PDF-1.7").kind, ContentKind::Unknown);
    EXPECT_EQ(library::sniffContent("MZ\x90\0"s).kind, ContentKind::Unknown) << "a Windows program";
    EXPECT_EQ(library::sniffContent("#!/bin/sh\n").kind, ContentKind::Unknown);
    EXPECT_EQ(library::sniffContent("").kind, ContentKind::Unknown);
}

TEST(LibraryContentKind, XmlControlIsClassifiedByItsRootClass)
{
    EXPECT_EQ(library::sniffContent(xmlControl("org.opensourcephysics.cabrillo.tracker.TrackerPanel")),
              sniffed(ContentKind::TrackerExperiment, ".trk"));
    EXPECT_EQ(library::sniffContent(xmlControl("org.opensourcephysics.cabrillo.tracker.TFrame")),
              sniffed(ContentKind::TrackerTabset, ".trk"));
    EXPECT_EQ(library::sniffContent(xmlControl("org.opensourcephysics.tools.LibraryCollection")),
              sniffed(ContentKind::LibraryCollection, ".xml"));
    EXPECT_EQ(library::sniffContent(xmlControl("org.opensourcephysics.tools.Library")), sniffed(ContentKind::LibraryFile, ".xml"));
    EXPECT_EQ(library::sniffContent(xmlControl("org.opensourcephysics.tools.LibraryResource")),
              sniffed(ContentKind::OtherXmlControl, ".xml"));
    EXPECT_EQ(library::sniffContent(xmlControl("org.opensourcephysics.tools.Library2")).kind, ContentKind::OtherXmlControl);

    // The prolog in its forms: a byte order mark, no declaration, comments, processing instructions, a DOCTYPE, and
    // the class among other attributes, in single quotes, with spaces around '='.
    const std::string panel = "org.opensourcephysics.cabrillo.tracker.TrackerPanel";
    const std::vector<std::string> experiments = {
        "\xEF\xBB\xBF" + xmlControl(panel),
        "<object class=\"" + panel + "\"/>",
        " \r\n\t<?xml version='1.0'?><!-- a comment --><?other x?>\n<!DOCTYPE object>\n<object class=\"" + panel + "\">",
        "<object id=\"1\" class = '" + panel + "' version=\"6\">",
        "<object\nclass=\"" + panel + "\">",
        R"(<object name="a>b" class=")" + panel + "\">",
        "<object name='a\">b' class=\"" + panel + "\">",
    };
    for (const auto& start : experiments)
    {
        EXPECT_EQ(library::sniffContent(start).kind, ContentKind::TrackerExperiment) << start;
    }
    // Not reached, or not an XMLControl root.
    const std::vector<std::string> unknown = {
        "<?xml version=\"1.0\"?>",
        R"(<?xml version="1.0"?><objects class=")" + panel + "\">",
        R"(<?xml version="1.0"?><property class=")" + panel + "\">",
        R"(<?xml version="1.0"?><object name="x">)",
        R"(<?xml version="1.0"?><object class=")" + panel,
        "<?xml version=\"1.0\"?><object class=" + panel + ">",
        R"(<?xml version="1.0"?><!-- unclosed <object class=")" + panel + "\">",
        R"(<!DOCTYPE object [<!ENTITY x "y">]><object class=")" + panel + "\">",
        "text <object class=\"" + panel + "\">",
        "<?xml version=\"1.0\"?>" + std::string(library::SNIFF_BYTES, ' ') + "<object class=\"" + panel + "\">",
    };
    for (const auto& start : unknown)
    {
        EXPECT_EQ(library::sniffContent(start).kind, ContentKind::Unknown) << start.substr(0, 120);
    }
    // A class written with a character reference is not one XMLControl writes.
    EXPECT_EQ(library::sniffContent("<object class=\"org.opensourcephysics.tools.Library&#67;ollection\">").kind,
              ContentKind::OtherXmlControl);
}

TEST(LibraryContentKind, HtmlIsRecognizedAsTheMimeSniffingStandardDoes)
{
    for (const auto* start : {"<!DOCTYPE html>",
                              "<!doctype HTML>",
                              "<html>",
                              "<HTML lang=\"en\">",
                              "<head>",
                              "<script>",
                              "<iframe src=x>",
                              "<h1>T",
                              "<div>",
                              "<font>",
                              "<table>",
                              "<a href=x>",
                              "<style>",
                              "<title>T",
                              "<b>",
                              "<body>",
                              "<br>",
                              "<p>",
                              "<!-- x -->",
                              "<!-->",
                              "\xEF\xBB\xBF<html>",
                              " \t\r\n\f<p>x",
                              "<?xml version=\"1.0\"?>\n<!DOCTYPE html>\n<html xmlns=\"http://www.w3.org/1999/xhtml\">"})
    {
        EXPECT_EQ(library::sniffContent(start), sniffed(ContentKind::Html, ".html")) << start;
    }
    for (const auto* start : {"<abbr>", "<html", "<p", "<pre>", "<!DOCTYPE htmlx>", "x<html>", "<?xml version=\"1.0\"?><svg>", "<h2>"})
    {
        EXPECT_EQ(library::sniffContent(start).kind, ContentKind::Unknown) << start;
    }
}

TEST(LibraryContentKind, OnlyTheFirstBytesAreRead)
{
    // A signature is matched at the start only, and a transport stream is judged by its packets within the bytes.
    std::string late(library::SNIFF_BYTES, 'x');
    late += "%PDF-";
    EXPECT_EQ(library::sniffContent(late).kind, ContentKind::Unknown);
    auto stream = transportStream(40);
    stream[std::size_t{188} * 30] = 'x'; // past SNIFF_BYTES
    EXPECT_EQ(library::sniffContent(stream).kind, ContentKind::MpegTransportStream);
}

TEST(LibraryContentKind, EveryKindHasAGroup)
{
    const std::vector<std::pair<ContentKind, ContentGroup>> groups = {
        {ContentKind::Unknown, ContentGroup::Unknown},
        {ContentKind::TrackerExperiment, ContentGroup::Experiment},
        {ContentKind::TrackerTabset, ContentGroup::Tabset},
        {ContentKind::LibraryCollection, ContentGroup::Collection},
        {ContentKind::LibraryFile, ContentGroup::Library},
        {ContentKind::OtherXmlControl, ContentGroup::Other},
        {ContentKind::Zip, ContentGroup::Archive},
        {ContentKind::QuickTime, ContentGroup::Movie},
        {ContentKind::Matroska, ContentGroup::Movie},
        {ContentKind::Avi, ContentGroup::Movie},
        {ContentKind::Asf, ContentGroup::Movie},
        {ContentKind::Flv, ContentGroup::Movie},
        {ContentKind::MpegProgramStream, ContentGroup::Movie},
        {ContentKind::MpegTransportStream, ContentGroup::Movie},
        {ContentKind::Ogg, ContentGroup::Movie},
        {ContentKind::RealMedia, ContentGroup::Movie},
        {ContentKind::Mxf, ContentGroup::Movie},
        {ContentKind::Y4m, ContentGroup::Movie},
        {ContentKind::Png, ContentGroup::Image},
        {ContentKind::Jpeg, ContentGroup::Image},
        {ContentKind::Gif, ContentGroup::Image},
        {ContentKind::Bmp, ContentGroup::Image},
        {ContentKind::Pdf, ContentGroup::Document},
        {ContentKind::Html, ContentGroup::Document},
    };
    for (const auto& [kind, group] : groups)
    {
        EXPECT_EQ(library::contentGroup(kind), group) << static_cast<int>(kind);
    }
}

TEST(LibraryFileNames, TheNameIsMadeByMoTrack)
{
    const auto experiment = sniffed(ContentKind::TrackerExperiment, ".trk");
    const auto mp4 = sniffed(ContentKind::QuickTime, ".mp4");
    const auto png = sniffed(ContentKind::Png, ".png");
    const auto jpeg = sniffed(ContentKind::Jpeg, ".jpg");
    const SniffedContent unknown{};
    const std::string replacement = "\xEF\xBF\xBD";
    struct NameCase
    {
        std::string proposed;
        SniffedContent content;
        std::string name;
    };
    const std::vector<NameCase> cases = {
        // The extension is the content's, or another spelling of it.
        {.proposed = "pendulum.trk", .content = experiment, .name = "pendulum.trk"},
        {.proposed = "pendulum", .content = experiment, .name = "pendulum.trk"},
        {.proposed = "pendulum.TRK", .content = experiment, .name = "pendulum.TRK"},
        {.proposed = "pendulum.xml", .content = experiment, .name = "pendulum.trk"},
        {.proposed = "movie.mov", .content = mp4, .name = "movie.mov"},
        {.proposed = "movie.avi", .content = mp4, .name = "movie.mp4"},
        {.proposed = "photo.JPEG", .content = jpeg, .name = "photo.JPEG"},
        {.proposed = "photo.png", .content = jpeg, .name = "photo.jpg"},
        {.proposed = "evil.exe", .content = png, .name = "evil.png"},
        {.proposed = "x.zip", .content = sniffed(ContentKind::Zip, ".trz"), .name = "x.trz"},
        // Unrecognized content keeps an inert extension, and otherwise gets ".download".
        {.proposed = "notes.TXT", .content = unknown, .name = "notes.TXT"},
        {.proposed = "data.csv", .content = unknown, .name = "data.csv"},
        {.proposed = "evil.exe", .content = unknown, .name = "evil.exe.download"},
        {.proposed = "evil.txt.lnk", .content = unknown, .name = "evil.txt.lnk.download"},
        {.proposed = "page.html", .content = unknown, .name = "page.html.download"},
        {.proposed = "run.sh", .content = unknown, .name = "run.sh.download"},
        {.proposed = "report", .content = unknown, .name = "report.download"},
        // Only the base name; nothing chooses a directory.
        {.proposed = "a/b/pendulum.trk", .content = experiment, .name = "pendulum.trk"},
        {.proposed = R"(..\..\Windows\evil.trk)", .content = experiment, .name = "evil.trk"},
        {.proposed = "/etc/", .content = experiment, .name = "download.trk"},
        // Characters: controls removed, Windows's reserved ones replaced, invalid UTF-8 as U+FFFD.
        {.proposed = "a:b.trk", .content = experiment, .name = "a_b.trk"},
        {.proposed = "x.trk:stream", .content = unknown, .name = "x.trk_stream.download"},
        {.proposed = "a<b>c|d?e*f\"g.txt", .content = unknown, .name = "a_b_c_d_e_f_g.txt"},
        {.proposed = "a\x01"
                     "b\x7F"
                     "c\xC2\x85"
                     "d.txt",
         .content = unknown,
         .name = "abcd.txt"},
        {.proposed = std::string("a\0b.txt", 7), .content = unknown, .name = "ab.txt"},
        {.proposed = "a\xFF"
                     "b.txt",
         .content = unknown,
         .name = "a" + replacement + "b.txt"},
        {.proposed = "a\xE2\x82"
                     ".txt",
         .content = unknown,
         .name = "a" + replacement + ".txt"},
        {.proposed = "caf\xC3\xA9.trk", .content = experiment, .name = "caf\xC3\xA9.trk"},
        // Invisible format characters: a right-to-left override, isolates, zero-width characters, a byte order mark.
        {.proposed = "invoice\xE2\x80\xAEgpj.exe", .content = unknown, .name = "invoicegpj.exe.download"},
        {.proposed = "a\xE2\x81\xA6"
                     "b\xE2\x81\xA9"
                     "c\xE2\x80\x8B"
                     "d\xE2\x80\x8F"
                     "e\xEF\xBB\xBF.txt",
         .content = unknown,
         .name = "abcde.txt"},
        {.proposed = "\xD8\x9C"
                     "x\xE2\x81\xA0.trk",
         .content = experiment,
         .name = "x.trk"},
        {.proposed = "a\xE2\x80\x8A"
                     "b.txt",
         .content = unknown,
         .name = "a\xE2\x80\x8A"
                 "b.txt"},
        // Leading and trailing dots and spaces.
        {.proposed = "  ..hidden.trk. . ", .content = experiment, .name = "hidden.trk"},
        {.proposed = ".bashrc", .content = unknown, .name = "bashrc.download"},
        {.proposed = "name .trk", .content = experiment, .name = "name.trk"},
        {.proposed = "...", .content = unknown, .name = "download.download"},
        {.proposed = "", .content = experiment, .name = "download.trk"},
        // Windows devices.
        {.proposed = "NUL.trk", .content = experiment, .name = "_NUL.trk"},
        {.proposed = "con .trk", .content = experiment, .name = "_con.trk"},
        {.proposed = "com1", .content = unknown, .name = "_com1.download"},
        {.proposed = "aux.txt", .content = unknown, .name = "_aux.txt"},
        {.proposed = "LPT\xC2\xB9.png", .content = png, .name = "_LPT\xC2\xB9.png"},
        {.proposed = "console.trk", .content = experiment, .name = "console.trk"},
        {.proposed = "nul.txt.exe", .content = unknown, .name = "_nul.txt.exe.download"},
    };
    for (const auto& testCase : cases)
    {
        EXPECT_EQ(library::fileNameFor(testCase.proposed, testCase.content), testCase.name) << testCase.proposed;
    }
}

TEST(LibraryFileNames, ANameHasAtMost150Characters)
{
    const auto experiment = sniffed(ContentKind::TrackerExperiment, ".trk");
    EXPECT_EQ(library::fileNameFor(std::string(300, 'a') + ".trk", experiment), std::string(146, 'a') + ".trk");
    EXPECT_EQ(library::fileNameFor(std::string(146, 'a') + ".trk", experiment), std::string(146, 'a') + ".trk");
    // Several bytes a character: cut at a character boundary, at 150 characters or 255 bytes, whichever comes first.
    const auto repeat = [](std::string_view text, int count)
    {
        std::string all;
        for (int index = 0; index < count; ++index)
        {
            all += text;
        }
        return all;
    };
    EXPECT_EQ(library::fileNameFor(repeat("\xC3\xA9", 200) + ".txt", {}), repeat("\xC3\xA9", 125) + ".txt"); // 254 bytes
    EXPECT_EQ(library::fileNameFor(repeat("\xE6\xBC\xA2", 200) + ".trk", experiment), repeat("\xE6\xBC\xA2", 83) + ".trk");
    EXPECT_EQ(library::fileNameFor(repeat("\xF0\x9F\x98\x80", 100) + ".txt", {}), repeat("\xF0\x9F\x98\x80", 62) + ".txt");
    EXPECT_EQ(library::fileNameFor("a" + repeat("\xC3\xA9", 200) + ".txt", {}), "a" + repeat("\xC3\xA9", 125) + ".txt"); // 255
    // A cut that leaves a trailing dot or space drops it.
    EXPECT_EQ(library::fileNameFor(std::string(145, 'a') + ". b.trk", experiment), std::string(145, 'a') + ".trk");
    // ".download" counts too.
    EXPECT_EQ(library::fileNameFor(std::string(300, 'a') + ".exe", {}), std::string(141, 'a') + ".download");
    for (const auto* proposed : {"x", "x.trk", "x.exe"})
    {
        const auto name = library::fileNameFor(std::string(1000, 'y') + proposed, {});
        EXPECT_LE(name.size(), library::MAX_FILE_NAME_CHARACTERS) << proposed;
    }
    for (const auto* character : {"\xC3\xA9", "\xE6\xBC\xA2", "\xF0\x9F\x98\x80"})
    {
        for (const auto* extension : {".trk", ".exe", ""})
        {
            const auto name = library::fileNameFor(repeat(character, 300) + extension, {});
            EXPECT_LE(name.size(), library::MAX_FILE_NAME_BYTES) << character << extension;
        }
    }
}

TEST(LibraryFileNames, InertExtensions)
{
    for (const auto* extension : {".txt",  "txt",  ".TXT", ".csv", ".xml", ".pdf",  ".png", ".jpg", ".jpeg", ".gif", ".bmp",
                                  ".mp4",  ".m4v", ".mov", ".3gp", ".mkv", ".webm", ".avi", ".wmv", ".asf",  ".flv", ".mpg",
                                  ".mpeg", ".ts",  ".ogv", ".ogg", ".rm",  ".mxf",  ".y4m", ".trk", ".trz",  ".trp"})
    {
        EXPECT_TRUE(library::isInertExtension(extension)) << extension;
    }
    for (const auto* extension : {"",     ".",   ".exe", ".lnk", ".url", ".html", ".htm", ".svg",  ".js", ".bat", ".cmd",
                                  ".ps1", ".sh", ".app", ".jar", ".zip", ".docm", ".scr", ".txtx", ".tx", ".mp4 "})
    {
        EXPECT_FALSE(library::isInertExtension(extension)) << extension;
    }
}
