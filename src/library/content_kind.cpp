#include "library/content_kind.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace motrack::library
{
namespace
{
using namespace std::string_view_literals;

constexpr char asciiLower(char c) noexcept
{
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

constexpr bool isXmlSpace(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

bool startsWithIgnoringCase(std::string_view text, std::string_view prefix) noexcept
{
    return text.size() >= prefix.size() &&
           std::ranges::equal(text.substr(0, prefix.size()), prefix, [](char a, char b) { return asciiLower(a) == asciiLower(b); });
}

constexpr std::string_view BOM = "\xEF\xBB\xBF";

std::string_view withoutBom(std::string_view text) noexcept
{
    if (text.starts_with(BOM))
    {
        text.remove_prefix(BOM.size());
    }
    return text;
}

constexpr std::string_view TRACKER_PANEL = "org.opensourcephysics.cabrillo.tracker.TrackerPanel";
constexpr std::string_view TRACKER_FRAME = "org.opensourcephysics.cabrillo.tracker.TFrame";
constexpr std::string_view COLLECTION = "org.opensourcephysics.tools.LibraryCollection";
constexpr std::string_view LIBRARY = "org.opensourcephysics.tools.Library";

/// Skips white space, comments, processing instructions (the declaration among them) and a DOCTYPE without an
/// internal subset. Returns the text at the root's '<', or nothing when the bytes end first or something else
/// comes.
std::optional<std::string_view> xmlRoot(std::string_view text) noexcept
{
    while (true)
    {
        const auto content = text.find_first_not_of(" \t\r\n");
        if (content == std::string_view::npos)
        {
            return std::nullopt;
        }
        text.remove_prefix(content);
        std::string_view end;
        if (text.starts_with("<?"))
        {
            end = "?>";
        }
        else if (text.starts_with("<!--"))
        {
            end = "-->";
        }
        else if (text.starts_with("<!DOCTYPE") || text.starts_with("<!doctype"))
        {
            end = ">";
            if (const auto close = text.find('>'); close != std::string_view::npos && text.substr(0, close).contains('['))
            {
                return std::nullopt;
            }
        }
        else if (text.starts_with('<'))
        {
            return text;
        }
        else
        {
            return std::nullopt;
        }
        const auto close = text.find(end, 2);
        if (close == std::string_view::npos)
        {
            return std::nullopt;
        }
        text.remove_prefix(close + end.size());
    }
}

/// The value of an attribute of the start tag at the front of `tag` (which begins with '<name'), as written: XML
/// allows no character references in the class names XMLControl writes, so none are decoded, and a value with one
/// matches no class. Nothing when the tag does not end within the bytes.
std::optional<std::string_view> attributeOf(std::string_view tag, std::string_view name) noexcept
{
    // The tag ends at the first '>' outside a quoted value: a value may hold a literal '>'.
    std::size_t close = 1;
    char quote = 0;
    for (; close < tag.size(); ++close)
    {
        const char c = tag[close];
        if (quote != 0)
        {
            quote = c == quote ? 0 : quote;
        }
        else if (c == '"' || c == '\'')
        {
            quote = c;
        }
        else if (c == '>')
        {
            break;
        }
    }
    if (close >= tag.size())
    {
        return std::nullopt;
    }
    tag = tag.substr(0, close);
    tag.remove_prefix(std::min(tag.find_first_of(" \t\r\n"), tag.size()));
    while (true)
    {
        const auto start = tag.find_first_not_of(" \t\r\n/");
        if (start == std::string_view::npos)
        {
            return std::nullopt;
        }
        tag.remove_prefix(start);
        const auto equals = tag.find('=');
        if (equals == std::string_view::npos)
        {
            return std::nullopt;
        }
        auto attribute = tag.substr(0, equals);
        while (!attribute.empty() && isXmlSpace(attribute.back()))
        {
            attribute.remove_suffix(1);
        }
        tag.remove_prefix(equals + 1);
        tag.remove_prefix(std::min(tag.find_first_not_of(" \t\r\n"), tag.size()));
        if (tag.empty() || (tag.front() != '"' && tag.front() != '\''))
        {
            return std::nullopt;
        }
        const char quote = tag.front();
        const auto valueEnd = tag.find(quote, 1);
        if (valueEnd == std::string_view::npos)
        {
            return std::nullopt;
        }
        if (attribute == name)
        {
            return tag.substr(1, valueEnd - 1);
        }
        tag.remove_prefix(valueEnd + 1);
    }
}

std::optional<ContentKind> xmlControlKind(std::string_view start) noexcept
{
    const auto root = xmlRoot(withoutBom(start));
    if (!root)
    {
        return std::nullopt;
    }
    if (!root->starts_with("<object") || root->size() == 7 || !(isXmlSpace((*root)[7]) || (*root)[7] == '>' || (*root)[7] == '/'))
    {
        return std::nullopt;
    }
    const auto className = attributeOf(*root, "class");
    if (!className)
    {
        return std::nullopt;
    }
    if (*className == TRACKER_PANEL)
    {
        return ContentKind::TrackerExperiment;
    }
    if (*className == TRACKER_FRAME)
    {
        return ContentKind::TrackerTabset;
    }
    if (*className == COLLECTION)
    {
        return ContentKind::LibraryCollection;
    }
    if (*className == LIBRARY)
    {
        return ContentKind::LibraryFile;
    }
    return ContentKind::OtherXmlControl;
}

bool isHtml(std::string_view start) noexcept
{
    start = withoutBom(start);
    start.remove_prefix(std::min(start.find_first_not_of(" \t\n\r\f"), start.size()));
    constexpr std::array PATTERNS{"<!DOCTYPE HTML"sv,
                                  "<HTML"sv,
                                  "<HEAD"sv,
                                  "<SCRIPT"sv,
                                  "<IFRAME"sv,
                                  "<H1"sv,
                                  "<DIV"sv,
                                  "<FONT"sv,
                                  "<TABLE"sv,
                                  "<A"sv,
                                  "<STYLE"sv,
                                  "<TITLE"sv,
                                  "<B"sv,
                                  "<BODY"sv,
                                  "<BR"sv,
                                  "<P"sv,
                                  "<!--"sv};
    return std::ranges::any_of(PATTERNS,
                               [start](std::string_view pattern)
                               {
                                   return startsWithIgnoringCase(start, pattern) && start.size() > pattern.size() &&
                                          (start[pattern.size()] == ' ' || start[pattern.size()] == '>');
                               });
}

std::uint32_t littleEndian32(std::string_view bytes) noexcept
{
    std::uint32_t value = 0;
    for (std::size_t index = 4; index-- > 0;)
    {
        value = (value << 8U) | static_cast<unsigned char>(bytes[index]);
    }
    return value;
}

/// BMP: "BM", then a file header and the size of a known information header (12, 40, 52, 56, 64, 108 or 124 bytes).
bool isBmp(std::string_view start) noexcept
{
    if (start.size() < 18 || !start.starts_with("BM"))
    {
        return false;
    }
    constexpr std::array<std::uint32_t, 7> HEADERS{12, 40, 52, 56, 64, 108, 124};
    return std::ranges::contains(HEADERS, littleEndian32(start.substr(14, 4)));
}

/// The movie reader's three layouts (src/video_reader.cpp): plain 188-byte packets, packets after a 4-byte timestamp
/// (192 bytes, Blu-ray and AVCHD) and packets followed by a checksum (204 bytes). The sync byte must start every
/// packet within the bytes, and there must be at least three.
bool isTransportStream(std::string_view start) noexcept
{
    struct Layout
    {
        std::size_t size;
        std::size_t prefix;
    };
    constexpr std::array LAYOUTS{Layout{.size = 188, .prefix = 0}, Layout{.size = 192, .prefix = 4}, Layout{.size = 204, .prefix = 0}};
    return std::ranges::any_of(LAYOUTS,
                               [start](const Layout& layout)
                               {
                                   if (start.size() <= layout.prefix + (2 * layout.size))
                                   {
                                       return false;
                                   }
                                   for (auto at = layout.prefix; at < start.size(); at += layout.size)
                                   {
                                       if (start[at] != '\x47')
                                       {
                                           return false;
                                       }
                                   }
                                   return true;
                               });
}

/// An EBML variable-length number at the front of `bytes` (RFC 8794 §4): its length from the leading zero bits of the
/// first byte, at most `longest` bytes, and its value with the length marker kept (an element ID) or removed (a data
/// size). Nothing when the bytes end first or the length is too long.
struct Vint
{
    std::uint64_t value;
    std::size_t length;
};

std::optional<Vint> ebmlVint(std::string_view bytes, std::size_t longest, bool keepMarker) noexcept
{
    if (bytes.empty())
    {
        return std::nullopt;
    }
    const auto first = static_cast<unsigned char>(bytes[0]);
    std::size_t length = 1;
    while (length <= 8 && (first & (0x80U >> (length - 1))) == 0)
    {
        ++length;
    }
    if (length > longest || length > bytes.size())
    {
        return std::nullopt;
    }
    std::uint64_t value = keepMarker ? first : (first & (0xFFU >> length));
    for (std::size_t index = 1; index < length; ++index)
    {
        value = (value << 8U) | static_cast<unsigned char>(bytes[index]);
    }
    return Vint{.value = value, .length = length};
}

/// Whether the EBML header at the front of a Matroska file names the DocType "webm". The header's children are read
/// in order within the bytes; any size encoding is accepted.
bool isWebm(std::string_view start) noexcept
{
    constexpr std::size_t EBML_ID = 4;
    constexpr std::uint64_t DOC_TYPE = 0x4282;
    const auto headerSize = ebmlVint(start.substr(EBML_ID), 8, false);
    if (!headerSize)
    {
        return false;
    }
    auto header = start.substr(EBML_ID + headerSize->length);
    header = header.substr(0, static_cast<std::size_t>(std::min<std::uint64_t>(headerSize->value, header.size())));
    while (!header.empty())
    {
        const auto id = ebmlVint(header, 4, true);
        if (!id)
        {
            return false;
        }
        const auto size = ebmlVint(header.substr(id->length), 8, false);
        if (!size)
        {
            return false;
        }
        header.remove_prefix(id->length + size->length);
        if (size->value > header.size())
        {
            return false;
        }
        const auto value = header.substr(0, static_cast<std::size_t>(size->value));
        if (id->value == DOC_TYPE)
        {
            // A string element may be padded with NUL bytes.
            return value.substr(0, value.find('\0')) == "webm";
        }
        header.remove_prefix(value.size());
    }
    return false;
}

std::optional<SniffedContent> movie(std::string_view start) noexcept
{
    if (start.size() >= 12)
    {
        constexpr std::array BOXES{"ftyp"sv, "moov"sv, "mdat"sv, "free"sv, "skip"sv, "wide"sv, "pnot"sv};
        const auto box = start.substr(4, 4);
        if (std::ranges::contains(BOXES, box))
        {
            return SniffedContent{.kind = ContentKind::QuickTime,
                                  .extension = box == "ftyp" && start.substr(8, 4) == "qt  " ? ".mov" : ".mp4"};
        }
    }
    if (start.starts_with("\x1A\x45\xDF\xA3"))
    {
        // The EBML header's DocType: "webm" for WebM, otherwise Matroska.
        return SniffedContent{.kind = ContentKind::Matroska, .extension = isWebm(start) ? ".webm" : ".mkv"};
    }
    if (start.size() >= 12 && start.starts_with("RIFF") && start.substr(8, 4) == "AVI ")
    {
        return SniffedContent{.kind = ContentKind::Avi, .extension = ".avi"};
    }
    if (start.starts_with("\x30\x26\xB2\x75\x8E\x66\xCF\x11\xA6\xD9\x00\xAA\x00\x62\xCE\x6C"sv))
    {
        return SniffedContent{.kind = ContentKind::Asf, .extension = ".wmv"};
    }
    if (start.starts_with("FLV\x01"))
    {
        return SniffedContent{.kind = ContentKind::Flv, .extension = ".flv"};
    }
    if (start.starts_with("\x00\x00\x01\xBA"sv))
    {
        return SniffedContent{.kind = ContentKind::MpegProgramStream, .extension = ".mpg"};
    }
    if (isTransportStream(start))
    {
        return SniffedContent{.kind = ContentKind::MpegTransportStream, .extension = ".ts"};
    }
    if (start.starts_with("OggS"))
    {
        return SniffedContent{.kind = ContentKind::Ogg, .extension = ".ogv"};
    }
    if (start.starts_with(".RMF"))
    {
        return SniffedContent{.kind = ContentKind::RealMedia, .extension = ".rm"};
    }
    if (start.starts_with("\x06\x0E\x2B\x34\x02\x05\x01\x01\x0D\x01\x02\x01\x01"sv))
    {
        return SniffedContent{.kind = ContentKind::Mxf, .extension = ".mxf"};
    }
    if (start.starts_with("YUV4MPEG2 "))
    {
        return SniffedContent{.kind = ContentKind::Y4m, .extension = ".y4m"};
    }
    return std::nullopt;
}
} // namespace

SniffedContent sniffContent(std::string_view start) noexcept
{
    start = start.substr(0, SNIFF_BYTES);
    if (start.starts_with("PK\x03\x04") || start.starts_with("PK\x05\x06"))
    {
        return {.kind = ContentKind::Zip, .extension = ".zip"};
    }
    if (start.starts_with("%PDF-"))
    {
        return {.kind = ContentKind::Pdf, .extension = ".pdf"};
    }
    if (start.starts_with("\x89PNG\r\n\x1A\n"))
    {
        return {.kind = ContentKind::Png, .extension = ".png"};
    }
    if (start.starts_with("\xFF\xD8\xFF"))
    {
        return {.kind = ContentKind::Jpeg, .extension = ".jpg"};
    }
    if (start.starts_with("GIF87a") || start.starts_with("GIF89a"))
    {
        return {.kind = ContentKind::Gif, .extension = ".gif"};
    }
    if (isBmp(start))
    {
        return {.kind = ContentKind::Bmp, .extension = ".bmp"};
    }
    if (const auto found = movie(start))
    {
        return *found;
    }
    if (const auto kind = xmlControlKind(start))
    {
        switch (*kind)
        {
        case ContentKind::TrackerExperiment:
        case ContentKind::TrackerTabset:
            return {.kind = *kind, .extension = ".trk"};
        case ContentKind::LibraryCollection:
        case ContentKind::LibraryFile:
        case ContentKind::OtherXmlControl:
            return {.kind = *kind, .extension = ".xml"};
        default:
            break;
        }
    }
    // HTML at the start, or after an XML prolog (XHTML).
    if (const auto root = xmlRoot(withoutBom(start)); isHtml(start) || (root && isHtml(*root)))
    {
        return {.kind = ContentKind::Html, .extension = ".html"};
    }
    return {};
}

ContentGroup contentGroup(ContentKind kind) noexcept
{
    switch (kind)
    {
    case ContentKind::Unknown:
        return ContentGroup::Unknown;
    case ContentKind::TrackerExperiment:
        return ContentGroup::Experiment;
    case ContentKind::TrackerTabset:
        return ContentGroup::Tabset;
    case ContentKind::LibraryCollection:
        return ContentGroup::Collection;
    case ContentKind::LibraryFile:
        return ContentGroup::Library;
    case ContentKind::OtherXmlControl:
        return ContentGroup::Other;
    case ContentKind::Zip:
        return ContentGroup::Archive;
    case ContentKind::QuickTime:
    case ContentKind::Matroska:
    case ContentKind::Avi:
    case ContentKind::Asf:
    case ContentKind::Flv:
    case ContentKind::MpegProgramStream:
    case ContentKind::MpegTransportStream:
    case ContentKind::Ogg:
    case ContentKind::RealMedia:
    case ContentKind::Mxf:
    case ContentKind::Y4m:
        return ContentGroup::Movie;
    case ContentKind::Png:
    case ContentKind::Jpeg:
    case ContentKind::Gif:
    case ContentKind::Bmp:
        return ContentGroup::Image;
    case ContentKind::Pdf:
    case ContentKind::Html:
        return ContentGroup::Document;
    }
    return ContentGroup::Unknown;
}
} // namespace motrack::library
