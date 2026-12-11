#pragma once

#include "library/limits.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// The Library Browser's description HTML (slice I6.2 of docs/library-browser.md, §4 "Description HTML"): a
/// sanitizer that turns an untrusted page into a small, well-formed subset of HTML for the description view, and
/// the readers of a page's `<title>`, `<meta>` metadata and `<!--redirect:…-->` comment. Pure rules: no Qt, no
/// I/O, no network, no Unicode tables, and no exception for malformed input. Time and memory are linear in the
/// page, which is bounded, and nothing recurses.
///
/// **Input.** UTF-8 text, decoded by the caller from the page's charset. An invalid byte becomes U+FFFD, as does
/// NUL; the other C0 controls except tab, line feed, form feed and carriage return, DEL and the C1 controls are
/// removed, and a carriage return becomes a line feed. Only the first `HtmlLimits::maxBytes` bytes are read.
///
/// **Tokenizer.** A tolerant subset of the HTML standard's tokenizer: tags and attribute names in any ASCII case,
/// attribute values in double, single or no quotes, `/>`, comments (`<!--…-->`, also `<!-->`), and bogus comments
/// (`<!DOCTYPE …>`, `<?…>`, `</ …>`), which are skipped. `<script>`, `<style>`, `<xmp>`, `<iframe>`, `<noembed>`,
/// `<noframes>` and `<noscript>` hold raw text, and `<title>` and `<textarea>` hold text with character
/// references, up to their own end tag. A `<` that starts none of these is text. Character references are the
/// 253 named ones of HTML 4 with `&apos;`, ended by `;`, and numeric ones; a reference to 0, a surrogate or a
/// value above U+10FFFF is U+FFFD, and 0x80 to 0x9F map to Windows-1252 as the standard says.
///
/// **Differences from Tracker's readers** (MoTrack #510, filed upstream as OpenSourcePhysics/osp#72). Tracker 6.3.5
/// splits the page's text at fixed spellings
/// ([`getTitleFromHTMLCode`](https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/ResourceLoader.java#L1037-L1048),
/// [`getRedirectFromHTMLCode`](https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L3670-L3683),
/// [`getMetadataFromHTML`](https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L3691-L3714)).
/// On every page that it reads correctly, `readPageInfo` gives the same title, metadata and redirect, except that
/// references are decoded. tests/library_html_test.cpp holds Tracker's result beside MoTrack's for each of these:
/// - A `</title>` or `-->` that ends the page is not found by Tracker (`String.split` drops trailing empty
///   pieces), nor a `-->` directly followed by the next `<!--`, so the title or redirect is lost. MoTrack reads
///   it.
/// - `<!-- redirect: x -->` gives Tracker `: x` (the path is cut from the untrimmed text). MoTrack reads `x`.
/// - Tracker reads only `<title>` in lower case and `<meta name="…" content="…">` in that exact spelling and order,
///   ending in `">`. MoTrack reads tags in any case, attributes in any order and quotes, and `/>`.
/// - Tracker keeps `&amp;` and other references as written. MoTrack decodes them in the title and in metadata.
/// - Tracker returns an empty title or redirect, which empties the node's name or HTML path, and skips metadata
///   with an empty value. MoTrack ignores an empty title, redirect, name or value.
/// - Tracker finds the markers anywhere, also inside `<script>` or a comment. MoTrack reads them as HTML does: a
///   `<title>` or `<meta>` in raw text or in a comment is text, and so is a `<!--` inside raw text.
/// - Tracker's title is the text up to the first `</title>`, trimmed by `String.trim`. MoTrack's is the text of the
///   first closed `<title>` element with its runs of ASCII whitespace collapsed to one space, as HTML's
///   `document.title`; a `<title>` that the page leaves open gives no title.
namespace motrack::library
{

/// Bounds of one page. The defaults are the "HTML page" row of the design's limits table; the element and cell
/// counts are provisional values that I6.14 fixes from the layout time it measures.
struct HtmlLimits
{
    std::size_t maxBytes = static_cast<std::size_t>(limits::MAX_HTML_BYTES); ///< Of the page as given.
    std::size_t maxNesting = limits::MAX_HTML_NESTING;                       ///< Open elements of the output.
    std::size_t maxElements = limits::MAX_HTML_ELEMENTS;                     ///< Elements in the output.
    /// Table cells in the output. Each table counts as the grid that Qt's HTML importer lays out: its rows, also those its row spans reach,
    /// times its widest row with column spans, each cell placed after the columns that earlier row spans cover. Nested
    /// tables add their own grids.
    std::size_t maxTableCells = limits::MAX_HTML_TABLE_CELLS;
};

/// The bound a page exceeded.
enum class HtmlBound : std::uint8_t
{
    Bytes,
    Nesting,
    Elements,
    TableCells,
};

enum class HtmlReferenceKind : std::uint8_t
{
    Link,  ///< `a[href]`.
    Image, ///< `img[src]`.
};

/// A link or image that the sanitized page keeps. Its target is the attribute's value with references decoded,
/// leading and trailing spaces and controls removed and tabs and line breaks taken out, as a URL parser reads it.
/// It is an `http:` or `https:` URL, in any case, or a reference without a scheme (relative, `//host/…`, or
/// `#…`), at most `limits::MAX_TARGET_BYTES` long. Nothing here decides whether it may be fetched or followed: the
/// caller passes each target through `decideAccess` (docs/library-browser.md, §4) when it fetches or hands it off.
struct HtmlReference
{
    HtmlReferenceKind kind = HtmlReferenceKind::Link;
    std::string target{};

    friend bool operator==(const HtmlReference&, const HtmlReference&) = default;
};

struct HtmlOptions
{
    HtmlLimits limits{};
    /// Polled every 64 KiB while the page is read, then between tokens once each further 64 KiB is reached. A token
    /// is read without a poll; it takes linear time in its length. When it returns true the work stops and the
    /// result says so.
    std::function<bool()> cancelled{};
};

struct SanitizedHtml
{
    /// UTF-8 HTML that uses only the allowlist below, with every element closed, every attribute value in double
    /// quotes and `&`, `<`, `>` and `"` written as references. Empty when cancelled.
    std::string html{};
    /// The page's kept links and images, in document order, each as often as it occurs. Empty when a bound was
    /// exceeded or the work was cancelled.
    std::vector<HtmlReference> references{};
    /// The first bound the page exceeded. `html` is then the page's text alone, one `<p>` per block, with no
    /// element of the page, for the view to show as plain text with a note.
    std::optional<HtmlBound> exceeded{};
    bool cancelled = false;

    friend bool operator==(const SanitizedHtml&, const SanitizedHtml&) = default;
};

/// Sanitizes a description page.
///
/// **Kept** with the attributes listed: `h1` to `h6`, `p`, `div`, `br`, `hr`, `ul`, `ol`, `li`, `dl`, `dt`, `dd`,
/// `blockquote`, `pre`, `em`, `strong`, `b`, `i`, `u`, `sub`, `sup`, `code`, `tt`, `table`, `caption`, `thead`,
/// `tbody`, `tfoot`, `tr`, `td[colspan, rowspan]`, `th[colspan, rowspan]`, `a[href]` and
/// `img[src, alt, width, height]`; `dir` (`ltr`, `rtl` or `auto`) and `lang` (a language tag of at most 35
/// characters) on each of them. Sizes are whole numbers of pixels clamped to `limits::MAX_IMAGE_DIMENSION`, spans
/// to 1000 columns and 65534 rows, as HTML clamps them.
///
/// **Dropped with their content:** `script`, `style`, `title`, `textarea`, `iframe`, `frame`, `frameset`,
/// `noembed`, `noframes`, `noscript`, `object`, `applet`, `embed`, `audio`, `video`, `canvas`, `svg`, `math`,
/// `template`, `select`, `button`, `datalist` and `map`; also `head`'s `base`, `link` and `meta`, `input` and the
/// other empty elements of forms and media. Every other attribute, `style` and event attributes included, is
/// dropped, and so is a link or image whose target is not kept: the link's text stays, and the image's `alt` text
/// takes its place. A dropped element ends at its own end tag, at the end tag of an element open around it, or
/// for `button` also at the next `button`, as in HTML; its text after such an end tag is kept. One that the page
/// leaves open takes the rest of the page. Elements inside a dropped one are followed to the nesting bound, so their
/// end tags close only them; past that bound only the dropped element's own end tag ends it.
///
/// **Unwrapped:** every other element is left out and its content kept. `center`, `section`, `article`,
/// `header`, `footer`, `nav`, `main`, `aside`, `figure`, `figcaption`, `address`, `details`, `summary`, `form`,
/// `fieldset` and `legend` become `div`, so that their text stays a block.
///
/// Elements are closed as a reader of HTML expects: a block closes an open `p`, and `li`, `dt`, `dd`, `tr`, `td`,
/// `th` and the table sections close the open one of their kind. A table part outside a table, an `li` outside a
/// list and a `dt` or `dd` outside `dl` are unwrapped, and an `a` closes an open link, so links never nest. An end tag
/// without an open element of its name is ignored, and the end of the page closes everything.
[[nodiscard]] SanitizedHtml sanitizeHtml(std::string_view page, const HtmlOptions& options = {});

/// A `<meta name="…" content="…">` pair, as written with references decoded.
struct PageMetadata
{
    std::string name{};
    std::string value{};

    friend bool operator==(const PageMetadata&, const PageMetadata&) = default;
};

/// What a page says about itself, for a live collection's node (its name from the title), for the metadata that
/// search reads, and for the path of the page that replaces it.
struct PageInfo
{
    std::optional<std::string> title{};
    /// Every `meta` element with a non-empty `name` and `content`, in document order, at most
    /// `HtmlLimits::maxElements` of them. Mapping names to the standard metadata types is the loader's (I6.9), as in
    /// Tracker's `LibraryTreeNode`.
    std::vector<PageMetadata> metadata{};
    /// The text after `redirect:` of the first closed comment that starts with it, both trimmed of ASCII
    /// whitespace. It is a reference like any other target, resolved and checked with the page's origin.
    std::optional<std::string> redirect{};
    bool cancelled = false;

    friend bool operator==(const PageInfo&, const PageInfo&) = default;
};

/// Reads the title, metadata and redirect of a page, with the sanitizer's input rules and tokenizer.
[[nodiscard]] PageInfo readPageInfo(std::string_view page, const HtmlOptions& options = {});

} // namespace motrack::library
