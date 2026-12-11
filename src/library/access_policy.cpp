#include "library/access_policy.hpp"

#include "library/java_string.hpp"
#include "library/limits.hpp"
#include "library/paths.hpp"
#include "library/resource.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace motrack::library
{

/// The only maker of checked targets (a friend of `CheckedTarget` and `PendingTarget`).
struct TargetFactory
{
    /// The checked parts of a target that names a member of an archive; both empty for any other target.
    struct Parts
    {
        std::string archive;
        std::string member;
    };

    /// What only a web target has.
    struct Web
    {
        WebScheme scheme = WebScheme::Https;
        std::string host;
        std::uint16_t port = 0;
        AddressClass hostClass = AddressClass::Public;
        unsigned redirects = 0;
    };

    [[nodiscard]] static CheckedTarget target(std::string text, Parts parts, TargetKind kind, Purpose purpose)
    {
        CheckedTarget target;
        target.m_Text = std::move(text);
        target.m_ArchivePath = std::move(parts.archive);
        target.m_MemberPath = std::move(parts.member);
        target.m_Kind = kind;
        target.m_Purpose = purpose;
        return target;
    }

    [[nodiscard]] static CheckedTarget webTarget(std::string text, Parts parts, Web web, Purpose purpose)
    {
        auto made = target(std::move(text), std::move(parts), TargetKind::Web, purpose);
        made.m_Scheme = web.scheme;
        made.m_Host = std::move(web.host);
        made.m_Port = web.port;
        made.m_HostClass = web.hostClass;
        made.m_Redirects = web.redirects;
        return made;
    }

    [[nodiscard]] static PendingTarget pending(CheckedTarget target)
    {
        return PendingTarget(std::move(target));
    }
};

namespace
{

template <typename T> using Result = std::expected<T, RefusalReason>;
using Parts = TargetFactory::Parts;

constexpr std::uint16_t HTTP_PORT = 80;
constexpr std::uint16_t HTTPS_PORT = 443;
constexpr std::uint32_t IPV4_END = 0xFFFFFFFFU;
constexpr std::string_view UPPER_HEX = "0123456789ABCDEF";
/// The NT object-manager prefix `\??\`, forward-slashed. (Written in two pieces: "??/" is a trigraph.)
constexpr std::string_view NT_OBJECT_PREFIX = "/?"
                                              "?/";

constexpr bool isLetter(char c) noexcept
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

constexpr bool isDigit(char c) noexcept
{
    return c >= '0' && c <= '9';
}

/// The value of a hexadecimal digit, or 16 for any other character.
constexpr unsigned hexValue(char c) noexcept
{
    if (isDigit(c))
    {
        return static_cast<unsigned>(c - '0');
    }
    if (c >= 'a' && c <= 'f')
    {
        return static_cast<unsigned>(c - 'a') + 10;
    }
    if (c >= 'A' && c <= 'F')
    {
        return static_cast<unsigned>(c - 'A') + 10;
    }
    return 16;
}

constexpr bool isHexDigit(char c) noexcept
{
    return hexValue(c) < 16;
}

void appendDecimal(std::string& out, unsigned value)
{
    std::array<char, 10> digits{};
    const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), value).ptr;
    out.append(digits.data(), end);
}

/// Valid UTF-8 (shortest forms, no surrogates) without control characters: C0, DEL and C1.
bool isCleanText(std::string_view text) noexcept
{
    std::size_t index = 0;
    while (index < text.size())
    {
        const auto lead = static_cast<unsigned char>(text[index]);
        if (lead < 0x80)
        {
            if (lead < 0x20 || lead == 0x7F)
            {
                return false;
            }
            ++index;
            continue;
        }
        std::size_t length = 0;
        std::uint32_t codePoint = 0;
        std::uint32_t minimum = 0;
        if ((lead & 0xE0U) == 0xC0U)
        {
            length = 2;
            codePoint = lead & 0x1FU;
            minimum = 0x80;
        }
        else if ((lead & 0xF0U) == 0xE0U)
        {
            length = 3;
            codePoint = lead & 0x0FU;
            minimum = 0x800;
        }
        else if ((lead & 0xF8U) == 0xF0U)
        {
            length = 4;
            codePoint = lead & 0x07U;
            minimum = 0x10000;
        }
        else
        {
            return false;
        }
        if (text.size() - index < length)
        {
            return false;
        }
        for (std::size_t offset = 1; offset < length; ++offset)
        {
            const auto continuation = static_cast<unsigned char>(text[index + offset]);
            if ((continuation & 0xC0U) != 0x80U)
            {
                return false;
            }
            codePoint = (codePoint << 6U) | (continuation & 0x3FU);
        }
        const bool surrogate = codePoint >= 0xD800 && codePoint <= 0xDFFF;
        const bool control = codePoint <= 0x9F;
        if (codePoint < minimum || codePoint > 0x10FFFF || surrogate || control)
        {
            return false;
        }
        index += length;
    }
    return true;
}

// Hosts.

struct Host
{
    std::string text; ///< Canonical: lower case, IPv4 dotted, IPv6 in brackets.
    AddressClass addressClass = AddressClass::Public;
};

/// 127/8, 10/8, 172.16/12, 192.168/16, 169.254/16, 100.64/10 (carrier-grade NAT, RFC 6598) and 0.0.0.0.
constexpr bool isPrivateIpv4(std::uint32_t address) noexcept
{
    return address == 0 || (address >> 24U) == 127 || (address >> 24U) == 10 || (address >> 20U) == 0xAC1 || (address >> 16U) == 0xC0A8 ||
           (address >> 16U) == 0xA9FE || (address >> 22U) == 0x191;
}

/// One part of an IPv4 host as the URL Standard's parser reads it: decimal, octal after a leading 0, hexadecimal
/// after 0x (which alone is 0). Values beyond 32 bits saturate, so the caller's range checks refuse them.
std::optional<std::uint64_t> ipv4Number(std::string_view part) noexcept
{
    if (part.empty())
    {
        return std::nullopt;
    }
    unsigned radix = 10;
    if (part.size() >= 2 && part[0] == '0' && (part[1] == 'x' || part[1] == 'X'))
    {
        radix = 16;
        part.remove_prefix(2);
    }
    else if (part.size() >= 2 && part[0] == '0')
    {
        radix = 8;
        part.remove_prefix(1);
    }
    std::uint64_t value = 0;
    for (const char c : part)
    {
        const auto digit = hexValue(c);
        if (digit >= radix)
        {
            return std::nullopt;
        }
        value = std::min<std::uint64_t>(value * radix + digit, std::uint64_t{IPV4_END} + 1);
    }
    return value;
}

/// The URL Standard's "ends in a number": the last label, ignoring one trailing dot, is all digits or a 0x number.
/// Such a host is an IPv4 address or nothing; it is never looked up as a name.
bool endsInNumber(std::string_view host) noexcept
{
    if (host.ends_with('.'))
    {
        host.remove_suffix(1);
    }
    const auto dot = host.rfind('.');
    const auto last = dot == std::string_view::npos ? host : host.substr(dot + 1);
    return !last.empty() && (std::ranges::all_of(last, isDigit) || ipv4Number(last).has_value());
}

/// The URL Standard's IPv4 parser: one to four parts, the last filling the remaining bytes ("127.1", "2130706433").
std::optional<std::uint32_t> parseIpv4(std::string_view host) noexcept
{
    if (host.ends_with('.'))
    {
        host.remove_suffix(1);
    }
    std::array<std::uint64_t, 4> parts{};
    std::size_t count = 0;
    while (true)
    {
        const auto dot = host.find('.');
        const auto number = ipv4Number(host.substr(0, dot));
        if (!number || count == parts.size())
        {
            return std::nullopt;
        }
        parts.at(count++) = *number;
        if (dot == std::string_view::npos)
        {
            break;
        }
        host.remove_prefix(dot + 1);
    }
    std::uint64_t address = parts.at(count - 1);
    if (address >= (std::uint64_t{1} << (8 * (5 - count))))
    {
        return std::nullopt;
    }
    for (std::size_t index = 0; index + 1 < count; ++index)
    {
        if (parts.at(index) > 255)
        {
            return std::nullopt;
        }
        address += parts.at(index) << (8 * (3 - index));
    }
    return static_cast<std::uint32_t>(address);
}

std::string formatIpv4(std::uint32_t address)
{
    std::string text;
    for (unsigned shift = 32; shift > 0; shift -= 8)
    {
        appendDecimal(text, (address >> (shift - 8)) & 0xFFU);
        if (shift > 8)
        {
            text += '.';
        }
    }
    return text;
}

using Ipv6 = std::array<std::uint16_t, 8>;

/// The dotted-decimal tail of an IPv6 address: exactly four parts of 0 to 255 without leading zeros.
std::optional<std::uint32_t> parseDottedDecimal(std::string_view text) noexcept
{
    std::uint32_t address = 0;
    for (int part = 0; part < 4; ++part)
    {
        const auto dot = text.find('.');
        const auto digits = text.substr(0, dot);
        if ((dot == std::string_view::npos) != (part == 3) || digits.empty() || digits.size() > 3 ||
            !std::ranges::all_of(digits, isDigit) || (digits.size() > 1 && digits[0] == '0'))
        {
            return std::nullopt;
        }
        unsigned value = 0;
        for (const char c : digits)
        {
            value = value * 10 + hexValue(c);
        }
        if (value > 255)
        {
            return std::nullopt;
        }
        address = (address << 8U) | value;
        text.remove_prefix(dot == std::string_view::npos ? text.size() : dot + 1);
    }
    return address;
}

/// RFC 4291, section 2.2: eight groups of one to four hexadecimal digits, at most one "::" for one or more zero
/// groups, and optionally the last two groups as dotted decimal.
std::optional<Ipv6> parseIpv6(std::string_view text) noexcept
{
    Ipv6 groups{};
    std::size_t count = 0;
    std::optional<std::size_t> gap;
    std::size_t index = 0;
    if (text.starts_with("::"))
    {
        gap = 0;
        index = 2;
    }
    while (index < text.size())
    {
        if (count == groups.size())
        {
            return std::nullopt;
        }
        const auto start = index;
        unsigned value = 0;
        while (index < text.size() && index - start < 4 && isHexDigit(text[index]))
        {
            value = value * 16 + hexValue(text[index]);
            ++index;
        }
        if (index < text.size() && text[index] == '.')
        {
            const auto tail = parseDottedDecimal(text.substr(start));
            if (!tail || count + 2 > groups.size())
            {
                return std::nullopt;
            }
            groups.at(count++) = static_cast<std::uint16_t>(*tail >> 16U);
            groups.at(count++) = static_cast<std::uint16_t>(*tail & 0xFFFFU);
            break;
        }
        if (index == start)
        {
            return std::nullopt;
        }
        groups.at(count++) = static_cast<std::uint16_t>(value);
        if (index == text.size())
        {
            break;
        }
        if (text[index] != ':')
        {
            return std::nullopt;
        }
        ++index;
        if (index == text.size())
        {
            return std::nullopt;
        }
        if (text[index] == ':')
        {
            if (gap)
            {
                return std::nullopt;
            }
            gap = count;
            ++index;
        }
    }
    if (!gap)
    {
        return count == groups.size() ? std::optional(groups) : std::nullopt;
    }
    if (count == groups.size())
    {
        return std::nullopt;
    }
    // Move the groups after "::" to the end; the gap is zero.
    const auto moved = count - *gap;
    std::copy_backward(
        groups.begin() + static_cast<std::ptrdiff_t>(*gap), groups.begin() + static_cast<std::ptrdiff_t>(count), groups.end());
    std::fill(groups.begin() + static_cast<std::ptrdiff_t>(*gap), groups.end() - static_cast<std::ptrdiff_t>(moved), std::uint16_t{0});
    return groups;
}

constexpr bool isIpv4Mapped(const Ipv6& groups) noexcept
{
    return groups[0] == 0 && groups[1] == 0 && groups[2] == 0 && groups[3] == 0 && groups[4] == 0 && groups[5] == 0xFFFF;
}

constexpr std::uint32_t embeddedIpv4(const Ipv6& groups) noexcept
{
    return (std::uint32_t{groups[6]} << 16U) | groups[7];
}

/// fe80::/10, fec0::/10 (site-local, deprecated but still routed by some networks), fc00::/7, the IPv4-mapped forms of
/// the private IPv4 ranges, and all of these whole ranges, whatever IPv4 address they embed: ::/96, which holds ::1,
/// the unspecified address "::" (the IPv6 spelling of 0.0.0.0) and the deprecated IPv4-compatible ::a.b.c.d (RFC
/// 4291), and NAT64's 64:ff9b::/96 (RFC 6052) and local-use 64:ff9b:1::/48 (RFC 8215), which a network's NAT64
/// gateway may forward to its own private addresses.
bool isPrivateIpv6(const Ipv6& groups) noexcept
{
    if (isIpv4Mapped(groups))
    {
        return isPrivateIpv4(embeddedIpv4(groups));
    }
    const auto zeroFrom = [&groups](std::size_t first, std::size_t end)
    {
        return std::all_of(groups.begin() + static_cast<std::ptrdiff_t>(first),
                           groups.begin() + static_cast<std::ptrdiff_t>(end),
                           [](std::uint16_t group) { return group == 0; });
    };
    const bool nat64 = groups[0] == 0x64U && groups[1] == 0xFF9BU && (groups[2] == 1 || zeroFrom(2, 6));
    return zeroFrom(0, 6) || nat64 || (groups[0] & 0xFFC0U) == 0xFE80U || (groups[0] & 0xFFC0U) == 0xFEC0U ||
           (groups[0] & 0xFE00U) == 0xFC00U;
}

/// RFC 5952: lower-case groups without leading zeros, the first longest run of two or more zero groups as "::",
/// and an IPv4-mapped address with its dotted tail.
std::string formatIpv6(const Ipv6& groups)
{
    if (isIpv4Mapped(groups))
    {
        return "::ffff:" + formatIpv4(embeddedIpv4(groups));
    }
    std::size_t gapStart = groups.size();
    std::size_t gapLength = 1;
    for (std::size_t index = 0; index < groups.size();)
    {
        auto end = index;
        while (end < groups.size() && groups.at(end) == 0)
        {
            ++end;
        }
        if (end - index > gapLength)
        {
            gapStart = index;
            gapLength = end - index;
        }
        index = end + 1;
    }
    std::string text;
    for (std::size_t index = 0; index < groups.size(); ++index)
    {
        if (index == gapStart)
        {
            text += "::";
            index += gapLength - 1;
            continue;
        }
        if (!text.empty() && text.back() != ':')
        {
            text += ':';
        }
        std::array<char, 4> digits{};
        const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), groups.at(index), 16).ptr;
        text.append(digits.data(), end);
    }
    return text;
}

constexpr bool isUnreserved(char c) noexcept
{
    return isLetter(c) || isDigit(c) || c == '-' || c == '.' || c == '_' || c == '~';
}

/// "[address]" or "[address%25zone]" (RFC 6874): the zone is kept as written and does not change the class.
Result<Host> parseBracketedHost(std::string_view host)
{
    if (!host.ends_with(']'))
    {
        return std::unexpected(RefusalReason::MalformedUrl);
    }
    auto inner = host.substr(1, host.size() - 2);
    std::string_view zone;
    if (const auto percent = inner.find('%'); percent != std::string_view::npos)
    {
        zone = inner.substr(percent);
        inner = inner.substr(0, percent);
        if (!zone.starts_with("%25") || zone.size() == 3 || !std::ranges::all_of(zone.substr(3), isUnreserved))
        {
            return std::unexpected(RefusalReason::MalformedUrl);
        }
    }
    const auto groups = parseIpv6(inner);
    if (!groups)
    {
        return std::unexpected(RefusalReason::MalformedUrl);
    }
    return Host{.text = "[" + formatIpv6(*groups) + std::string(zone) + "]",
                .addressClass = isPrivateIpv6(*groups) ? AddressClass::Private : AddressClass::Public};
}

/// localhost, *.localhost and *.local, each also with a trailing dot.
bool isPrivateName(std::string_view name) noexcept
{
    if (name.ends_with('.'))
    {
        name.remove_suffix(1);
    }
    return name == "localhost" || name.ends_with(".localhost") || name.ends_with(".local");
}

/// A DNS name: labels of letters, digits, '-' and '_' separated by dots, with at most one trailing dot. As in
/// QUrl's strict mode, no label starts or ends with '-'.
bool isHostName(std::string_view name) noexcept
{
    if (name.ends_with('.'))
    {
        name.remove_suffix(1);
    }
    if (name.empty() || name.size() > limits::MAX_HOST_BYTES)
    {
        return false;
    }
    while (true)
    {
        const auto dot = name.find('.');
        const auto label = name.substr(0, dot);
        if (label.empty() || label.size() > limits::MAX_HOST_LABEL_BYTES || label.starts_with('-') || label.ends_with('-') ||
            !std::ranges::all_of(label, [](char c) { return isLetter(c) || isDigit(c) || c == '-' || c == '_'; }))
        {
            return false;
        }
        if (dot == std::string_view::npos)
        {
            return true;
        }
        name.remove_prefix(dot + 1);
    }
}

/// The host of an http(s) authority, without user information and port.
Result<Host> parseHost(std::string_view host)
{
    if (host.empty())
    {
        return std::unexpected(RefusalReason::MalformedUrl);
    }
    if (std::ranges::any_of(host, [](char c) { return static_cast<unsigned char>(c) >= 0x80; }))
    {
        return std::unexpected(RefusalReason::HostNotAscii);
    }
    if (host.starts_with('['))
    {
        return parseBracketedHost(host);
    }
    auto lower = asciiLower(host);
    if (endsInNumber(lower))
    {
        const auto address = parseIpv4(lower);
        if (!address)
        {
            return std::unexpected(RefusalReason::MalformedUrl);
        }
        return Host{.text = formatIpv4(*address), .addressClass = isPrivateIpv4(*address) ? AddressClass::Private : AddressClass::Public};
    }
    if (!isHostName(lower))
    {
        return std::unexpected(RefusalReason::MalformedUrl);
    }
    const auto addressClass = isPrivateName(lower) ? AddressClass::Private : AddressClass::Public;
    return Host{.text = std::move(lower), .addressClass = addressClass};
}

// http(s) URLs.

struct WebUrl
{
    WebScheme scheme = WebScheme::Https;
    Host host;
    std::uint16_t port = 0; ///< 0: the scheme's default.
    std::string rest;       ///< Path and query, starting with '/', percent-encoded.
};

constexpr std::uint16_t defaultPort(WebScheme scheme) noexcept
{
    switch (scheme)
    {
    case WebScheme::Https:
        return HTTPS_PORT;
    case WebScheme::Http:
        return HTTP_PORT;
    }
    return 0;
}

/// The scheme, host and port, without a '/' after them.
std::string webOrigin(WebScheme scheme, const WebUrl& url)
{
    std::string text = scheme == WebScheme::Https ? "https://" : "http://";
    text += url.host.text;
    if (url.port != 0 && url.port != defaultPort(scheme))
    {
        text += ':';
        appendDecimal(text, url.port);
    }
    return text;
}

std::string webText(WebScheme scheme, const WebUrl& url)
{
    return webOrigin(scheme, url) + url.rest;
}

/// An explicit port: one to five digits, 1 to 65535. Empty text is no port.
Result<std::uint16_t> parsePort(std::string_view text) noexcept
{
    if (text.empty())
    {
        return std::uint16_t{0};
    }
    if (text.size() > 5 || !std::ranges::all_of(text, isDigit))
    {
        return std::unexpected(RefusalReason::MalformedUrl);
    }
    unsigned value = 0;
    for (const char c : text)
    {
        value = value * 10 + hexValue(c);
    }
    if (value == 0 || value > 0xFFFF)
    {
        return std::unexpected(RefusalReason::MalformedUrl);
    }
    return static_cast<std::uint16_t>(value);
}

/// A character a path or query may hold as it is (RFC 3986 pchar, '/' and '?').
constexpr bool isUrlCharacter(char c) noexcept
{
    return isUnreserved(c) || std::string_view("!$&'()*+,;=:@/?").contains(c);
}

/// The path and query in wire form: valid escapes are kept as written, every other byte a URL may not hold
/// (space, quotes, brackets, non-ASCII text) is percent-encoded, and an empty path becomes "/".
Result<std::string> encodePathAndQuery(std::string_view tail)
{
    std::string out;
    out.reserve(tail.size() + 1);
    if (!tail.starts_with('/'))
    {
        out += '/';
    }
    for (std::size_t index = 0; index < tail.size(); ++index)
    {
        const char c = tail[index];
        if (c == '%')
        {
            if (tail.size() - index < 3 || !isHexDigit(tail[index + 1]) || !isHexDigit(tail[index + 2]))
            {
                return std::unexpected(RefusalReason::MalformedUrl);
            }
            out += c;
        }
        else if (isUrlCharacter(c))
        {
            out += c;
        }
        else
        {
            const auto byte = static_cast<unsigned char>(c);
            out += '%';
            out += UPPER_HEX[byte >> 4U];
            out += UPPER_HEX[byte & 0x0FU];
        }
    }
    return out;
}

/// Parses "http(s)://host[:port][/path][?query][#fragment]" strictly. `text` is forward-slashed and starts
/// with the scheme, in any case.
Result<WebUrl> parseWeb(std::string_view text)
{
    const auto colon = text.find(':');
    const auto scheme = colon == 5 ? WebScheme::Https : WebScheme::Http;
    auto rest = text.substr(colon + 1);
    if (!rest.starts_with("//"))
    {
        return std::unexpected(RefusalReason::MalformedUrl);
    }
    rest.remove_prefix(2);
    rest = rest.substr(0, rest.find('#'));
    const auto authorityEnd = rest.find_first_of("/?");
    const auto authority = rest.substr(0, authorityEnd);
    if (authority.contains('@'))
    {
        return std::unexpected(RefusalReason::UserInformation);
    }
    auto hostText = authority;
    std::string_view portText;
    if (authority.starts_with('['))
    {
        const auto close = authority.find(']');
        if (close == std::string_view::npos)
        {
            return std::unexpected(RefusalReason::MalformedUrl);
        }
        hostText = authority.substr(0, close + 1);
        const auto after = authority.substr(close + 1);
        if (!after.empty() && !after.starts_with(':'))
        {
            return std::unexpected(RefusalReason::MalformedUrl);
        }
        portText = after.empty() ? after : after.substr(1);
    }
    else if (const auto portColon = authority.rfind(':'); portColon != std::string_view::npos)
    {
        hostText = authority.substr(0, portColon);
        portText = authority.substr(portColon + 1);
    }
    auto host = parseHost(hostText);
    if (!host)
    {
        return std::unexpected(host.error());
    }
    const auto port = parsePort(portText);
    if (!port)
    {
        return std::unexpected(port.error());
    }
    auto tail = encodePathAndQuery(authorityEnd == std::string_view::npos ? std::string_view{} : rest.substr(authorityEnd));
    if (!tail)
    {
        return std::unexpected(tail.error());
    }
    return WebUrl{.scheme = scheme,
                  .host = std::move(*host),
                  .port = *port == defaultPort(scheme) ? std::uint16_t{0} : *port,
                  .rest = std::move(*tail)};
}

// Paths.

/// The UTF-8 forms of the characters that QChar::isSpace() counts, which QString::trimmed() removes: the archive
/// reader trims both ends of a member's name with it before it compares the name with a device's.
constexpr std::array<std::string_view, 25> SPACES{" ",
                                                  "\t",
                                                  "\n",
                                                  "\v",
                                                  "\f",
                                                  "\r",
                                                  "\xC2\x85",
                                                  "\xC2\xA0",
                                                  "\xE1\x9A\x80",
                                                  "\xE2\x80\x80",
                                                  "\xE2\x80\x81",
                                                  "\xE2\x80\x82",
                                                  "\xE2\x80\x83",
                                                  "\xE2\x80\x84",
                                                  "\xE2\x80\x85",
                                                  "\xE2\x80\x86",
                                                  "\xE2\x80\x87",
                                                  "\xE2\x80\x88",
                                                  "\xE2\x80\x89",
                                                  "\xE2\x80\x8A",
                                                  "\xE2\x80\xA8",
                                                  "\xE2\x80\xA9",
                                                  "\xE2\x80\xAF",
                                                  "\xE2\x81\x9F",
                                                  "\xE3\x80\x80"};

/// Without the spaces at either end, as QString::trimmed() takes them.
std::string_view trimmedSpaces(std::string_view text) noexcept
{
    for (bool trimmed = true; trimmed;)
    {
        trimmed = false;
        for (const auto space : SPACES)
        {
            if (text.starts_with(space))
            {
                text.remove_prefix(space.size());
                trimmed = true;
            }
            if (text.ends_with(space))
            {
                text.remove_suffix(space.size());
                trimmed = true;
            }
        }
    }
    return text;
}

/// CON, PRN, AUX, NUL, CONIN$, CONOUT$, COM0 to COM9 and LPT0 to LPT9 (also with the superscript digits 1 to 3),
/// in any case, followed by spaces and by an extension or stream: `NUL`, `nul.txt`, `COM1 .log`. The list is the
/// workspace's archive rule (src/tracker_archive.cpp). Windows reads ` NUL` as a file, so spaces before a name do
/// not make it a device's.
bool isReservedDeviceName(std::string_view segment)
{
    segment = segment.substr(0, segment.find_first_of(".:"));
    while (segment.ends_with(' '))
    {
        segment.remove_suffix(1);
    }
    const auto name = asciiLower(segment);
    if (name == "con" || name == "prn" || name == "aux" || name == "nul" || name == "conin$" || name == "conout$")
    {
        return true;
    }
    if (!name.starts_with("com") && !name.starts_with("lpt"))
    {
        return false;
    }
    const auto number = std::string_view(name).substr(3);
    // U+00B9, U+00B2 and U+00B3 in UTF-8.
    return (number.size() == 1 && isDigit(number[0])) || number == "\xC2\xB9" || number == "\xC2\xB2" || number == "\xC2\xB3";
}

constexpr bool hasDrivePrefix(std::string_view path) noexcept
{
    return path.size() >= 2 && isLetter(path[0]) && path[1] == ':';
}

/// Any segment of the path, the one after a drive prefix included ("C:NUL").
bool hasReservedDeviceName(std::string_view path)
{
    if (hasDrivePrefix(path))
    {
        path.remove_prefix(2);
    }
    while (true)
    {
        const auto slash = path.find('/');
        if (isReservedDeviceName(path.substr(0, slash)))
        {
            return true;
        }
        if (slash == std::string_view::npos)
        {
            return false;
        }
        path.remove_prefix(slash + 1);
    }
}

/// A path that starts with two or more slashes and whose first segment is "." or "?": the Win32 device and
/// verbatim namespaces ("\\.\PhysicalDrive0", "\\?\GLOBALROOT\...").
bool isDeviceNamespace(std::string_view path) noexcept
{
    if (!path.starts_with("//"))
    {
        return false;
    }
    path.remove_prefix(std::min(path.find_first_not_of('/'), path.size()));
    const auto segment = path.substr(0, path.find('/'));
    return segment == "." || segment == "?";
}

/// A path or share in canonical form.
struct LocalTarget
{
    std::string text;
    bool share = false;    ///< "//server/share/...".
    bool relative = false; ///< A path that is not absolute ("dir/x", "C:x"): it has no origin of its own.
};

/// What a target is once it is in canonical form.
using Classified = std::variant<WebUrl, LocalTarget>;

/// Removes one `\\?\` or `\\?\UNC\` prefix from a forward-slashed path.
std::string withoutVerbatimPrefix(std::string path)
{
    if (path.starts_with("//?/"))
    {
        const auto rest = std::string_view(path).substr(4);
        if (rest.size() >= 4 && asciiLower(rest.substr(0, 4)) == "unc/")
        {
            return "//" + std::string(rest.substr(4));
        }
        if (hasDrivePrefix(rest) && (rest.size() == 2 || rest[2] == '/'))
        {
            return std::string(rest);
        }
    }
    return path;
}

/// The rules for a path in canonical form, which is a whole target or the archive part of one: refuses device
/// names and stream names, and lets L1's `classifyPath` name the rest. The path is not changed.
Result<LocalTarget> checkLocal(std::string path)
{
    if (isDeviceNamespace(path) || path.starts_with(NT_OBJECT_PREFIX) || hasReservedDeviceName(path))
    {
        return std::unexpected(RefusalReason::DevicePath);
    }
    for (std::size_t index = 0; index < path.size(); ++index)
    {
        if (path[index] == ':' && (index != 1 || !hasDrivePrefix(path)))
        {
            return std::unexpected(RefusalReason::ColonInPath);
        }
    }
    switch (classifyPath(path))
    {
    case PathKind::Empty:
        return std::unexpected(RefusalReason::EmptyTarget);
    case PathKind::Relative:
    case PathKind::ComPadreQuery:
        return LocalTarget{.text = std::move(path), .share = false, .relative = true};
    case PathKind::LocalAbsolute:
    {
        // "C:x" and "C:" are relative to the current directory of drive C.
        const bool driveRelative = hasDrivePrefix(path) && (path.size() == 2 || path[2] != '/');
        return LocalTarget{.text = std::move(path), .share = false, .relative = driveRelative};
    }
    case PathKind::NetworkShare:
        return LocalTarget{.text = std::move(path), .share = true, .relative = false};
    case PathKind::Web:
    case PathKind::FileUrl:
    case PathKind::ArchiveUrl:
    case PathKind::OtherScheme:
        break; // A scheme needs a ':' outside a drive prefix, which was refused above.
    }
    return std::unexpected(RefusalReason::ColonInPath);
}

Result<std::string> percentDecoded(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (std::size_t index = 0; index < text.size(); ++index)
    {
        if (text[index] != '%')
        {
            out += text[index];
            continue;
        }
        if (text.size() - index < 3 || !isHexDigit(text[index + 1]) || !isHexDigit(text[index + 2]))
        {
            return std::unexpected(RefusalReason::MalformedUrl);
        }
        out += static_cast<char>(hexValue(text[index + 1]) * 16 + hexValue(text[index + 2]));
        index += 2;
    }
    return out;
}

/// The path a `file:` URL names, decoded once: "file:///C:/a%20b" is "C:/a b", "file://host/x" and
/// "file:////host/x" are the share "//host/x". `text` is forward-slashed and starts with "file:" in any case.
Result<std::string> fileUrlPath(std::string_view text)
{
    auto rest = text.substr(5);
    rest = rest.substr(0, rest.find('#'));
    if (rest.contains('?'))
    {
        return std::unexpected(RefusalReason::MalformedUrl);
    }
    std::string_view authority;
    if (rest.starts_with("//"))
    {
        rest.remove_prefix(2);
        const auto slash = rest.find('/');
        authority = rest.substr(0, slash);
        rest = slash == std::string_view::npos ? std::string_view{} : rest.substr(slash);
        if (authority.contains('@'))
        {
            return std::unexpected(RefusalReason::UserInformation);
        }
        if (authority.contains('%'))
        {
            return std::unexpected(RefusalReason::MalformedUrl);
        }
    }
    auto decoded = percentDecoded(rest);
    if (!decoded)
    {
        return std::unexpected(decoded.error());
    }
    if (!isCleanText(*decoded))
    {
        return std::unexpected(RefusalReason::InvalidText);
    }
    auto path = forwardSlash(*decoded);
    if (!authority.empty())
    {
        return "//" + std::string(authority) + path;
    }
    // "/C:/dir" names the drive path "C:/dir", as QUrl::toLocalFile and L1's nonUriPath read it.
    if (path.size() >= 3 && path[0] == '/' && isLetter(path[1]) && path[2] == ':' && (path.size() == 3 || path[3] == '/'))
    {
        path.erase(0, 1);
    }
    return path;
}

/// The canonical form and class of a whole target or of a base path, or why there is none.
Result<Classified> classify(std::string_view resolved)
{
    if (!isCleanText(resolved))
    {
        return std::unexpected(RefusalReason::InvalidText);
    }
    auto text = forwardSlash(resolved);
    auto kind = classifyPath(text);
    if (kind == PathKind::ArchiveUrl)
    {
        // One "jar:" names an archive by the URL or path behind it; a second one is not a form Tracker writes.
        text.erase(0, 4);
        kind = classifyPath(text);
        if (kind == PathKind::ArchiveUrl)
        {
            return std::unexpected(RefusalReason::UnsupportedScheme);
        }
    }
    switch (kind)
    {
    case PathKind::Empty:
        return std::unexpected(RefusalReason::EmptyTarget);
    case PathKind::OtherScheme:
    case PathKind::ArchiveUrl:
        return std::unexpected(RefusalReason::UnsupportedScheme);
    case PathKind::Web:
    {
        auto url = parseWeb(text);
        if (!url)
        {
            return std::unexpected(url.error());
        }
        return std::move(*url);
    }
    case PathKind::FileUrl:
    {
        auto path = fileUrlPath(text);
        if (!path)
        {
            return std::unexpected(path.error());
        }
        text = std::move(*path);
        break;
    }
    case PathKind::Relative:
    case PathKind::LocalAbsolute:
    case PathKind::NetworkShare:
    case PathKind::ComPadreQuery:
        break;
    }
    return checkLocal(withoutVerbatimPrefix(std::move(text)));
}

/// Where a target lives: the scheme, host and port of a URL, the server of a share, the root of a drive or its
/// current directory, "/", or nothing for any other path that is not absolute. It comes from the canonical form, so
/// "C:/lib", "file:/C:/lib" and "\\?\C:\lib" live in the same place.
std::string placeOf(const Classified& target)
{
    if (const auto* url = std::get_if<WebUrl>(&target))
    {
        return webOrigin(url->scheme, *url);
    }
    const auto& local = std::get<LocalTarget>(target);
    const std::string_view path = local.text;
    if (local.share)
    {
        const auto server = path.substr(std::min(path.find_first_not_of('/'), path.size()));
        return "//" + asciiLower(server.substr(0, server.find('/')));
    }
    const std::string root = local.relative ? "" : "/";
    return hasDrivePrefix(path) ? asciiLower(path.substr(0, 2)) + root : root;
}

// Archive members.

/// Whether the last segment can be the name of a file: it is not empty, and not only dots and spaces, which a file
/// system can read as a directory.
bool endsInName(std::string_view path) noexcept
{
    return path.substr(path.rfind('/') + 1).find_first_not_of(". ") != std::string_view::npos;
}

/// The part of a path below its drive, or below the server and share of a share. A file has a name there.
std::string_view belowRoot(const LocalTarget& target) noexcept
{
    std::string_view path = target.text;
    if (hasDrivePrefix(path))
    {
        path.remove_prefix(2);
    }
    for (int part = 0; target.share && part < 2; ++part)
    {
        path.remove_prefix(std::min(path.find_first_not_of('/'), path.size()));
        path.remove_prefix(std::min(path.find('/'), path.size()));
    }
    return path;
}

/// Whether a segment of a member's name is a device's for the archive reader (`safeMember` in
/// src/tracker_archive.cpp): the part before its first '.', trimmed at both ends as QString::trimmed() trims it. So
/// ` NUL.trk` is refused here, as the reader refuses it, while a file of that name on disk is an ordinary file.
bool hasReservedMemberName(std::string_view member)
{
    while (true)
    {
        const auto slash = member.find('/');
        const auto segment = member.substr(0, slash);
        if (isReservedDeviceName(trimmedSpaces(segment.substr(0, segment.find('.')))))
        {
            return true;
        }
        if (slash == std::string_view::npos)
        {
            return false;
        }
        member.remove_prefix(slash + 1);
    }
}

/// Why a decoded name cannot select a member, or nothing: the archive reader's rules for safe member names
/// (docs/native-format.md) without their length limit, and no second "!/".
std::optional<RefusalReason> memberProblem(std::string_view member)
{
    if (hasReservedMemberName(member))
    {
        return RefusalReason::DevicePath;
    }
    if (member.contains(':'))
    {
        return RefusalReason::ColonInPath;
    }
    // U+FFFD is the replacement character.
    if (member.contains("!/") || member.find_first_of("\\*?\"<>|") != std::string_view::npos || member.contains("\xEF\xBF\xBD"))
    {
        return RefusalReason::ArchiveMember;
    }
    while (true)
    {
        const auto slash = member.find('/');
        const auto segment = member.substr(0, slash);
        if (segment.empty() || segment.ends_with('.') || segment.ends_with(' '))
        {
            return RefusalReason::ArchiveMember;
        }
        if (slash == std::string_view::npos)
        {
            return std::nullopt;
        }
        member.remove_prefix(slash + 1);
    }
}

/// The text in which a "!/" can end the name of an archive. (The origin of a URL cannot hold one.)
const std::string& splitText(const Classified& target)
{
    const auto* url = std::get_if<WebUrl>(&target);
    return url != nullptr ? url->rest : std::get<LocalTarget>(target).text;
}

/// Why the archive part of a whole target cannot be opened or fetched, or nothing. The archive part of a path gets
/// every check that a target of its own gets. It starts as the whole does, so once it has a name below its root, it
/// has all of the whole's root: it is the same kind of target in the same place, and gets the same decision.
std::optional<RefusalReason> archiveProblem(const Classified& target, std::string_view archive)
{
    if (std::holds_alternative<WebUrl>(target))
    {
        return endsInName(archive) ? std::nullopt : std::optional(RefusalReason::ArchiveMember);
    }
    const auto part = checkLocal(std::string(archive));
    if (!part)
    {
        return part.error();
    }
    return endsInName(belowRoot(*part)) ? std::nullopt : std::optional(RefusalReason::ArchiveMember);
}

/// The checked parts of a whole target, or why one of them is refused. For a URL, `Parts::archive` is its path and
/// query; the origin goes before it when the scheme is decided.
Result<Parts> checkedParts(const Classified& target)
{
    const auto split = splitArchiveMember(splitText(target));
    if (!split)
    {
        return Parts{};
    }
    Parts parts{.archive = std::string(split->archive), .member = std::string(split->member)};
    if (std::holds_alternative<WebUrl>(target))
    {
        auto member = percentDecoded(parts.member);
        if (!member)
        {
            return std::unexpected(member.error());
        }
        if (!isCleanText(*member))
        {
            return std::unexpected(RefusalReason::InvalidText);
        }
        parts.member = std::move(*member);
    }
    const auto archive = archiveProblem(target, parts.archive);
    const auto member = memberProblem(parts.member);
    if (archive && (!member || *archive < *member))
    {
        return std::unexpected(*archive);
    }
    if (member)
    {
        return std::unexpected(*member);
    }
    return parts;
}

/// A whole target in canonical form and its checked parts: what does not depend on who names it.
struct CanonicalTarget
{
    Classified whole;
    Parts parts;
};

Result<CanonicalTarget> canonicalTarget(std::string_view text)
{
    auto whole = classify(text);
    if (!whole)
    {
        return std::unexpected(whole.error());
    }
    // Percent-encoding lengthens a URL, and so can its https: upgrade. Whichever is used must still be within the
    // bound, so that it can be decided again when it is recorded, restored or redirected.
    const auto* url = std::get_if<WebUrl>(&*whole);
    if (url != nullptr &&
        std::max(webText(WebScheme::Https, *url).size(), webText(WebScheme::Http, *url).size()) > limits::MAX_TARGET_BYTES)
    {
        return std::unexpected(RefusalReason::TooLong);
    }
    auto parts = checkedParts(*whole);
    if (!parts)
    {
        return std::unexpected(parts.error());
    }
    return CanonicalTarget{.whole = std::move(*whole), .parts = std::move(*parts)};
}

// References.

/// A reference as one text.
struct JoinedReference
{
    std::string text;
    bool joined = false;        ///< It was joined to its base; otherwise it is complete or L1 took it for absolute.
    bool changedOrigin = false; ///< What L1 says of a joined reference; only chooses the reason of a refusal.
};

JoinedReference joinReference(const TargetReference& reference)
{
    // Text without a base is not resolved: L1's rule would remove one leading "./", so that a canonical form would
    // not be its own canonical form.
    if (reference.base().empty())
    {
        return {.text = reference.text()};
    }
    switch (reference.join())
    {
    case TargetReference::Join::Complete:
        return {.text = reference.text()};
    case TargetReference::Join::Append:
        return {.text = reference.base() + reference.text(), .joined = true};
    case TargetReference::Join::Resolve:
        break;
    }
    auto resolution = resolvePathChecked(reference.text(), reference.base());
    // As in resolvedPath, a reference that starts with a separator or holds ":/" is absolute, and any other is
    // joined. The written reference decides this, not the result.
    const auto written = forwardSlash(reference.text());
    const bool joined = !written.starts_with('/') && !written.contains(":/");
    return {.text = std::move(resolution.path), .joined = joined, .changedOrigin = resolution.changedOrigin};
}

/// Whether a target lives where `base`, read as a directory, does, and in the same archive when the base is inside
/// one. A base that cannot be read has no place.
bool staysWithBase(const CanonicalTarget& target, std::string_view base)
{
    auto directory = forwardSlash(base);
    if (!directory.ends_with('/'))
    {
        directory += '/';
    }
    const auto from = classify(directory);
    if (!from || placeOf(*from) != placeOf(target.whole))
    {
        return false;
    }
    const auto inside = splitArchiveMember(splitText(*from));
    return !inside || inside->archive == target.parts.archive;
}

// The table.

Decision refuse(RefusalReason reason)
{
    return Refused{.reason = reason};
}

Decision confirm(ConfirmReason reason, ConfirmDefault defaultChoice, CheckedTarget target)
{
    return ConfirmationNeeded{.reason = reason, .defaultChoice = defaultChoice, .target = TargetFactory::pending(std::move(target))};
}

/// Row "Local relative or absolute path". (A path that left its origin was refused before this is asked.)
Decision decideLocalPath(const Origin& origin, CheckedTarget target, Purpose purpose)
{
    switch (origin.kind())
    {
    case OriginKind::User:
    case OriginKind::LocalDocument:
        return Allowed{.target = std::move(target)};
    case OriginKind::RemoteDocument:
        switch (purpose)
        {
        case Purpose::Browse:
            return refuse(RefusalReason::LocalTargetNotBrowsed);
        case Purpose::Open:
            return confirm(ConfirmReason::LocalPathFromRemoteDocument, ConfirmDefault::Unspecified, std::move(target));
        }
        break;
    case OriginKind::Redirect:
        break;
    }
    return refuse(RefusalReason::RedirectNotWeb);
}

/// Row "UNC share, file://host/...".
Decision decideShare(const Origin& origin, CheckedTarget target, Purpose purpose)
{
    switch (origin.kind())
    {
    case OriginKind::User:
        return Allowed{.target = std::move(target)};
    case OriginKind::LocalDocument:
    case OriginKind::RemoteDocument:
        switch (purpose)
        {
        case Purpose::Browse:
            return refuse(RefusalReason::ShareNotBrowsed);
        case Purpose::Open:
            return origin.kind() == OriginKind::LocalDocument
                       ? confirm(ConfirmReason::ShareFromLocalDocument, ConfirmDefault::Unspecified, std::move(target))
                       : confirm(ConfirmReason::ShareFromRemoteDocument, ConfirmDefault::Cancel, std::move(target));
        }
        break;
    case OriginKind::Redirect:
        break;
    }
    return refuse(RefusalReason::RedirectNotWeb);
}

struct WebRequest
{
    const Origin& origin;
    const WebUrl& url;
    const Parts& parts;
    Purpose purpose;
    const Consents& consents;

    [[nodiscard]] Decision allow(WebScheme scheme, PlainHttpFallback fallback) const
    {
        const auto redirects = origin.kind() == OriginKind::Redirect ? origin.redirectsFollowed() + 1 : 0U;
        TargetFactory::Web web{.scheme = scheme,
                               .host = url.host.text,
                               .port = url.port != 0 ? url.port : defaultPort(scheme),
                               .hostClass = url.host.addressClass,
                               .redirects = redirects};
        auto checked = parts;
        if (!checked.archive.empty())
        {
            checked.archive.insert(0, webOrigin(scheme, url));
        }
        return Allowed{
            .target = TargetFactory::webTarget(webText(scheme, url), std::move(checked), std::move(web), purpose),
            .plainHttp = fallback,
        };
    }

    [[nodiscard]] Decision asWritten() const
    {
        return allow(url.scheme, PlainHttpFallback::NotApplicable);
    }

    /// Plain http: named by content that came over https:.
    [[nodiscard]] bool downgrades() const
    {
        return url.scheme == WebScheme::Http && origin.scheme() == WebScheme::Https;
    }
};

/// Row "Private host".
Decision decidePrivateHost(const WebRequest& request)
{
    const auto& host = request.url.host.text;
    switch (request.origin.kind())
    {
    case OriginKind::User:
        return request.asWritten();
    case OriginKind::LocalDocument:
        if (!request.consents.has(ConsentKind::PrivateHost, host))
        {
            return ConsentNeeded{.kind = ConsentKind::PrivateHost, .host = host};
        }
        return request.asWritten();
    case OriginKind::RemoteDocument:
    case OriginKind::Redirect:
        break;
    }
    // Only content that itself came from a private address, and then only its own host.
    if (request.origin.fetchedFrom() != AddressClass::Private || request.origin.host() != host)
    {
        return refuse(RefusalReason::PrivateHost);
    }
    return request.downgrades() ? refuse(RefusalReason::InsecureDowngrade) : request.asWritten();
}

/// Row "http:, public host".
Decision decidePlainHttp(const WebRequest& request)
{
    const bool consented = request.consents.has(ConsentKind::PlainHttp, request.url.host.text);
    switch (request.origin.kind())
    {
    case OriginKind::User:
    case OriginKind::LocalDocument:
        break;
    case OriginKind::RemoteDocument:
        if (request.downgrades())
        {
            return request.allow(WebScheme::Https, PlainHttpFallback::Never);
        }
        break;
    case OriginKind::Redirect:
        if (request.downgrades())
        {
            return refuse(RefusalReason::InsecureDowngrade);
        }
        return consented ? request.asWritten() : refuse(RefusalReason::RedirectWithoutConsent);
    }
    return consented ? request.asWritten() : request.allow(WebScheme::Https, PlainHttpFallback::AfterConsent);
}

Decision decideWeb(const WebRequest& request)
{
    switch (request.url.host.addressClass)
    {
    case AddressClass::Private:
        return decidePrivateHost(request);
    case AddressClass::Public:
        break;
    }
    switch (request.url.scheme)
    {
    case WebScheme::Https:
        return request.asWritten(); // Row "https:, public host".
    case WebScheme::Http:
        break;
    }
    return decidePlainHttp(request);
}

bool fromTheWeb(const Origin& origin) noexcept
{
    switch (origin.kind())
    {
    case OriginKind::User:
    case OriginKind::LocalDocument:
        return false;
    case OriginKind::RemoteDocument:
    case OriginKind::Redirect:
        break;
    }
    return true;
}

} // namespace

bool isWindowsDeviceName(std::string_view name)
{
    return isReservedDeviceName(name);
}

Origin Origin::user()
{
    Origin origin;
    origin.m_Kind = OriginKind::User;
    return origin;
}

Origin Origin::localDocument()
{
    Origin origin;
    origin.m_Kind = OriginKind::LocalDocument;
    return origin;
}

Origin Origin::unrecordedRemoteDocument()
{
    Origin origin;
    origin.m_Kind = OriginKind::RemoteDocument;
    origin.m_Scheme = WebScheme::Https;
    origin.m_FetchedFrom = AddressClass::Public;
    return origin;
}

Origin Origin::remoteDocument(const CheckedTarget& fetched, AddressClass fetchedFrom)
{
    auto origin = unrecordedRemoteDocument();
    if (fetched.kind() == TargetKind::Web)
    {
        origin.m_Scheme = fetched.scheme();
        origin.m_Host = fetched.host();
        origin.m_FetchedFrom = fetchedFrom;
    }
    return origin;
}

Origin Origin::recordedRemoteDocument(std::string_view documentUrl, AddressClass fetchedFrom)
{
    auto origin = unrecordedRemoteDocument();
    if (documentUrl.size() > limits::MAX_TARGET_BYTES)
    {
        return origin;
    }
    const auto target = canonicalTarget(documentUrl);
    if (const auto* url = target ? std::get_if<WebUrl>(&target->whole) : nullptr)
    {
        origin.m_Scheme = url->scheme;
        origin.m_Host = url->host.text;
        origin.m_FetchedFrom = fetchedFrom;
    }
    return origin;
}

Origin Origin::redirect(const CheckedTarget& redirecting, AddressClass fetchedFrom)
{
    auto origin = remoteDocument(redirecting, fetchedFrom);
    origin.m_Kind = OriginKind::Redirect;
    origin.m_Redirects = redirecting.redirectsFollowed();
    return origin;
}

void Consents::grant(ConsentKind kind, std::string_view host)
{
    if (!has(kind, host))
    {
        m_Granted.emplace_back(kind, std::string(host));
    }
}

void Consents::revoke(ConsentKind kind, std::string_view host)
{
    std::erase_if(m_Granted, [&](const auto& granted) { return granted.first == kind && granted.second == host; });
}

bool Consents::has(ConsentKind kind, std::string_view host) const
{
    return std::ranges::any_of(m_Granted, [&](const auto& granted) { return granted.first == kind && granted.second == host; });
}

TargetReference::TargetReference(std::string text, std::string base, Join join)
    : m_Text(std::move(text)), m_Base(std::move(base)), m_Join(join)
{}

TargetReference TargetReference::userString(std::string text)
{
    return {std::move(text), {}, Join::Complete};
}

TargetReference TargetReference::redirectLocation(std::string text)
{
    return {std::move(text), {}, Join::Complete};
}

TargetReference TargetReference::checkedText(std::string text)
{
    return {std::move(text), {}, Join::Complete};
}

TargetReference TargetReference::inDocument(std::string text, std::string base)
{
    return {std::move(text), std::move(base), Join::Resolve};
}

std::optional<TargetReference> TargetReference::targetOf(std::span<const Resource* const> lineage, std::string_view documentPath)
{
    const auto& resource = *lineage.back();
    if (resource.target.empty())
    {
        return std::nullopt;
    }
    return TargetReference(
        resource.target, browserBasePath(lineage, documentPath), isPopulatedCollection(resource) ? Join::Append : Join::Resolve);
}

std::optional<TargetReference> TargetReference::htmlPathOf(std::span<const Resource* const> lineage, std::string_view documentPath)
{
    const auto& resource = *lineage.back();
    if (javaTrimmed(resource.htmlPath).empty())
    {
        return std::nullopt;
    }
    return inDocument(resource.htmlPath, browserBasePath(lineage, documentPath));
}

Decision decideAccess(const Origin& origin, const TargetReference& reference, Purpose purpose, const Consents& consents)
{
    if (origin.kind() == OriginKind::Redirect && origin.redirectsFollowed() >= limits::MAX_REDIRECTS)
    {
        return refuse(RefusalReason::TooManyRedirects);
    }
    if (reference.text().size() > limits::MAX_TARGET_BYTES || reference.base().size() > limits::MAX_TARGET_BYTES)
    {
        return refuse(RefusalReason::TooLong);
    }
    // L1 resolves an empty reference to its base, which nobody named.
    if (reference.text().empty())
    {
        return refuse(RefusalReason::EmptyTarget);
    }
    const auto joined = joinReference(reference);
    if (joined.text.size() > limits::MAX_TARGET_BYTES)
    {
        return refuse(RefusalReason::TooLong);
    }
    auto target = canonicalTarget(joined.text);
    if (!target)
    {
        // A joined reference without its base's host has left its origin.
        const bool lostHost = joined.joined && joined.changedOrigin && target.error() == RefusalReason::MalformedUrl;
        return refuse(lostHost ? RefusalReason::LeftOrigin : target.error());
    }
    // A path that is not absolute has no origin of its own, so content from the web cannot name one. A document
    // from the web always has a base, so a reference without one has lost it.
    auto* local = std::get_if<LocalTarget>(&target->whole);
    const bool relative = local != nullptr && local->relative;
    const bool lostBase = reference.join() != TargetReference::Join::Complete && reference.base().empty();
    if (fromTheWeb(origin) && (relative || lostBase))
    {
        return refuse(RefusalReason::LeftOrigin);
    }
    // The second condition is for a target that is not absolute although L1 took its reference for absolute.
    if (!reference.base().empty() && (joined.joined || relative) && !staysWithBase(*target, reference.base()))
    {
        return refuse(RefusalReason::LeftOrigin);
    }
    if (local == nullptr)
    {
        return decideWeb(
            {.origin = origin, .url = std::get<WebUrl>(target->whole), .parts = target->parts, .purpose = purpose, .consents = consents});
    }
    const auto kind = local->share ? TargetKind::NetworkShare : TargetKind::LocalPath;
    auto checked = TargetFactory::target(std::move(local->text), std::move(target->parts), kind, purpose);
    return kind == TargetKind::NetworkShare ? decideShare(origin, std::move(checked), purpose)
                                            : decideLocalPath(origin, std::move(checked), purpose);
}

std::optional<AddressClass> addressClass(std::string_view address)
{
    if (address.contains(':'))
    {
        // An IPv6 address, as Qt writes one: without brackets, its zone after a plain '%'.
        const auto groups = parseIpv6(address.substr(0, address.find('%')));
        if (!groups)
        {
            return std::nullopt;
        }
        return isPrivateIpv6(*groups) ? AddressClass::Private : AddressClass::Public;
    }
    if (address.empty() || !std::ranges::all_of(address, [](char c) { return (c >= '0' && c <= '9') || c == '.'; }))
    {
        return std::nullopt;
    }
    const auto ipv4 = parseIpv4(address);
    if (!ipv4)
    {
        return std::nullopt;
    }
    return isPrivateIpv4(*ipv4) ? AddressClass::Private : AddressClass::Public;
}

Decision decideResolvedAddress(const Origin& origin, const CheckedTarget& target, AddressClass resolved, const Consents& consents)
{
    if (target.kind() != TargetKind::Web)
    {
        return refuse(RefusalReason::UnsupportedScheme);
    }
    // A public address, or a host that is private as it is spelled and was decided as one.
    if (resolved == AddressClass::Public || target.literalHostClass() == AddressClass::Private)
    {
        return Allowed{.target = target};
    }
    // Row "Private host", for a name that is public as spelled.
    const auto& host = target.host();
    switch (origin.kind())
    {
    case OriginKind::User:
        return Allowed{.target = target};
    case OriginKind::LocalDocument:
        if (!consents.has(ConsentKind::PrivateHost, host))
        {
            return ConsentNeeded{.kind = ConsentKind::PrivateHost, .host = host};
        }
        return Allowed{.target = target};
    case OriginKind::RemoteDocument:
    case OriginKind::Redirect:
        break;
    }
    // Only content that itself came from a private address, and then only its own host.
    if (origin.fetchedFrom() != AddressClass::Private || origin.host() != host)
    {
        return refuse(RefusalReason::PrivateHost);
    }
    if (target.scheme() == WebScheme::Http && origin.scheme() == WebScheme::Https)
    {
        return refuse(RefusalReason::InsecureDowngrade);
    }
    return Allowed{.target = target};
}

} // namespace motrack::library
