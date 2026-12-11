#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

/// What a downloaded or local file is, decided by its content (slice I6.4 of docs/library-browser.md, §4
/// "Downloads and archives"; #92). The declared type, `download_filename`, `Content-Disposition`, the URL suffix and
/// ComPADRE's hint choose an icon and the base of a file name, never the handling: that is decided here, from the
/// first bytes. Pure rules: no Qt, no I/O, and no exception for any input.
namespace motrack::library
{
/// The bytes `sniffContent` reads at most. A caller passes this much of the file, or all of it when it is shorter.
inline constexpr std::size_t SNIFF_BYTES = 4096;

enum class ContentKind : std::uint8_t
{
    Unknown, ///< Matches no supported kind, so it is not opened.
    // XMLControl text, by its root class.
    TrackerExperiment, ///< org.opensourcephysics.cabrillo.tracker.TrackerPanel
    TrackerTabset,     ///< org.opensourcephysics.cabrillo.tracker.TFrame
    LibraryCollection, ///< org.opensourcephysics.tools.LibraryCollection
    LibraryFile,       ///< org.opensourcephysics.tools.Library
    OtherXmlControl,   ///< Another class: recognized, but no kind MoTrack opens from the Library Browser.
    Zip,               ///< A ZIP archive. `LibraryArchiveReader::verify` decides whether it holds a safe `.trk`.
    // Movies, in the containers the movie reader allows (src/video_reader.cpp's format whitelist, less audio).
    QuickTime, ///< ISO base media: MP4, QuickTime, 3GP. The brand tells `.mov` from `.mp4`.
    Matroska,  ///< Matroska and WebM.
    Avi,
    Asf, ///< Windows Media.
    Flv,
    MpegProgramStream,
    MpegTransportStream,
    Ogg,
    RealMedia,
    Mxf,
    Y4m, ///< YUV4MPEG2.
    // Pictures, documents.
    Png,
    Jpeg,
    Gif,
    Bmp,
    Pdf,
    Html,
};

enum class ContentGroup : std::uint8_t
{
    Unknown,
    Experiment, ///< Opens in the workspace.
    Tabset,     ///< Opens in the workspace.
    Collection, ///< Opens in the Library Browser.
    Library,    ///< Opens in the Library Browser.
    Archive,    ///< Opens only once verified.
    Movie,
    Image,
    Document, ///< PDF and HTML: handed to the desktop (§4 "Desktop hand-off").
    Other,    ///< Recognized but not opened.
};

struct SniffedContent
{
    ContentKind kind = ContentKind::Unknown;
    /// The extension a file of this content is saved with, with its dot: ".trk", ".mp4", ... Empty for Unknown.
    /// A ZIP is ".zip" until the archive reader finds a safe `.trk` in it; the caller then uses ".trz".
    std::string_view extension{};

    friend bool operator==(const SniffedContent&, const SniffedContent&) = default;
};

/// Reads the kind from the start of a file: at most SNIFF_BYTES are looked at, and fewer bytes than the signature
/// needs give Unknown. Signatures:
/// - **XMLControl:** an optional UTF-8 byte order mark, then the XML declaration, white space, comments, processing
///   instructions and a DOCTYPE in any order, then an `object` element whose `class` attribute names the kind. A
///   root it cannot reach within the bytes is Unknown.
/// - **ZIP:** "PK\x03\x04", or "PK\x05\x06" for an empty archive.
/// - **Movies:** an ISO box type `ftyp`, `moov`, `mdat`, `free`, `skip`, `wide` or `pnot` at offset 4 (the `ftyp`
///   brand "qt  " is QuickTime's `.mov`); Matroska's EBML ID (the EBML header's DocType "webm", in any size
///   encoding, is `.webm`); "RIFF....AVI "; the ASF header GUID; "FLV\x01"; an MPEG pack header 00 00 01 BA;
///   transport-stream sync bytes 0x47 at the start of every packet, at least three of them, in the movie reader's
///   layouts of 188, 192 (after a 4-byte timestamp) and 204 bytes; "OggS"; ".RMF"; the MXF partition key 06 0E 2B 34 02 05 01 01 0D 01 02
///   01 01; "YUV4MPEG2 ".
/// - **Pictures:** PNG's eight bytes, JPEG's FF D8 FF, "GIF87a" or "GIF89a", BMP's "BM" with a plausible header.
/// - **PDF:** "%PDF-" at the start.
/// - **HTML:** after an optional byte order mark and white space, one of the WHATWG MIME sniffing standard's HTML
///   patterns ("<!DOCTYPE HTML", "<HTML", "<HEAD", "<SCRIPT", "<IFRAME", "<H1", "<DIV", "<FONT", "<TABLE", "<A",
///   "<STYLE", "<TITLE", "<B", "<BODY", "<BR", "<P", "<!--") in any case, followed by a space or ">".
/// XML is read before HTML, so an XHTML page whose root is `html` is HTML and an XMLControl file is never HTML.
[[nodiscard]] SniffedContent sniffContent(std::string_view start) noexcept;

[[nodiscard]] ContentGroup contentGroup(ContentKind kind) noexcept;
} // namespace motrack::library
