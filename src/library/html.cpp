#include "library/html.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace motrack::library
{

namespace
{

using namespace std::string_view_literals;

constexpr char32_t REPLACEMENT_CHARACTER = 0xFFFD;
/// How often the cancel function is polled, in bytes of the page.
constexpr std::size_t CANCEL_STRIDE = std::size_t{64} * 1024;
/// Attributes kept from one tag; later ones are read and ignored, so that finding duplicates stays linear.
constexpr std::size_t MAX_TAG_ATTRIBUTES = 64;
/// HTML's clamps for spans (`colspan` 1 to 1000, `rowspan` up to 65534).
constexpr std::uint64_t MAX_COLUMN_SPAN = 1000;
constexpr std::uint64_t MAX_ROW_SPAN = 65534;
/// The longest named character reference.
constexpr std::size_t MAX_REFERENCE_NAME = 8;

// Characters.

constexpr bool isAsciiAlpha(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

constexpr bool isAsciiDigit(char c) noexcept
{
    return c >= '0' && c <= '9';
}

constexpr bool isAsciiAlphanumeric(char c) noexcept
{
    return isAsciiAlpha(c) || isAsciiDigit(c);
}

constexpr bool isHexDigit(char c) noexcept
{
    return isAsciiDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

constexpr unsigned hexValue(char c) noexcept
{
    if (isAsciiDigit(c))
    {
        return static_cast<unsigned>(c - '0');
    }
    return static_cast<unsigned>((c | 0x20) - 'a' + 10);
}

/// HTML's ASCII whitespace. A carriage return never reaches the tokenizer; it is here for attribute values.
constexpr bool isHtmlSpace(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
}

constexpr char asciiLower(char c) noexcept
{
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string asciiLowered(std::string_view text)
{
    std::string lowered(text);
    std::ranges::transform(lowered, lowered.begin(), asciiLower);
    return lowered;
}

bool equalsIgnoringAsciiCase(std::string_view a, std::string_view b) noexcept
{
    return a.size() == b.size() && std::ranges::equal(a, b, [](char x, char y) { return asciiLower(x) == asciiLower(y); });
}

std::string_view trimmedHtmlSpace(std::string_view text) noexcept
{
    while (!text.empty() && isHtmlSpace(text.front()))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && isHtmlSpace(text.back()))
    {
        text.remove_suffix(1);
    }
    return text;
}

void appendUtf8(std::string& out, char32_t c)
{
    if (c < 0x80)
    {
        out.push_back(static_cast<char>(c));
    }
    else if (c < 0x800)
    {
        out.push_back(static_cast<char>(0xC0 | (c >> 6)));
        out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    }
    else if (c < 0x10000)
    {
        out.push_back(static_cast<char>(0xE0 | (c >> 12)));
        out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    }
    else
    {
        out.push_back(static_cast<char>(0xF0 | (c >> 18)));
        out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    }
}

/// Appends a character of the page or of a character reference by the input rules (html.hpp): U+FFFD for NUL, a
/// surrogate or a value above U+10FFFF, nothing for the other controls except tab, line feed and form feed, and a
/// line feed for a carriage return.
void appendCharacter(std::string& out, char32_t c)
{
    if (c == 0 || (c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF)
    {
        appendUtf8(out, REPLACEMENT_CHARACTER);
        return;
    }
    if (c == '\r')
    {
        out.push_back('\n');
        return;
    }
    if ((c < 0x20 && c != '\t' && c != '\n' && c != '\f') || (c >= 0x7F && c <= 0x9F))
    {
        return;
    }
    appendUtf8(out, c);
}

struct DecodedCharacter
{
    char32_t value = 0;
    std::size_t length = 1;
};

/// The UTF-8 character at `text[at]`, or U+FFFD for an invalid sequence, which then covers the bytes read so far.
DecodedCharacter decodeUtf8(std::string_view text, std::size_t at) noexcept
{
    const auto lead = static_cast<unsigned char>(text[at]);
    if (lead < 0x80)
    {
        return {.value = lead, .length = 1};
    }
    std::size_t length = 0;
    char32_t value = 0;
    char32_t smallest = 0;
    if (lead >= 0xC2 && lead <= 0xDF)
    {
        length = 2;
        value = lead & 0x1FU;
        smallest = 0x80;
    }
    else if (lead >= 0xE0 && lead <= 0xEF)
    {
        length = 3;
        value = lead & 0x0FU;
        smallest = 0x800;
    }
    else if (lead >= 0xF0 && lead <= 0xF4)
    {
        length = 4;
        value = lead & 0x07U;
        smallest = 0x10000;
    }
    else
    {
        return {.value = REPLACEMENT_CHARACTER, .length = 1};
    }
    for (std::size_t k = 1; k < length; ++k)
    {
        if (at + k >= text.size() || (static_cast<unsigned char>(text[at + k]) & 0xC0U) != 0x80U)
        {
            return {.value = REPLACEMENT_CHARACTER, .length = k};
        }
        value = (value << 6U) | (static_cast<unsigned char>(text[at + k]) & 0x3FU);
    }
    if (value < smallest || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF))
    {
        return {.value = REPLACEMENT_CHARACTER, .length = length};
    }
    return {.value = value, .length = length};
}

/// Polls the caller's cancel function once each `CANCEL_STRIDE` bytes of progress.
class CancelPoll
{
  public:
    explicit CancelPoll(const std::function<bool()>& cancelled) : m_Cancelled(cancelled)
    {}

    /// Whether the work is cancelled, asked when `position` has passed the next poll.
    [[nodiscard]] bool at(std::size_t position)
    {
        if (!m_Cancelled || position < m_Next)
        {
            return false;
        }
        m_Next = position + CANCEL_STRIDE;
        return m_Cancelled();
    }

  private:
    const std::function<bool()>& m_Cancelled;
    std::size_t m_Next = 0;
};

struct CleanPage
{
    std::string text{};
    bool truncated = false;
    bool cancelled = false;
};

/// The page by the input rules, cut to `maxBytes` at a character boundary.
CleanPage cleanPage(std::string_view page, std::size_t maxBytes, const std::function<bool()>& cancelled)
{
    CleanPage clean;
    if (page.size() > maxBytes)
    {
        auto cut = maxBytes;
        while (cut > 0 && (static_cast<unsigned char>(page[cut]) & 0xC0U) == 0x80U)
        {
            --cut;
        }
        page = page.substr(0, cut);
        clean.truncated = true;
    }
    clean.text.reserve(page.size());
    CancelPoll poll(cancelled);
    for (std::size_t at = 0; at < page.size();)
    {
        if (poll.at(at))
        {
            clean.cancelled = true;
            return clean;
        }
        if (page[at] == '\r')
        {
            clean.text.push_back('\n');
            at += at + 1 < page.size() && page[at + 1] == '\n' ? 2 : 1;
            continue;
        }
        const auto character = decodeUtf8(page, at);
        appendCharacter(clean.text, character.value);
        at += character.length;
    }
    return clean;
}

// Character references.

struct NamedReference
{
    std::string_view name;
    char32_t value;
};

/// HTML 4's named character references and `apos`, in byte order of their names (Python's
/// `html.entities.name2codepoint` with `apos`).
constexpr std::array<NamedReference, 253> NAMED_REFERENCES{{
    {.name = "AElig", .value = 0x00C6},   {.name = "Aacute", .value = 0x00C1},  {.name = "Acirc", .value = 0x00C2},
    {.name = "Agrave", .value = 0x00C0},  {.name = "Alpha", .value = 0x0391},   {.name = "Aring", .value = 0x00C5},
    {.name = "Atilde", .value = 0x00C3},  {.name = "Auml", .value = 0x00C4},    {.name = "Beta", .value = 0x0392},
    {.name = "Ccedil", .value = 0x00C7},  {.name = "Chi", .value = 0x03A7},     {.name = "Dagger", .value = 0x2021},
    {.name = "Delta", .value = 0x0394},   {.name = "ETH", .value = 0x00D0},     {.name = "Eacute", .value = 0x00C9},
    {.name = "Ecirc", .value = 0x00CA},   {.name = "Egrave", .value = 0x00C8},  {.name = "Epsilon", .value = 0x0395},
    {.name = "Eta", .value = 0x0397},     {.name = "Euml", .value = 0x00CB},    {.name = "Gamma", .value = 0x0393},
    {.name = "Iacute", .value = 0x00CD},  {.name = "Icirc", .value = 0x00CE},   {.name = "Igrave", .value = 0x00CC},
    {.name = "Iota", .value = 0x0399},    {.name = "Iuml", .value = 0x00CF},    {.name = "Kappa", .value = 0x039A},
    {.name = "Lambda", .value = 0x039B},  {.name = "Mu", .value = 0x039C},      {.name = "Ntilde", .value = 0x00D1},
    {.name = "Nu", .value = 0x039D},      {.name = "OElig", .value = 0x0152},   {.name = "Oacute", .value = 0x00D3},
    {.name = "Ocirc", .value = 0x00D4},   {.name = "Ograve", .value = 0x00D2},  {.name = "Omega", .value = 0x03A9},
    {.name = "Omicron", .value = 0x039F}, {.name = "Oslash", .value = 0x00D8},  {.name = "Otilde", .value = 0x00D5},
    {.name = "Ouml", .value = 0x00D6},    {.name = "Phi", .value = 0x03A6},     {.name = "Pi", .value = 0x03A0},
    {.name = "Prime", .value = 0x2033},   {.name = "Psi", .value = 0x03A8},     {.name = "Rho", .value = 0x03A1},
    {.name = "Scaron", .value = 0x0160},  {.name = "Sigma", .value = 0x03A3},   {.name = "THORN", .value = 0x00DE},
    {.name = "Tau", .value = 0x03A4},     {.name = "Theta", .value = 0x0398},   {.name = "Uacute", .value = 0x00DA},
    {.name = "Ucirc", .value = 0x00DB},   {.name = "Ugrave", .value = 0x00D9},  {.name = "Upsilon", .value = 0x03A5},
    {.name = "Uuml", .value = 0x00DC},    {.name = "Xi", .value = 0x039E},      {.name = "Yacute", .value = 0x00DD},
    {.name = "Yuml", .value = 0x0178},    {.name = "Zeta", .value = 0x0396},    {.name = "aacute", .value = 0x00E1},
    {.name = "acirc", .value = 0x00E2},   {.name = "acute", .value = 0x00B4},   {.name = "aelig", .value = 0x00E6},
    {.name = "agrave", .value = 0x00E0},  {.name = "alefsym", .value = 0x2135}, {.name = "alpha", .value = 0x03B1},
    {.name = "amp", .value = 0x0026},     {.name = "and", .value = 0x2227},     {.name = "ang", .value = 0x2220},
    {.name = "apos", .value = 0x0027},    {.name = "aring", .value = 0x00E5},   {.name = "asymp", .value = 0x2248},
    {.name = "atilde", .value = 0x00E3},  {.name = "auml", .value = 0x00E4},    {.name = "bdquo", .value = 0x201E},
    {.name = "beta", .value = 0x03B2},    {.name = "brvbar", .value = 0x00A6},  {.name = "bull", .value = 0x2022},
    {.name = "cap", .value = 0x2229},     {.name = "ccedil", .value = 0x00E7},  {.name = "cedil", .value = 0x00B8},
    {.name = "cent", .value = 0x00A2},    {.name = "chi", .value = 0x03C7},     {.name = "circ", .value = 0x02C6},
    {.name = "clubs", .value = 0x2663},   {.name = "cong", .value = 0x2245},    {.name = "copy", .value = 0x00A9},
    {.name = "crarr", .value = 0x21B5},   {.name = "cup", .value = 0x222A},     {.name = "curren", .value = 0x00A4},
    {.name = "dArr", .value = 0x21D3},    {.name = "dagger", .value = 0x2020},  {.name = "darr", .value = 0x2193},
    {.name = "deg", .value = 0x00B0},     {.name = "delta", .value = 0x03B4},   {.name = "diams", .value = 0x2666},
    {.name = "divide", .value = 0x00F7},  {.name = "eacute", .value = 0x00E9},  {.name = "ecirc", .value = 0x00EA},
    {.name = "egrave", .value = 0x00E8},  {.name = "empty", .value = 0x2205},   {.name = "emsp", .value = 0x2003},
    {.name = "ensp", .value = 0x2002},    {.name = "epsilon", .value = 0x03B5}, {.name = "equiv", .value = 0x2261},
    {.name = "eta", .value = 0x03B7},     {.name = "eth", .value = 0x00F0},     {.name = "euml", .value = 0x00EB},
    {.name = "euro", .value = 0x20AC},    {.name = "exist", .value = 0x2203},   {.name = "fnof", .value = 0x0192},
    {.name = "forall", .value = 0x2200},  {.name = "frac12", .value = 0x00BD},  {.name = "frac14", .value = 0x00BC},
    {.name = "frac34", .value = 0x00BE},  {.name = "frasl", .value = 0x2044},   {.name = "gamma", .value = 0x03B3},
    {.name = "ge", .value = 0x2265},      {.name = "gt", .value = 0x003E},      {.name = "hArr", .value = 0x21D4},
    {.name = "harr", .value = 0x2194},    {.name = "hearts", .value = 0x2665},  {.name = "hellip", .value = 0x2026},
    {.name = "iacute", .value = 0x00ED},  {.name = "icirc", .value = 0x00EE},   {.name = "iexcl", .value = 0x00A1},
    {.name = "igrave", .value = 0x00EC},  {.name = "image", .value = 0x2111},   {.name = "infin", .value = 0x221E},
    {.name = "int", .value = 0x222B},     {.name = "iota", .value = 0x03B9},    {.name = "iquest", .value = 0x00BF},
    {.name = "isin", .value = 0x2208},    {.name = "iuml", .value = 0x00EF},    {.name = "kappa", .value = 0x03BA},
    {.name = "lArr", .value = 0x21D0},    {.name = "lambda", .value = 0x03BB},  {.name = "lang", .value = 0x2329},
    {.name = "laquo", .value = 0x00AB},   {.name = "larr", .value = 0x2190},    {.name = "lceil", .value = 0x2308},
    {.name = "ldquo", .value = 0x201C},   {.name = "le", .value = 0x2264},      {.name = "lfloor", .value = 0x230A},
    {.name = "lowast", .value = 0x2217},  {.name = "loz", .value = 0x25CA},     {.name = "lrm", .value = 0x200E},
    {.name = "lsaquo", .value = 0x2039},  {.name = "lsquo", .value = 0x2018},   {.name = "lt", .value = 0x003C},
    {.name = "macr", .value = 0x00AF},    {.name = "mdash", .value = 0x2014},   {.name = "micro", .value = 0x00B5},
    {.name = "middot", .value = 0x00B7},  {.name = "minus", .value = 0x2212},   {.name = "mu", .value = 0x03BC},
    {.name = "nabla", .value = 0x2207},   {.name = "nbsp", .value = 0x00A0},    {.name = "ndash", .value = 0x2013},
    {.name = "ne", .value = 0x2260},      {.name = "ni", .value = 0x220B},      {.name = "not", .value = 0x00AC},
    {.name = "notin", .value = 0x2209},   {.name = "nsub", .value = 0x2284},    {.name = "ntilde", .value = 0x00F1},
    {.name = "nu", .value = 0x03BD},      {.name = "oacute", .value = 0x00F3},  {.name = "ocirc", .value = 0x00F4},
    {.name = "oelig", .value = 0x0153},   {.name = "ograve", .value = 0x00F2},  {.name = "oline", .value = 0x203E},
    {.name = "omega", .value = 0x03C9},   {.name = "omicron", .value = 0x03BF}, {.name = "oplus", .value = 0x2295},
    {.name = "or", .value = 0x2228},      {.name = "ordf", .value = 0x00AA},    {.name = "ordm", .value = 0x00BA},
    {.name = "oslash", .value = 0x00F8},  {.name = "otilde", .value = 0x00F5},  {.name = "otimes", .value = 0x2297},
    {.name = "ouml", .value = 0x00F6},    {.name = "para", .value = 0x00B6},    {.name = "part", .value = 0x2202},
    {.name = "permil", .value = 0x2030},  {.name = "perp", .value = 0x22A5},    {.name = "phi", .value = 0x03C6},
    {.name = "pi", .value = 0x03C0},      {.name = "piv", .value = 0x03D6},     {.name = "plusmn", .value = 0x00B1},
    {.name = "pound", .value = 0x00A3},   {.name = "prime", .value = 0x2032},   {.name = "prod", .value = 0x220F},
    {.name = "prop", .value = 0x221D},    {.name = "psi", .value = 0x03C8},     {.name = "quot", .value = 0x0022},
    {.name = "rArr", .value = 0x21D2},    {.name = "radic", .value = 0x221A},   {.name = "rang", .value = 0x232A},
    {.name = "raquo", .value = 0x00BB},   {.name = "rarr", .value = 0x2192},    {.name = "rceil", .value = 0x2309},
    {.name = "rdquo", .value = 0x201D},   {.name = "real", .value = 0x211C},    {.name = "reg", .value = 0x00AE},
    {.name = "rfloor", .value = 0x230B},  {.name = "rho", .value = 0x03C1},     {.name = "rlm", .value = 0x200F},
    {.name = "rsaquo", .value = 0x203A},  {.name = "rsquo", .value = 0x2019},   {.name = "sbquo", .value = 0x201A},
    {.name = "scaron", .value = 0x0161},  {.name = "sdot", .value = 0x22C5},    {.name = "sect", .value = 0x00A7},
    {.name = "shy", .value = 0x00AD},     {.name = "sigma", .value = 0x03C3},   {.name = "sigmaf", .value = 0x03C2},
    {.name = "sim", .value = 0x223C},     {.name = "spades", .value = 0x2660},  {.name = "sub", .value = 0x2282},
    {.name = "sube", .value = 0x2286},    {.name = "sum", .value = 0x2211},     {.name = "sup", .value = 0x2283},
    {.name = "sup1", .value = 0x00B9},    {.name = "sup2", .value = 0x00B2},    {.name = "sup3", .value = 0x00B3},
    {.name = "supe", .value = 0x2287},    {.name = "szlig", .value = 0x00DF},   {.name = "tau", .value = 0x03C4},
    {.name = "there4", .value = 0x2234},  {.name = "theta", .value = 0x03B8},   {.name = "thetasym", .value = 0x03D1},
    {.name = "thinsp", .value = 0x2009},  {.name = "thorn", .value = 0x00FE},   {.name = "tilde", .value = 0x02DC},
    {.name = "times", .value = 0x00D7},   {.name = "trade", .value = 0x2122},   {.name = "uArr", .value = 0x21D1},
    {.name = "uacute", .value = 0x00FA},  {.name = "uarr", .value = 0x2191},    {.name = "ucirc", .value = 0x00FB},
    {.name = "ugrave", .value = 0x00F9},  {.name = "uml", .value = 0x00A8},     {.name = "upsih", .value = 0x03D2},
    {.name = "upsilon", .value = 0x03C5}, {.name = "uuml", .value = 0x00FC},    {.name = "weierp", .value = 0x2118},
    {.name = "xi", .value = 0x03BE},      {.name = "yacute", .value = 0x00FD},  {.name = "yen", .value = 0x00A5},
    {.name = "yuml", .value = 0x00FF},    {.name = "zeta", .value = 0x03B6},    {.name = "zwj", .value = 0x200D},
    {.name = "zwnj", .value = 0x200C},
}};

static_assert(std::ranges::is_sorted(NAMED_REFERENCES, {}, &NamedReference::name));

/// Windows-1252 for the numeric references 0x80 to 0x9F, as HTML maps them; 0 keeps the control, which is removed.
constexpr std::array<char16_t, 32> WINDOWS_1252{0x20AC, 0,      0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
                                                0x2039, 0x0152, 0,      0x017D, 0,      0,      0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
                                                0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0,      0x017E, 0x0178};

/// Decodes the character reference at `text[at]`, which is `&`, into `out`. Returns the bytes it used, or 0 when
/// there is no reference there and the `&` is text.
std::size_t decodeReference(std::string_view text, std::size_t at, std::string& out)
{
    auto next = at + 1;
    if (next < text.size() && text[next] == '#')
    {
        ++next;
        const bool hex = next < text.size() && (text[next] == 'x' || text[next] == 'X');
        if (hex)
        {
            ++next;
        }
        const auto digits = next;
        std::uint32_t value = 0;
        while (next < text.size() && (hex ? isHexDigit(text[next]) : isAsciiDigit(text[next])))
        {
            // Saturates above U+10FFFF, which becomes U+FFFD.
            value = std::min<std::uint32_t>(value * (hex ? 16 : 10) + hexValue(text[next]), 0x110000);
            ++next;
        }
        if (next == digits)
        {
            return 0;
        }
        if (next < text.size() && text[next] == ';')
        {
            ++next;
        }
        char32_t character = value;
        if (character >= 0x80 && character <= 0x9F && WINDOWS_1252.at(character - 0x80) != 0)
        {
            character = WINDOWS_1252.at(character - 0x80);
        }
        appendCharacter(out, character);
        return next - at;
    }
    auto end = next;
    while (end < text.size() && end - next < MAX_REFERENCE_NAME && isAsciiAlphanumeric(text[end]))
    {
        ++end;
    }
    if (end == next || end >= text.size() || text[end] != ';')
    {
        return 0;
    }
    const auto name = text.substr(next, end - next);
    const auto found = std::ranges::lower_bound(NAMED_REFERENCES, name, {}, &NamedReference::name);
    if (found == NAMED_REFERENCES.end() || found->name != name)
    {
        return 0;
    }
    appendCharacter(out, found->value);
    return end + 1 - at;
}

/// Text with its character references decoded.
std::string decodedText(std::string_view text)
{
    std::string decoded;
    decoded.reserve(text.size());
    for (std::size_t at = 0; at < text.size();)
    {
        if (text[at] == '&')
        {
            if (const auto used = decodeReference(text, at, decoded); used > 0)
            {
                at += used;
                continue;
            }
        }
        decoded.push_back(text[at]);
        ++at;
    }
    return decoded;
}

// Tokenizer.

struct Attribute
{
    std::string name{}; ///< In lower case.
    std::string value{};
};

enum class TokenKind : std::uint8_t
{
    Text,
    StartTag,
    EndTag,
    Comment,
    End,
};

struct Token
{
    TokenKind kind = TokenKind::End;
    /// Text: the text, decoded unless it is raw text. Comment: what lies between `<!--` and `-->`. A tag: its name
    /// in lower case.
    std::string text{};
    std::vector<Attribute> attributes{};
    bool selfClosing = false;
    bool closed = true; ///< A comment ended by `-->`; false for one that runs to the end of the page.

    [[nodiscard]] const std::string* attribute(std::string_view name) const
    {
        const auto found = std::ranges::find(attributes, name, &Attribute::name);
        return found == attributes.end() ? nullptr : &found->value;
    }
};

enum class TextMode : std::uint8_t
{
    Data,
    RawText,         ///< `script`, `style` and the others whose content is text as written.
    ReplaceableText, ///< `title` and `textarea`: text with references.
};

TextMode textModeAfter(std::string_view name)
{
    constexpr std::array RAW_TEXT{"script"sv, "style"sv, "xmp"sv, "iframe"sv, "noembed"sv, "noframes"sv, "noscript"sv};
    if (std::ranges::contains(RAW_TEXT, name))
    {
        return TextMode::RawText;
    }
    if (name == "title" || name == "textarea")
    {
        return TextMode::ReplaceableText;
    }
    return TextMode::Data;
}

class Tokenizer
{
  public:
    explicit Tokenizer(std::string_view html) : m_Html(html)
    {}

    [[nodiscard]] std::size_t position() const noexcept
    {
        return m_Position;
    }

    [[nodiscard]] Token next()
    {
        if (m_Mode != TextMode::Data)
        {
            return elementText();
        }
        while (m_Position < m_Html.size())
        {
            if (!startsMarkup(m_Position))
            {
                return text();
            }
            const auto rest = m_Html.substr(m_Position);
            if (rest.starts_with("<!--"))
            {
                return comment();
            }
            if (rest[1] == '/' && isAsciiAlpha(rest[2]))
            {
                return tag(true);
            }
            if (rest[1] == '/' && rest[2] == '>')
            {
                m_Position += 3;
                continue;
            }
            if (rest[1] == '/' || rest[1] == '!' || rest[1] == '?')
            {
                skipBogusComment();
                continue;
            }
            return tag(false);
        }
        return {};
    }

  private:
    /// Whether the `<` at `at` starts a tag, an end tag or a comment; otherwise it is text.
    [[nodiscard]] bool startsMarkup(std::size_t at) const noexcept
    {
        if (m_Html[at] != '<' || at + 1 >= m_Html.size())
        {
            return false;
        }
        const auto next = m_Html[at + 1];
        return isAsciiAlpha(next) || next == '!' || next == '?' || (next == '/' && at + 2 < m_Html.size());
    }

    Token text()
    {
        const auto start = m_Position;
        do
        {
            m_Position = m_Html.find('<', m_Position + 1);
        } while (m_Position != std::string_view::npos && !startsMarkup(m_Position));
        m_Position = std::min(m_Position, m_Html.size());
        return {.kind = TokenKind::Text, .text = decodedText(m_Html.substr(start, m_Position - start))};
    }

    void skipBogusComment()
    {
        m_Position = std::min(m_Html.find('>', m_Position), m_Html.size() - 1) + 1;
    }

    Token comment()
    {
        m_Position += 4;
        Token token{.kind = TokenKind::Comment};
        // "<!-->" and "<!--->" are empty comments.
        for (const auto empty : {">"sv, "->"sv})
        {
            if (m_Html.substr(m_Position).starts_with(empty))
            {
                m_Position += empty.size();
                return token;
            }
        }
        // One scan forward for "-->" or "--!>", so that many comments take linear time.
        for (auto dashes = m_Html.find("--", m_Position); dashes != std::string_view::npos; dashes = m_Html.find("--", dashes + 1))
        {
            const auto rest = m_Html.substr(dashes + 2);
            if (rest.starts_with('>') || rest.starts_with("!>"))
            {
                token.text = m_Html.substr(m_Position, dashes - m_Position);
                m_Position = dashes + (rest.starts_with('>') ? 3 : 4);
                return token;
            }
        }
        token.text = m_Html.substr(m_Position);
        token.closed = false;
        m_Position = m_Html.size();
        return token;
    }

    void skipSpaces()
    {
        while (m_Position < m_Html.size() && isHtmlSpace(m_Html[m_Position]))
        {
            ++m_Position;
        }
    }

    /// A start or end tag; a tag that the page ends inside is dropped, as HTML drops it.
    Token tag(bool end)
    {
        m_Position += end ? 2 : 1;
        Token token{.kind = end ? TokenKind::EndTag : TokenKind::StartTag};
        while (m_Position < m_Html.size() && !isHtmlSpace(m_Html[m_Position]) && m_Html[m_Position] != '/' && m_Html[m_Position] != '>')
        {
            token.text.push_back(asciiLower(m_Html[m_Position]));
            ++m_Position;
        }
        while (true)
        {
            while (m_Position < m_Html.size() && (isHtmlSpace(m_Html[m_Position]) || m_Html[m_Position] == '/'))
            {
                token.selfClosing = m_Html[m_Position] == '/' && m_Position + 1 < m_Html.size() && m_Html[m_Position + 1] == '>';
                ++m_Position;
            }
            if (m_Position >= m_Html.size())
            {
                return {};
            }
            if (m_Html[m_Position] == '>')
            {
                ++m_Position;
                break;
            }
            token.selfClosing = false;
            // An attribute's name may start with '='.
            std::string name(1, asciiLower(m_Html[m_Position]));
            ++m_Position;
            while (m_Position < m_Html.size() && !isHtmlSpace(m_Html[m_Position]) && m_Html[m_Position] != '/' &&
                   m_Html[m_Position] != '>' && m_Html[m_Position] != '=')
            {
                name.push_back(asciiLower(m_Html[m_Position]));
                ++m_Position;
            }
            skipSpaces();
            std::string value;
            if (m_Position < m_Html.size() && m_Html[m_Position] == '=')
            {
                ++m_Position;
                skipSpaces();
                if (m_Position < m_Html.size() && (m_Html[m_Position] == '"' || m_Html[m_Position] == '\''))
                {
                    const auto close = m_Html.find(m_Html[m_Position], m_Position + 1);
                    if (close == std::string_view::npos)
                    {
                        m_Position = m_Html.size();
                        return {};
                    }
                    value = decodedText(m_Html.substr(m_Position + 1, close - m_Position - 1));
                    m_Position = close + 1;
                }
                else
                {
                    const auto start = m_Position;
                    while (m_Position < m_Html.size() && !isHtmlSpace(m_Html[m_Position]) && m_Html[m_Position] != '>')
                    {
                        ++m_Position;
                    }
                    value = decodedText(m_Html.substr(start, m_Position - start));
                }
            }
            // The first of two attributes with one name counts, as in HTML.
            if (!end && token.attributes.size() < MAX_TAG_ATTRIBUTES && token.attribute(name) == nullptr)
            {
                token.attributes.push_back({.name = std::move(name), .value = std::move(value)});
            }
        }
        if (end)
        {
            token.attributes.clear();
            token.selfClosing = false;
        }
        else
        {
            m_Mode = textModeAfter(token.text);
            if (m_Mode != TextMode::Data)
            {
                m_ElementName = token.text;
            }
        }
        return token;
    }

    /// The text of a raw-text or replaceable-text element, up to its end tag, which comes next, or to the end.
    Token elementText()
    {
        const auto start = m_Position;
        auto end = m_Html.size();
        for (auto open = m_Html.find("</", start); open != std::string_view::npos; open = m_Html.find("</", open + 2))
        {
            const auto after = open + 2 + m_ElementName.size();
            if (after < m_Html.size() && equalsIgnoringAsciiCase(m_Html.substr(open + 2, m_ElementName.size()), m_ElementName) &&
                (isHtmlSpace(m_Html[after]) || m_Html[after] == '/' || m_Html[after] == '>'))
            {
                end = open;
                break;
            }
        }
        const auto content = m_Html.substr(start, end - start);
        Token token{.kind = TokenKind::Text, .text = m_Mode == TextMode::ReplaceableText ? decodedText(content) : std::string(content)};
        m_Position = end;
        m_Mode = TextMode::Data;
        m_ElementName.clear();
        return token;
    }

    std::string_view m_Html;
    std::string m_ElementName{};
    std::size_t m_Position = 0;
    TextMode m_Mode = TextMode::Data;
};

// The sanitizer's element rules.

enum class Rule : std::uint8_t
{
    Keep,
    Div,    ///< Kept as `div`.
    Drop,   ///< Left out with its content.
    Skip,   ///< An empty element, left out.
    Unwrap, ///< Left out, its content kept.
};

struct ElementRule
{
    std::string_view name;
    Rule rule;
};

constexpr auto ELEMENT_RULES = std::to_array<ElementRule>({
    {.name = "a", .rule = Rule::Keep},          {.name = "address", .rule = Rule::Div},   {.name = "applet", .rule = Rule::Drop},
    {.name = "area", .rule = Rule::Skip},       {.name = "article", .rule = Rule::Div},   {.name = "aside", .rule = Rule::Div},
    {.name = "audio", .rule = Rule::Drop},      {.name = "b", .rule = Rule::Keep},        {.name = "base", .rule = Rule::Skip},
    {.name = "blockquote", .rule = Rule::Keep}, {.name = "br", .rule = Rule::Keep},       {.name = "button", .rule = Rule::Drop},
    {.name = "canvas", .rule = Rule::Drop},     {.name = "caption", .rule = Rule::Keep},  {.name = "center", .rule = Rule::Div},
    {.name = "code", .rule = Rule::Keep},       {.name = "col", .rule = Rule::Skip},      {.name = "datalist", .rule = Rule::Drop},
    {.name = "dd", .rule = Rule::Keep},         {.name = "details", .rule = Rule::Div},   {.name = "div", .rule = Rule::Keep},
    {.name = "dl", .rule = Rule::Keep},         {.name = "dt", .rule = Rule::Keep},       {.name = "em", .rule = Rule::Keep},
    {.name = "embed", .rule = Rule::Skip},      {.name = "fieldset", .rule = Rule::Div},  {.name = "figcaption", .rule = Rule::Div},
    {.name = "figure", .rule = Rule::Div},      {.name = "footer", .rule = Rule::Div},    {.name = "form", .rule = Rule::Div},
    {.name = "frame", .rule = Rule::Skip},      {.name = "frameset", .rule = Rule::Drop}, {.name = "h1", .rule = Rule::Keep},
    {.name = "h2", .rule = Rule::Keep},         {.name = "h3", .rule = Rule::Keep},       {.name = "h4", .rule = Rule::Keep},
    {.name = "h5", .rule = Rule::Keep},         {.name = "h6", .rule = Rule::Keep},       {.name = "header", .rule = Rule::Div},
    {.name = "hr", .rule = Rule::Keep},         {.name = "i", .rule = Rule::Keep},        {.name = "iframe", .rule = Rule::Drop},
    {.name = "img", .rule = Rule::Keep},        {.name = "input", .rule = Rule::Skip},    {.name = "keygen", .rule = Rule::Skip},
    {.name = "legend", .rule = Rule::Div},      {.name = "li", .rule = Rule::Keep},       {.name = "link", .rule = Rule::Skip},
    {.name = "main", .rule = Rule::Div},        {.name = "map", .rule = Rule::Drop},      {.name = "math", .rule = Rule::Drop},
    {.name = "meta", .rule = Rule::Skip},       {.name = "nav", .rule = Rule::Div},       {.name = "noembed", .rule = Rule::Drop},
    {.name = "noframes", .rule = Rule::Drop},   {.name = "noscript", .rule = Rule::Drop}, {.name = "object", .rule = Rule::Drop},
    {.name = "ol", .rule = Rule::Keep},         {.name = "p", .rule = Rule::Keep},        {.name = "param", .rule = Rule::Skip},
    {.name = "pre", .rule = Rule::Keep},        {.name = "script", .rule = Rule::Drop},   {.name = "section", .rule = Rule::Div},
    {.name = "select", .rule = Rule::Drop},     {.name = "source", .rule = Rule::Skip},   {.name = "strong", .rule = Rule::Keep},
    {.name = "style", .rule = Rule::Drop},      {.name = "sub", .rule = Rule::Keep},      {.name = "summary", .rule = Rule::Div},
    {.name = "sup", .rule = Rule::Keep},        {.name = "svg", .rule = Rule::Drop},      {.name = "table", .rule = Rule::Keep},
    {.name = "tbody", .rule = Rule::Keep},      {.name = "td", .rule = Rule::Keep},       {.name = "template", .rule = Rule::Drop},
    {.name = "textarea", .rule = Rule::Drop},   {.name = "tfoot", .rule = Rule::Keep},    {.name = "th", .rule = Rule::Keep},
    {.name = "thead", .rule = Rule::Keep},      {.name = "title", .rule = Rule::Drop},    {.name = "tr", .rule = Rule::Keep},
    {.name = "track", .rule = Rule::Skip},      {.name = "tt", .rule = Rule::Keep},       {.name = "u", .rule = Rule::Keep},
    {.name = "ul", .rule = Rule::Keep},         {.name = "video", .rule = Rule::Drop},
});

static_assert(std::ranges::is_sorted(ELEMENT_RULES, {}, &ElementRule::name));

/// The rule for an element, and the name it is kept as, which is static text.
std::pair<Rule, std::string_view> ruleFor(std::string_view name)
{
    const auto found = std::ranges::lower_bound(ELEMENT_RULES, name, {}, &ElementRule::name);
    if (found == ELEMENT_RULES.end() || found->name != name)
    {
        return {Rule::Unwrap, {}};
    }
    return {found->rule, found->rule == Rule::Div ? "div"sv : found->name};
}

bool isInline(std::string_view name)
{
    constexpr std::array INLINE{"a"sv, "b"sv, "br"sv, "code"sv, "em"sv, "i"sv, "img"sv, "strong"sv, "sub"sv, "sup"sv, "tt"sv, "u"sv};
    return std::ranges::contains(INLINE, name);
}

bool isVoid(std::string_view name)
{
    return name == "br" || name == "hr" || name == "img";
}

/// HTML's empty elements, which have no end tag and no content.
bool isEmptyElement(std::string_view name)
{
    constexpr std::array EMPTY{"area"sv,
                               "base"sv,
                               "br"sv,
                               "col"sv,
                               "embed"sv,
                               "frame"sv,
                               "hr"sv,
                               "img"sv,
                               "input"sv,
                               "keygen"sv,
                               "link"sv,
                               "meta"sv,
                               "param"sv,
                               "source"sv,
                               "track"sv,
                               "wbr"sv};
    return std::ranges::contains(EMPTY, name);
}

/// A block that closes an open `p`.
bool closesParagraph(std::string_view name)
{
    constexpr std::array BLOCKS{
        "blockquote"sv, "div"sv, "dl"sv, "h1"sv, "h2"sv, "h3"sv, "h4"sv, "h5"sv, "h6"sv, "hr"sv, "ol"sv, "p"sv, "pre"sv, "table"sv, "ul"sv};
    return std::ranges::contains(BLOCKS, name);
}

/// A kept link's or image's target (html.hpp, `HtmlReference`), or nothing.
std::optional<std::string> keptTarget(std::string_view value)
{
    while (!value.empty() && static_cast<unsigned char>(value.front()) <= 0x20)
    {
        value.remove_prefix(1);
    }
    while (!value.empty() && static_cast<unsigned char>(value.back()) <= 0x20)
    {
        value.remove_suffix(1);
    }
    std::string target;
    std::ranges::copy_if(value, std::back_inserter(target), [](char c) { return c != '\t' && c != '\n' && c != '\r'; });
    if (target.empty() || target.size() > limits::MAX_TARGET_BYTES)
    {
        return std::nullopt;
    }
    if (isAsciiAlpha(target.front()))
    {
        std::size_t end = 1;
        while (end < target.size() && (isAsciiAlphanumeric(target[end]) || target[end] == '+' || target[end] == '-' || target[end] == '.'))
        {
            ++end;
        }
        if (end < target.size() && target[end] == ':')
        {
            const auto scheme = asciiLowered(std::string_view(target).substr(0, end));
            if (scheme != "http" && scheme != "https")
            {
                return std::nullopt;
            }
        }
    }
    return target;
}

/// A whole number at the start of an attribute's value after spaces, saturated, or nothing. `allowPercent` false
/// refuses a percentage.
std::optional<std::uint64_t> leadingNumber(std::string_view value, bool allowPercent)
{
    value = trimmedHtmlSpace(value);
    std::size_t end = 0;
    std::uint64_t number = 0;
    while (end < value.size() && isAsciiDigit(value[end]))
    {
        number = std::min<std::uint64_t>(number * 10 + static_cast<std::uint64_t>(value[end] - '0'), 1'000'000);
        ++end;
    }
    if (end == 0 || (!allowPercent && end < value.size() && value[end] == '%'))
    {
        return std::nullopt;
    }
    return number;
}

/// Whether a `lang` value is a language tag: letters, then parts of letters and digits after '-', each of 1 to 8,
/// at most 35 characters.
bool isLanguageTag(std::string_view value)
{
    if (value.empty() || value.size() > 35)
    {
        return false;
    }
    std::size_t part = 0;
    bool first = true;
    for (const auto c : value)
    {
        if (c == '-')
        {
            if (part == 0)
            {
                return false;
            }
            part = 0;
            first = false;
            continue;
        }
        if (!(first ? isAsciiAlpha(c) : isAsciiAlphanumeric(c)) || ++part > 8)
        {
            return false;
        }
    }
    return part > 0;
}

void appendEscaped(std::string& out, std::string_view text)
{
    for (const auto c : text)
    {
        switch (c)
        {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        default:
            out.push_back(c);
        }
    }
}

/// The grid that Qt's HTML importer builds for one table: every row as wide as the widest. A cell is placed as Qt
/// places it, after the columns that a row span from an earlier row still covers.
struct TableGrid
{
    std::uint64_t rows = 0;
    std::uint64_t spannedRows = 0;         ///< The rows that the row spans reach.
    std::uint64_t column = 0;              ///< Where the current row's next cell may start.
    std::uint64_t columns = 0;             ///< The widest row.
    std::vector<std::uint64_t> freeFrom{}; ///< Per column, the first row that no row span covers.

    void startRow()
    {
        ++rows;
        column = 0;
    }

    void place(std::uint64_t columnSpan, std::uint64_t rowSpan)
    {
        if (rows == 0)
        {
            startRow();
        }
        const auto row = rows - 1;
        while (column < freeFrom.size() && freeFrom[column] > row)
        {
            ++column;
        }
        const auto end = column + columnSpan;
        if (freeFrom.size() < end)
        {
            freeFrom.resize(end, 0);
        }
        std::fill(
            freeFrom.begin() + static_cast<std::ptrdiff_t>(column), freeFrom.begin() + static_cast<std::ptrdiff_t>(end), row + rowSpan);
        column = end;
        columns = std::max(columns, column);
        spannedRows = std::max(spannedRows, row + rowSpan);
    }

    [[nodiscard]] std::uint64_t cells() const noexcept
    {
        return std::max(rows, spannedRows) * columns;
    }
};

struct OutputAttribute
{
    std::string_view name;
    std::string value;
};

/// Builds the sanitized page, and beside it the page's text alone for a page that exceeds a bound.
class Sanitizer
{
  public:
    explicit Sanitizer(const HtmlLimits& limits) : m_Limits(limits)
    {}

    void exceed(HtmlBound bound)
    {
        if (!m_Exceeded)
        {
            m_Exceeded = bound;
        }
    }

    void add(const Token& token)
    {
        switch (token.kind)
        {
        case TokenKind::Text:
            if (m_Skipped.empty())
            {
                appendText(token.text);
            }
            break;
        case TokenKind::StartTag:
            start(token);
            break;
        case TokenKind::EndTag:
            end(token.text);
            break;
        case TokenKind::Comment:
        case TokenKind::End:
            break;
        }
    }

    [[nodiscard]] SanitizedHtml finish()
    {
        closeThrough(0);
        SanitizedHtml result;
        if (m_Exceeded)
        {
            result.exceeded = m_Exceeded;
            result.html = plainParagraphs();
            return result;
        }
        result.html = std::move(m_Html);
        result.references = std::move(m_References);
        return result;
    }

  private:
    void appendText(std::string_view text)
    {
        if (!m_Exceeded)
        {
            appendEscaped(m_Html, text);
        }
        appendPlain(text);
    }

    void appendPlain(std::string_view text)
    {
        for (const auto c : text)
        {
            if (isHtmlSpace(c))
            {
                if (!m_Plain.empty() && m_Plain.back() != ' ' && m_Plain.back() != '\n')
                {
                    m_Plain.push_back(' ');
                }
            }
            else
            {
                m_Plain.push_back(c);
            }
        }
    }

    void plainBreak()
    {
        while (!m_Plain.empty() && m_Plain.back() == ' ')
        {
            m_Plain.pop_back();
        }
        if (!m_Plain.empty() && m_Plain.back() != '\n')
        {
            m_Plain.push_back('\n');
        }
    }

    [[nodiscard]] std::string plainParagraphs() const
    {
        std::string html;
        std::size_t start = 0;
        while (start < m_Plain.size())
        {
            const auto end = std::min(m_Plain.find('\n', start), m_Plain.size());
            if (const auto line = trimmedHtmlSpace(std::string_view(m_Plain).substr(start, end - start)); !line.empty())
            {
                html += "<p>";
                appendEscaped(html, line);
                html += "</p>";
            }
            start = end + 1;
        }
        return html;
    }

    /// The index of the nearest open element named in `names`, or the number of open elements.
    template <std::size_t N> [[nodiscard]] std::size_t nearest(const std::array<std::string_view, N>& names) const
    {
        for (auto at = m_Open.size(); at-- > 0;)
        {
            if (std::ranges::contains(names, m_Open[at]))
            {
                return at;
            }
        }
        return m_Open.size();
    }

    [[nodiscard]] bool isOpen(std::size_t at, std::string_view name) const
    {
        return at < m_Open.size() && m_Open[at] == name;
    }

    /// Closes the open elements from the innermost down to the one at `at`.
    void closeThrough(std::size_t at)
    {
        while (m_Open.size() > at)
        {
            const auto name = m_Open.back();
            m_Open.pop_back();
            if (name == "table" && !m_Tables.empty())
            {
                m_ClosedTableCells += m_Tables.back().cells();
                m_Tables.pop_back();
            }
            if (!m_Exceeded)
            {
                m_Html += "</";
                m_Html += name;
                m_Html += '>';
            }
        }
    }

    void closeOpenParagraph()
    {
        for (auto at = m_Open.size(); at-- > 0;)
        {
            if (m_Open[at] == "p")
            {
                closeThrough(at);
                return;
            }
            if (!isInline(m_Open[at]))
            {
                return;
            }
        }
    }

    /// Closes what a new element of this name closes. False when the element is unwrapped instead.
    bool prepareFor(std::string_view name)
    {
        if (closesParagraph(name))
        {
            closeOpenParagraph();
        }
        if (name == "li")
        {
            const auto at = nearest(std::array{"li"sv, "ol"sv, "ul"sv});
            if (at == m_Open.size())
            {
                return false;
            }
            if (isOpen(at, "li"))
            {
                closeThrough(at);
            }
        }
        else if (name == "dt" || name == "dd")
        {
            const auto at = nearest(std::array{"dd"sv, "dl"sv, "dt"sv});
            if (at == m_Open.size())
            {
                return false;
            }
            if (!isOpen(at, "dl"))
            {
                closeThrough(at);
            }
        }
        else if (name == "thead" || name == "tbody" || name == "tfoot" || name == "caption")
        {
            const auto at = nearest(std::array{"table"sv, "tbody"sv, "tfoot"sv, "thead"sv});
            if (at == m_Open.size())
            {
                return false;
            }
            closeThrough(at + 1);
            if (!isOpen(at, "table"))
            {
                closeThrough(at);
            }
        }
        else if (name == "tr")
        {
            const auto at = nearest(std::array{"table"sv, "tbody"sv, "tfoot"sv, "thead"sv, "tr"sv});
            if (at == m_Open.size())
            {
                return false;
            }
            closeThrough(isOpen(at, "tr") ? at : at + 1);
        }
        else if (name == "td" || name == "th")
        {
            auto at = nearest(std::array{"table"sv, "tbody"sv, "td"sv, "tfoot"sv, "th"sv, "thead"sv, "tr"sv});
            if (at == m_Open.size())
            {
                return false;
            }
            if (isOpen(at, "td") || isOpen(at, "th"))
            {
                closeThrough(at);
            }
            else if (!isOpen(at, "tr"))
            {
                // A cell directly in a table or a section is put in a row, as HTML does.
                closeThrough(at + 1);
                if (!open("tr", {}))
                {
                    return false;
                }
            }
        }
        else if (name == "a")
        {
            if (const auto at = nearest(std::array{"a"sv}); at < m_Open.size())
            {
                closeThrough(at);
            }
        }
        return true;
    }

    /// The cells of all tables, as Qt's importer lays them out: each table as a grid of its rows, also those its row
    /// spans reach, times its widest row with column spans.
    [[nodiscard]] std::uint64_t tableCells() const
    {
        auto cells = m_ClosedTableCells;
        for (const auto& table : m_Tables)
        {
            cells += table.cells();
        }
        return cells;
    }

    /// Writes an element's start tag and counts it. False when a bound is exceeded. `span` is a cell's column and row
    /// span.
    bool open(std::string_view name, const std::vector<OutputAttribute>& attributes, std::pair<std::uint64_t, std::uint64_t> span = {1, 1})
    {
        if (!m_Exceeded)
        {
            if (++m_Elements > m_Limits.maxElements)
            {
                exceed(HtmlBound::Elements);
            }
            else if (!isVoid(name) && m_Open.size() >= m_Limits.maxNesting)
            {
                exceed(HtmlBound::Nesting);
            }
            else if (!m_Tables.empty() && (name == "tr" || name == "td" || name == "th"))
            {
                if (name == "tr")
                {
                    m_Tables.back().startRow();
                }
                else
                {
                    m_Tables.back().place(span.first, span.second);
                }
                if (tableCells() > m_Limits.maxTableCells)
                {
                    exceed(HtmlBound::TableCells);
                }
            }
        }
        if (m_Exceeded)
        {
            // Nothing more is written, but the open elements are still followed, within the nesting bound, so that the
            // plain text breaks at blocks and a dropped element still ends at the end tag of one open around it.
            if (!isVoid(name) && m_Open.size() < m_Limits.maxNesting)
            {
                m_Open.push_back(name);
            }
            return false;
        }
        m_Html += '<';
        m_Html += name;
        for (const auto& [attributeName, value] : attributes)
        {
            m_Html += ' ';
            m_Html += attributeName;
            m_Html += "=\"";
            appendEscaped(m_Html, value);
            m_Html += '"';
        }
        m_Html += '>';
        if (!isVoid(name))
        {
            m_Open.push_back(name);
        }
        if (name == "table")
        {
            m_Tables.emplace_back();
        }
        return true;
    }

    /// A self-closing `svg` or `math` has no content; for the other elements HTML ignores the '/'.
    [[nodiscard]] static bool hasNoContent(const Token& token)
    {
        return token.selfClosing && (token.text == "svg" || token.text == "math");
    }

    void start(const Token& token)
    {
        const auto& name = token.text;
        if (!m_Skipped.empty())
        {
            if (hasNoContent(token) || isEmptyElement(name))
            {
                return;
            }
            // A `button` inside a button closes the first, as in HTML, so buttons do not nest.
            if (name == "button")
            {
                if (const auto found = std::ranges::find(m_Skipped, "button"); found != m_Skipped.end())
                {
                    m_Skipped.erase(found, m_Skipped.end());
                }
            }
            if (m_Skipped.size() < m_Limits.maxNesting)
            {
                m_Skipped.push_back(name);
            }
            else
            {
                // Deeper elements are not followed, so an end tag can no longer be told from an enclosing element's:
                // only the dropped element's own end tags end it.
                m_SkippedUntracked = true;
            }
            return;
        }
        const auto [rule, keptName] = ruleFor(name);
        switch (rule)
        {
        case Rule::Drop:
            if (!hasNoContent(token))
            {
                m_Skipped.assign(1, name);
                m_SkippedUntracked = false;
            }
            return;
        case Rule::Skip:
        case Rule::Unwrap:
            return;
        case Rule::Keep:
        case Rule::Div:
            break;
        }
        // The plain text breaks at every block and line break, also once a bound is exceeded and nothing more is
        // written to the page.
        if (!isInline(keptName) || keptName == "br")
        {
            plainBreak();
        }
        if (!prepareFor(keptName))
        {
            return;
        }
        std::vector<OutputAttribute> attributes;
        for (const auto* global : {"dir", "lang"})
        {
            const auto* value = token.attribute(global);
            if (value == nullptr)
            {
                continue;
            }
            const auto lowered = asciiLowered(*value);
            if (std::string_view(global) == "dir" && (lowered == "ltr" || lowered == "rtl" || lowered == "auto"))
            {
                attributes.push_back({.name = "dir", .value = lowered});
            }
            else if (std::string_view(global) == "lang" && isLanguageTag(*value))
            {
                attributes.push_back({.name = "lang", .value = *value});
            }
        }
        std::pair<std::uint64_t, std::uint64_t> cellSpan{1, 1};
        std::optional<HtmlReference> reference;
        if (keptName == "a")
        {
            const auto* href = token.attribute("href");
            auto target = href == nullptr ? std::nullopt : keptTarget(*href);
            if (!target)
            {
                return;
            }
            attributes.insert(attributes.begin(), {.name = "href", .value = *target});
            reference = HtmlReference{.kind = HtmlReferenceKind::Link, .target = std::move(*target)};
        }
        else if (keptName == "img")
        {
            const auto* src = token.attribute("src");
            const auto* alt = token.attribute("alt");
            auto target = src == nullptr ? std::nullopt : keptTarget(*src);
            if (!target)
            {
                if (alt != nullptr)
                {
                    appendText(*alt);
                }
                return;
            }
            std::vector<OutputAttribute> image{{.name = "src", .value = *target}};
            if (alt != nullptr)
            {
                image.push_back({.name = "alt", .value = *alt});
            }
            for (const auto* size : {"width", "height"})
            {
                const auto* value = token.attribute(size);
                const auto pixels = value == nullptr ? std::nullopt : leadingNumber(*value, false);
                if (pixels && *pixels > 0)
                {
                    image.push_back({.name = size, .value = std::to_string(std::min<std::uint64_t>(*pixels, limits::MAX_IMAGE_DIMENSION))});
                }
            }
            image.insert(image.end(), attributes.begin(), attributes.end());
            attributes = std::move(image);
            reference = HtmlReference{.kind = HtmlReferenceKind::Image, .target = std::move(*target)};
        }
        else if (keptName == "td" || keptName == "th")
        {
            std::vector<OutputAttribute> spans;
            const auto span = [&](std::string_view spanName, std::uint64_t largest)
            {
                const auto* value = token.attribute(spanName);
                const auto number = value == nullptr ? std::nullopt : leadingNumber(*value, true);
                const auto clamped = std::clamp<std::uint64_t>(number.value_or(1), 1, largest);
                if (clamped > 1)
                {
                    spans.push_back({.name = spanName, .value = std::to_string(clamped)});
                }
                return clamped;
            };
            const auto columns = span("colspan", MAX_COLUMN_SPAN);
            cellSpan = {columns, span("rowspan", MAX_ROW_SPAN)};
            attributes.insert(attributes.begin(), spans.begin(), spans.end());
        }
        if (open(keptName, attributes, cellSpan) && reference)
        {
            m_References.push_back(std::move(*reference));
        }
        // A kept image shows its `alt`; the plain text has it as text, also once a bound is exceeded.
        if (const auto* alt = token.attribute("alt"); keptName == "img" && alt != nullptr)
        {
            appendPlain(*alt);
        }
    }

    void end(std::string_view name)
    {
        const auto [rule, keptName] = ruleFor(name);
        const bool kept = rule == Rule::Keep || rule == Rule::Div;
        if (!m_Skipped.empty())
        {
            // An end tag closes the innermost element of its name inside the dropped one, or the dropped one itself.
            if (const auto found = std::ranges::find(m_Skipped.rbegin(), m_Skipped.rend(), name); found != m_Skipped.rend())
            {
                m_Skipped.erase(std::prev(found.base()), m_Skipped.end());
                return;
            }
            // Otherwise the end tag of an element that is open around the dropped one closes both, as in HTML:
            // `<div><button>Go</div>` ends the button with the div, and the rest of the page is kept.
            if (m_SkippedUntracked || !kept || std::ranges::find(m_Open, keptName) == m_Open.end())
            {
                return;
            }
            m_Skipped.clear();
        }
        if (!kept)
        {
            return;
        }
        if (!isInline(keptName))
        {
            plainBreak();
        }
        for (auto at = m_Open.size(); at-- > 0;)
        {
            if (m_Open[at] == keptName)
            {
                closeThrough(at);
                return;
            }
        }
    }

    const HtmlLimits& m_Limits;
    std::string m_Html{};
    std::string m_Plain{};
    std::vector<std::string_view> m_Open{};
    std::vector<HtmlReference> m_References{};
    /// The dropped element whose content is being left out, then the elements open inside it.
    std::vector<std::string> m_Skipped{};
    bool m_SkippedUntracked = false;
    std::size_t m_Elements = 0;
    std::vector<TableGrid> m_Tables{};
    std::uint64_t m_ClosedTableCells = 0;
    std::optional<HtmlBound> m_Exceeded{};
};

/// Whether a comment is a redirect, and its path.
std::optional<std::string_view> redirectIn(std::string_view comment)
{
    comment = trimmedHtmlSpace(comment);
    constexpr auto MARKER = "redirect:"sv;
    if (!comment.starts_with(MARKER))
    {
        return std::nullopt;
    }
    return trimmedHtmlSpace(comment.substr(MARKER.size()));
}

std::string collapsedHtmlSpace(std::string_view text)
{
    std::string collapsed;
    for (const auto c : trimmedHtmlSpace(text))
    {
        if (!isHtmlSpace(c))
        {
            collapsed.push_back(c);
        }
        else if (collapsed.back() != ' ')
        {
            collapsed.push_back(' ');
        }
    }
    return collapsed;
}

} // namespace

SanitizedHtml sanitizeHtml(std::string_view page, const HtmlOptions& options)
{
    const auto clean = cleanPage(page, options.limits.maxBytes, options.cancelled);
    if (clean.cancelled)
    {
        return {.cancelled = true};
    }
    Sanitizer sanitizer(options.limits);
    if (clean.truncated)
    {
        sanitizer.exceed(HtmlBound::Bytes);
    }
    Tokenizer tokenizer(clean.text);
    CancelPoll poll(options.cancelled);
    while (true)
    {
        if (poll.at(tokenizer.position()))
        {
            return {.cancelled = true};
        }
        const auto token = tokenizer.next();
        if (token.kind == TokenKind::End)
        {
            break;
        }
        sanitizer.add(token);
    }
    return sanitizer.finish();
}

PageInfo readPageInfo(std::string_view page, const HtmlOptions& options)
{
    const auto clean = cleanPage(page, options.limits.maxBytes, options.cancelled);
    if (clean.cancelled)
    {
        return {.cancelled = true};
    }
    PageInfo info;
    Tokenizer tokenizer(clean.text);
    CancelPoll poll(options.cancelled);
    bool inTitle = false;
    bool titleRead = false;
    bool redirectRead = false;
    std::string title;
    while (true)
    {
        if (poll.at(tokenizer.position()))
        {
            return {.cancelled = true};
        }
        const auto token = tokenizer.next();
        if (token.kind == TokenKind::End)
        {
            break;
        }
        if (token.kind == TokenKind::StartTag && token.text == "title" && !titleRead)
        {
            inTitle = true;
            title.clear();
        }
        else if (token.kind == TokenKind::Text && inTitle)
        {
            title += token.text;
        }
        else if (token.kind == TokenKind::EndTag && token.text == "title" && inTitle)
        {
            inTitle = false;
            titleRead = true;
            if (auto collapsed = collapsedHtmlSpace(title); !collapsed.empty())
            {
                info.title = std::move(collapsed);
            }
        }
        else if (token.kind == TokenKind::StartTag && token.text == "meta" && info.metadata.size() < options.limits.maxElements)
        {
            const auto* name = token.attribute("name");
            const auto* content = token.attribute("content");
            if (name != nullptr && content != nullptr && !name->empty() && !content->empty())
            {
                info.metadata.push_back({.name = *name, .value = *content});
            }
        }
        else if (token.kind == TokenKind::Comment && token.closed && !redirectRead)
        {
            if (const auto redirect = redirectIn(token.text))
            {
                redirectRead = true;
                if (!redirect->empty())
                {
                    info.redirect = std::string(*redirect);
                }
            }
        }
    }
    return info;
}

} // namespace motrack::library
