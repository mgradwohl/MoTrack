#include "library/file_names.hpp"

#include "library/access_policy.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace motrack::library
{
namespace
{
using namespace std::string_view_literals;

std::string asciiLower(std::string_view text)
{
    std::string lowered(text);
    std::ranges::transform(lowered, lowered.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    return lowered;
}

void appendUtf8(std::string& out, char32_t code)
{
    if (code < 0x80)
    {
        out += static_cast<char>(code);
    }
    else if (code < 0x800)
    {
        out += static_cast<char>(0xC0U | (code >> 6U));
        out += static_cast<char>(0x80U | (code & 0x3FU));
    }
    else if (code < 0x10000)
    {
        out += static_cast<char>(0xE0U | (code >> 12U));
        out += static_cast<char>(0x80U | ((code >> 6U) & 0x3FU));
        out += static_cast<char>(0x80U | (code & 0x3FU));
    }
    else
    {
        out += static_cast<char>(0xF0U | (code >> 18U));
        out += static_cast<char>(0x80U | ((code >> 12U) & 0x3FU));
        out += static_cast<char>(0x80U | ((code >> 6U) & 0x3FU));
        out += static_cast<char>(0x80U | (code & 0x3FU));
    }
}

/// The next code point of UTF-8 text, and its length; an invalid sequence is U+FFFD of length 1 (or of the length of
/// its valid prefix), as decoders substitute it.
std::pair<char32_t, std::size_t> nextCodePoint(std::string_view text) noexcept
{
    const auto lead = static_cast<unsigned char>(text[0]);
    if (lead < 0x80)
    {
        return {lead, 1};
    }
    std::size_t length = 0;
    char32_t code = 0;
    char32_t lowest = 0;
    if (lead >= 0xC2 && lead <= 0xDF)
    {
        length = 2;
        code = lead & 0x1FU;
        lowest = 0x80;
    }
    else if (lead >= 0xE0 && lead <= 0xEF)
    {
        length = 3;
        code = lead & 0x0FU;
        lowest = 0x800;
    }
    else if (lead >= 0xF0 && lead <= 0xF4)
    {
        length = 4;
        code = lead & 0x07U;
        lowest = 0x10000;
    }
    else
    {
        return {U'�', 1};
    }
    for (std::size_t index = 1; index < length; ++index)
    {
        if (index >= text.size() || (static_cast<unsigned char>(text[index]) & 0xC0U) != 0x80U)
        {
            return {U'�', index};
        }
        code = (code << 6U) | (static_cast<unsigned char>(text[index]) & 0x3FU);
    }
    if (code < lowest || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
    {
        return {U'�', 1};
    }
    return {code, length};
}

/// The format characters that change how a name is shown without being seen: bidirectional marks, embeddings,
/// overrides and isolates, and zero-width characters. A right-to-left override makes "invoice\u202Egpj.exe" look
/// like "invoiceexe.jpg". Fixed ranges, so no Unicode tables are needed.
constexpr bool isInvisibleFormat(char32_t code) noexcept
{
    return code == 0x061C || code == 0x180E || (code >= 0x200B && code <= 0x200F) || (code >= 0x202A && code <= 0x202E) ||
           (code >= 0x2060 && code <= 0x2064) || (code >= 0x2066 && code <= 0x2069) || code == 0xFEFF;
}

/// Valid UTF-8 without control characters, with the characters Windows does not allow as '_'.
std::string cleaned(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    while (!text.empty())
    {
        const auto [code, length] = nextCodePoint(text);
        text.remove_prefix(length);
        if (code < 0x20 || (code >= 0x7F && code <= 0x9F) || isInvisibleFormat(code))
        {
            continue;
        }
        if (code == '<' || code == '>' || code == ':' || code == '"' || code == '|' || code == '?' || code == '*')
        {
            out += '_';
            continue;
        }
        appendUtf8(out, code);
    }
    return out;
}

/// Without leading and trailing spaces and dots.
std::string_view trimmed(std::string_view text) noexcept
{
    const auto first = text.find_first_not_of(". ");
    if (first == std::string_view::npos)
    {
        return {};
    }
    const auto last = text.find_last_not_of(". ");
    return text.substr(first, last - first + 1);
}

std::size_t characters(std::string_view text) noexcept
{
    return static_cast<std::size_t>(std::ranges::count_if(text, [](char c) { return (static_cast<unsigned char>(c) & 0xC0U) != 0x80U; }));
}

/// The longest start of valid UTF-8 with at most `count` characters and `bytes` bytes.
std::string_view firstCharacters(std::string_view text, std::size_t count, std::size_t bytes) noexcept
{
    std::size_t at = 0;
    for (std::size_t seen = 0; at < text.size() && seen < count; ++seen)
    {
        const auto length = nextCodePoint(text.substr(at)).second;
        if (at + length > bytes)
        {
            break;
        }
        at += length;
    }
    return text.substr(0, at);
}

struct Synonyms
{
    std::string_view extension;
    std::array<std::string_view, 4> others;
};

constexpr std::array SYNONYMS{
    Synonyms{.extension = ".jpg", .others = {".jpeg"}},
    Synonyms{.extension = ".mp4", .others = {".mov", ".m4v", ".3gp", ".3g2"}},
    Synonyms{.extension = ".mov", .others = {".mp4", ".m4v", ".3gp", ".3g2"}},
    Synonyms{.extension = ".mpg", .others = {".mpeg"}},
    Synonyms{.extension = ".ogv", .others = {".ogg"}},
    Synonyms{.extension = ".html", .others = {".htm"}},
    Synonyms{.extension = ".wmv", .others = {".asf"}},
};

bool isSpellingOf(std::string_view own, std::string_view extension)
{
    const auto lowered = asciiLower(own);
    if (lowered == asciiLower(extension))
    {
        return true;
    }
    const auto found = std::ranges::find(SYNONYMS, asciiLower(extension), &Synonyms::extension);
    return found != SYNONYMS.end() && std::ranges::contains(found->others, std::string_view(lowered));
}
} // namespace

bool isInertExtension(std::string_view extension) noexcept
{
    if (extension.starts_with('.'))
    {
        extension.remove_prefix(1);
    }
    constexpr std::array INERT{"txt"sv,  "csv"sv, "xml"sv, "pdf"sv, "png"sv,  "jpg"sv, "jpeg"sv, "gif"sv, "bmp"sv, "mp4"sv,
                               "m4v"sv,  "mov"sv, "3gp"sv, "mkv"sv, "webm"sv, "avi"sv, "wmv"sv,  "asf"sv, "flv"sv, "mpg"sv,
                               "mpeg"sv, "ts"sv,  "ogv"sv, "ogg"sv, "rm"sv,   "mxf"sv, "y4m"sv,  "trk"sv, "trz"sv, "trp"sv};
    if (extension.empty() || extension.size() > 4)
    {
        return false;
    }
    std::array<char, 4> lowered{};
    for (std::size_t index = 0; index < extension.size(); ++index)
    {
        const char c = extension[index];
        lowered.at(index) = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    }
    return std::ranges::contains(INERT, std::string_view(lowered.data(), extension.size()));
}

std::string fileNameFor(std::string_view proposed, const SniffedContent& content)
{
    proposed.remove_prefix(std::min(proposed.find_last_of("/\\") + 1, proposed.size()));
    const auto name = cleaned(proposed);
    const auto whole = trimmed(name);
    const auto dot = whole.rfind('.');
    const auto own = dot == std::string_view::npos ? std::string_view{} : whole.substr(dot);

    std::string_view stem = whole;
    std::string extension;
    if (content.kind != ContentKind::Unknown && !content.extension.empty())
    {
        if (!own.empty())
        {
            stem = whole.substr(0, dot);
        }
        extension = !own.empty() && isSpellingOf(own, content.extension) ? std::string(own) : std::string(content.extension);
    }
    else if (!own.empty() && isInertExtension(own))
    {
        stem = whole.substr(0, dot);
        extension = own;
    }
    else
    {
        extension = UNRECOGNIZED_EXTENSION;
    }

    const auto room = MAX_FILE_NAME_CHARACTERS - std::min(characters(extension), MAX_FILE_NAME_CHARACTERS - 1);
    const auto roomBytes = MAX_FILE_NAME_BYTES - std::min(extension.size(), MAX_FILE_NAME_BYTES - 1);
    std::string base(trimmed(firstCharacters(trimmed(stem), room, roomBytes)));
    if (base.empty())
    {
        base = FALLBACK_FILE_BASE;
    }
    if (isWindowsDeviceName(base + extension))
    {
        base.insert(0, 1, '_');
        base = std::string(firstCharacters(base, room, roomBytes));
        while (!base.empty() && (base.back() == '.' || base.back() == ' '))
        {
            base.pop_back();
        }
    }
    return base + extension;
}
} // namespace motrack::library
