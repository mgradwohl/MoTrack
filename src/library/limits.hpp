#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

/// Bounds of the Library Browser (slice I6), one constant per value of docs/library-browser.md, section 4,
/// "Limits". They are initial values: the slice that enforces a bound fixes it with tests at the boundary. Each
/// comment names where the bound is enforced; only the first group is enforced by code that exists today.
namespace motrack::library::limits
{

inline constexpr std::uint64_t KIB = 1024;
inline constexpr std::uint64_t MIB = 1024 * KIB;
inline constexpr std::uint64_t GIB = 1024 * MIB;

// Enforced by the access policy (I6.1, src/library/access_policy.cpp).

/// The longest reference, base path or resolved target `decideAccess` reads, in bytes of UTF-8. Longer input is
/// refused before anything is resolved or copied. It is this slice's own bound, not a row of the design's table:
/// it is what keeps the policy's time and memory bounded.
inline constexpr std::size_t MAX_TARGET_BYTES = std::size_t{8} * 1024;
/// The longest host name of a web target, and its longest label (RFC 1035).
inline constexpr std::size_t MAX_HOST_BYTES = 253;
inline constexpr std::size_t MAX_HOST_LABEL_BYTES = 63;
/// Redirects followed for one request. `decideAccess` refuses the `Location` of the sixth.
inline constexpr unsigned MAX_REDIRECTS = 5;

// Documents: enforced by the loaders (I6.9) and the ComPADRE client (I6.10), inside osp::ParseLimits.

inline constexpr std::uint64_t MAX_DOCUMENT_BYTES = 16 * MIB; ///< A collection, library or ComPADRE document, decoded.
inline constexpr std::size_t MAX_DOCUMENT_RESOURCES = 50'000;

// Description pages: enforced by the HTML sanitizer (I6.2); element and table-cell counts are fixed in I6.14.

inline constexpr std::uint64_t MAX_HTML_BYTES = 1 * MIB; ///< Decoded.
inline constexpr std::size_t MAX_HTML_NESTING = 64;

// Images and thumbnails: enforced by the transport (I6.5a) for bytes and by the description view (I6.14) for pixels.

inline constexpr std::uint64_t MAX_IMAGE_BYTES = 4 * MIB;
inline constexpr std::uint32_t MAX_IMAGE_DIMENSION = 4096; ///< Pixels, each of width and height.
inline constexpr std::size_t MAX_PAGE_IMAGES = 32;
inline constexpr std::uint64_t MAX_PAGE_IMAGE_BYTES = 16 * MIB; ///< All images of one page together.

// Downloads: enforced by the archive reader (I6.7) and the download manager (I6.8).

/// The workspace's archive bounds (src/tracker_archive.*, docs/native-format.md); a test keeps them equal.
inline constexpr std::uint64_t MAX_ARCHIVE_BYTES = 544 * MIB;
inline constexpr std::size_t MAX_ARCHIVE_MEMBERS = 4096;
inline constexpr std::uint64_t MAX_ARCHIVE_EXPANDED_BYTES = 512 * MIB;
inline constexpr std::uint64_t MAX_MEDIA_BYTES = 2 * GIB; ///< Any other media download.
/// A media download above this size, or of unknown size, needs the user's confirmation.
inline constexpr std::uint64_t MEDIA_CONFIRMATION_BYTES = 256 * MIB;

// Libraries: enforced by the loaders (I6.9) with a visited set, each document once (#300).

inline constexpr std::size_t MAX_LIBRARY_DEPTH = 8; ///< Sub-libraries and imports.
inline constexpr std::size_t MAX_LIBRARY_DOCUMENTS = 256;

// Network: enforced by the transport (I6.5a).

inline constexpr std::size_t MAX_CONNECTIONS = 4;
inline constexpr std::size_t MAX_CONNECTIONS_PER_HOST = 2;
inline constexpr std::chrono::seconds CONNECT_TIMEOUT{15};
inline constexpr std::chrono::seconds IDLE_TIMEOUT{30}; ///< Without a byte.

// Live collections: enforced by the folder scan (I6.11); links out of the folder are not followed.

inline constexpr std::size_t MAX_SCAN_DEPTH = 16;
inline constexpr std::size_t MAX_SCAN_ENTRIES = 20'000;

// Search: enforced by the search service (I6.13); the rest is counted.

inline constexpr std::size_t MAX_SEARCH_RESULTS_SHOWN = 5'000;

} // namespace motrack::library::limits
