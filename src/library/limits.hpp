#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

/// Bounds of the Library Browser (slice I6). Each group names the row of the table in docs/library-browser.md,
/// section 4, "Limits", that its values come from, or says where else they come from, and the slice that enforces
/// them. Byte counts are binary (MiB and GiB), as in the design. The slice that enforces a
/// bound fixes it with tests at the boundary; only the access policy's and the HTML page's bounds are enforced by code
/// that exists today. The download bounds and the cache budget are the values the maintainer decided (the design's open
/// question 10) and the defaults of the settings that Preferences (I8) is to offer.
namespace motrack::library::limits
{

inline constexpr std::uint64_t KIB = 1024;
inline constexpr std::uint64_t MIB = 1024 * KIB;
inline constexpr std::uint64_t GIB = 1024 * MIB;

// Row "Target", which describes this bound of the access policy (I6.1, src/library/access_policy.cpp), and two
// bounds that are not in the table. They keep the policy's time and memory bounded.

/// The longest reference, base path, joined target or canonical form of a target, in bytes of UTF-8. A longer
/// reference or base is refused before the two are joined.
inline constexpr std::size_t MAX_TARGET_BYTES = std::size_t{8} * 1024;
/// The longest host name of a web target, without a trailing dot, and its longest label (RFC 1035).
inline constexpr std::size_t MAX_HOST_BYTES = 253;
inline constexpr std::size_t MAX_HOST_LABEL_BYTES = 63;

// Row "Redirects". Enforced by the access policy (I6.1).

/// Redirects followed for one request. `decideAccess` refuses the `Location` of the sixth.
inline constexpr unsigned MAX_REDIRECTS = 5;

// Row "Collection, library or ComPADRE document". Enforced by the loaders (I6.9) and the ComPADRE client (I6.10),
// inside osp::ParseLimits.

inline constexpr std::uint64_t MAX_DOCUMENT_BYTES = 16 * MIB; ///< Decoded.
inline constexpr std::size_t MAX_DOCUMENT_RESOURCES = 50'000;

// Row "HTML page". Enforced by the HTML sanitizer and the page readers (I6.2, src/library/html.*). The element and
// table-cell counts are provisional: I6.14 fixes them from the layout time it measures on the CI runners.

inline constexpr std::uint64_t MAX_HTML_BYTES = 1 * MIB; ///< Decoded.
inline constexpr std::size_t MAX_HTML_NESTING = 64;
inline constexpr std::size_t MAX_HTML_ELEMENTS = 20'000;
/// Each table counts as the grid that Qt's HTML importer lays out: its rows (also those its row spans reach) times its
/// widest row with column spans.
inline constexpr std::size_t MAX_HTML_TABLE_CELLS = 5'000;

// Row "Image or thumbnail". Enforced by the transport (I6.5a) for bytes and the description view (I6.14) for pixels.

inline constexpr std::uint64_t MAX_IMAGE_BYTES = 4 * MIB;
inline constexpr std::uint32_t MAX_IMAGE_DIMENSION = 4096; ///< Pixels, each of width and height.
inline constexpr std::size_t MAX_PAGE_IMAGES = 32;
inline constexpr std::uint64_t MAX_PAGE_IMAGE_BYTES = 16 * MIB; ///< All images of one page together.

// Row "Archive download (.trz, .zip)": the workspace's values (src/tracker_archive.*, docs/native-format.md).
// Enforced by the archive reader (I6.7) and the download manager (I6.8). A test keeps the two byte bounds equal to
// the workspace's. Its member bound is private to its source file; I6.7's comparison with its reader covers that.

inline constexpr std::uint64_t MAX_ARCHIVE_BYTES = 544 * MIB;
inline constexpr std::size_t MAX_ARCHIVE_MEMBERS = 4096;
inline constexpr std::uint64_t MAX_ARCHIVE_EXPANDED_BYTES = 512 * MIB;

// Row "Other media download". Enforced by the download manager (I6.8).

inline constexpr std::uint64_t MAX_MEDIA_BYTES = 2 * GIB;
/// A media download above this size, or of unknown size, needs the user's confirmation.
inline constexpr std::uint64_t MEDIA_CONFIRMATION_BYTES = 256 * MIB;

// Row "Sub-libraries and imports". Enforced by the loaders (I6.9) with a visited set, each document once (#300).

inline constexpr std::size_t MAX_LIBRARY_DEPTH = 8;
inline constexpr std::size_t MAX_LIBRARY_DOCUMENTS = 256;

// Row "Connections". Enforced by the transport (I6.5a).

inline constexpr std::size_t MAX_CONNECTIONS = 4;
inline constexpr std::size_t MAX_CONNECTIONS_PER_HOST = 2;

// Row "Time". Enforced by the transport (I6.5a).

inline constexpr std::chrono::seconds CONNECT_TIMEOUT{15};
inline constexpr std::chrono::seconds IDLE_TIMEOUT{30}; ///< Without a byte.

// Row "Folder scan for a live collection". Enforced by the folder scan (I6.11); links out of the folder are not
// followed.

inline constexpr std::size_t MAX_SCAN_DEPTH = 16;
inline constexpr std::size_t MAX_SCAN_ENTRIES = 20'000;

// Row "Search". Enforced by the search service (I6.13); the results beyond it are counted.

inline constexpr std::size_t MAX_SEARCH_RESULTS_SHOWN = 5'000;

// Not in the design's table: section 5, "Budget". Enforced by the cache store (I6.6), by least-recent use after
// each write.

inline constexpr std::uint64_t BROWSE_CACHE_BUDGET_BYTES = 1 * GIB;
/// Section 5, "Freshness": a cached document younger than this is used without a request.
inline constexpr std::chrono::hours CACHE_FRESHNESS{24};
/// The most URLs in the cache's index, and the most bytes of their text: every operation reads the index.
inline constexpr std::size_t MAX_CACHE_ENTRIES = 20'000;
inline constexpr std::uint64_t MAX_CACHE_INDEX_TEXT_BYTES = 16 * MIB;

} // namespace motrack::library::limits
