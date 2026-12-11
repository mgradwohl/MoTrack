#include "library/html.hpp"
#include "library/limits.hpp"
#include "utf8_path.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/// Tests of the Library Browser's description HTML (slice I6.2). The expected pages are written from HTML's rules
/// and the allowlist in html.hpp, not from the sanitizer's output. MoTrack reads pages as HTML and does not copy
/// Tracker's readers: where the comments below say what Tracker 6.3.5 reads instead, that was recorded by calling its
/// readers in the pinned tracker-6.3.5.jar (MoTrack #510, OpenSourcePhysics/osp#72).
namespace
{

namespace library = motrack::library;
using library::HtmlBound;
using library::HtmlLimits;
using library::HtmlOptions;
using library::HtmlReference;
using library::HtmlReferenceKind;
using library::PageInfo;
using library::PageMetadata;
using library::SanitizedHtml;
using namespace std::string_literals;
using namespace std::string_view_literals;

constexpr std::string_view FFFD = "\xEF\xBF\xBD";

[[nodiscard]] std::string sanitized(std::string_view page, const HtmlLimits& limits = {})
{
    const auto result = library::sanitizeHtml(page, {.limits = limits});
    EXPECT_FALSE(result.exceeded.has_value()) << page;
    EXPECT_FALSE(result.cancelled);
    return result.html;
}

[[nodiscard]] HtmlReference link(std::string_view target)
{
    return {.kind = HtmlReferenceKind::Link, .target = std::string(target)};
}

[[nodiscard]] HtmlReference image(std::string_view target)
{
    return {.kind = HtmlReferenceKind::Image, .target = std::string(target)};
}

[[nodiscard]] std::string fixture(std::string_view name)
{
    const auto path = motrack::utf8Path(MOTRACK_FIXTURES) / "library" / "html" / name;
    std::ifstream file(path, std::ios::binary);
    EXPECT_TRUE(file.good()) << motrack::utf8String(path);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

// Page readers.

struct ReaderCase
{
    std::string_view page;
    std::optional<std::string_view> title;
    std::optional<std::string_view> redirect;
    std::vector<PageMetadata> metadata;
};

[[nodiscard]] std::vector<PageMetadata> meta(std::initializer_list<std::pair<std::string_view, std::string_view>> pairs)
{
    std::vector<PageMetadata> list;
    for (const auto& [name, value] : pairs)
    {
        list.push_back({.name = std::string(name), .value = std::string(value)});
    }
    return list;
}

TEST(LibraryHtml, PageReadersReadHtml)
{
    const std::vector<ReaderCase> cases = {
        // Pages that Tracker reads correctly: the same result.
        {.page = "<html><head><title> Pendulum </title></head></html>", .title = "Pendulum"},
        {.page = "<html><!--redirect:pages/x.html--></html>", .redirect = "pages/x.html"},
        {.page = R"(<html><meta name="author" content="Ann"></html>)", .metadata = meta({{"author", "Ann"}})},
        {.page = R"(<html><meta name="author" content=""><meta name="contact" content="x"></html>)", .metadata = meta({{"contact", "x"}})},
        {.page = R"(<meta name="Author" content="Ann"><meta name="author" content="Bob">x)",
         .metadata = meta({{"Author", "Ann"}, {"author", "Bob"}})},
        {.page = "<title>x"},
        // A marker that ends the page, or a "-->" followed directly by "<!--", is lost to Tracker's String.split.
        {.page = "<html><head><title>Pendulum</title>", .title = "Pendulum"},
        {.page = "<html><!--redirect:pages/x.html-->", .redirect = "pages/x.html"},
        {.page = "<!--redirect:a--><!--redirect:b-->x", .redirect = "a"},
        // Tracker cuts the path from the untrimmed comment.
        {.page = "<html><!-- redirect: pages/x.html --></html>", .redirect = "pages/x.html"},
        // Tracker reads one spelling of each tag.
        {.page = "<html><head><TITLE>Pendulum</TITLE></head></html>", .title = "Pendulum"},
        {.page = R"(<html><META NAME="author" CONTENT="Ann"></html>)", .metadata = meta({{"author", "Ann"}})},
        {.page = "<html><meta name='author' content='Ann'></html>", .metadata = meta({{"author", "Ann"}})},
        {.page = R"(<html><meta name="author" content="Ann" /></html>)", .metadata = meta({{"author", "Ann"}})},
        {.page = R"(<meta content="Ann" name="author">x)", .metadata = meta({{"author", "Ann"}})},
        // Tracker keeps references as written.
        {.page = "<html><title>A &amp; B</title></html>", .title = "A & B"},
        {.page = R"(<meta name="author" content="A &quot;B&quot;">x)", .metadata = meta({{"author", "A \"B\""}})},
        // Tracker returns an empty title and redirect, which empty the node's name and HTML path.
        {.page = "<title></title><!--redirect:-->x"},
        // Tracker finds the markers in a script or a comment.
        {.page = "<script>var s = '<title>x</title>';</script><title>y</title>", .title = "y"},
        {.page = R"(<!-- <meta name="author" content="Ann"> --><p>)"},
        {.page = "<script><!--redirect:x--></script>x"},
        // HTML's document.title collapses whitespace; Tracker trims only.
        {.page = "<title>a\n  b</title>x", .title = "a b"},
    };
    for (const auto& testCase : cases)
    {
        SCOPED_TRACE(testCase.page);
        const auto info = library::readPageInfo(testCase.page);
        EXPECT_EQ(info.title, testCase.title);
        EXPECT_EQ(info.redirect, testCase.redirect);
        EXPECT_EQ(info.metadata, testCase.metadata);
        EXPECT_FALSE(info.cancelled);
    }
}

TEST(LibraryHtml, PageReadersAgreeWithTrackerOnPagesItReadsCorrectly)
{
    // OSP's own page layout (LibraryResource.getHTMLCode): Tracker reads its title and three metadata entries; the
    // content-type <meta> has no name, and the style sheet's comment is no redirect.
    const auto info = library::readPageInfo(fixture("osp-generated.html"));
    EXPECT_EQ(info.title, "Falling Ball");
    EXPECT_EQ(info.metadata, meta({{"author", "Douglas Brown"}, {"contact", "dobrown@cabrillo.edu"}, {"keywords", "gravity, free fall"}}));
    EXPECT_EQ(info.redirect, std::nullopt);
}

TEST(LibraryHtml, PageReadersTakeTheFirstTitleAndRedirect)
{
    const auto info = library::readPageInfo("<title>one</title><title>two</title><!-- x --><!--redirect:a-->"
                                            "<!--redirect:b--><!--redirect:-->");
    EXPECT_EQ(info.title, "one");
    EXPECT_EQ(info.redirect, "a");
    // The first redirect comment decides, also when it is empty.
    EXPECT_EQ(library::readPageInfo("<!--redirect:   --><!--redirect:b-->").redirect, std::nullopt);
    // An empty first title does not hide a later one only in Tracker's split; in HTML the first element counts.
    EXPECT_EQ(library::readPageInfo("<title> </title><title>b</title>").title, std::nullopt);
    // A comment the page leaves open is no redirect.
    EXPECT_EQ(library::readPageInfo("<!--redirect:x").redirect, std::nullopt);
    // Names and values keep their spaces and case; a meta without a name or content is no metadata.
    EXPECT_EQ(library::readPageInfo("<meta name=' Author ' content=' Ann '><meta name=x><meta content=y>"
                                    "<meta http-equiv=refresh content=0>")
                  .metadata,
              meta({{" Author ", " Ann "}}));
}

// Input rules and character references.

TEST(LibraryHtml, InputIsMadeValidText)
{
    const std::vector<std::pair<std::string_view, std::string>> cases = {
        {"a\xFF"
         "b"sv,
         "a" + std::string(FFFD) + "b"},
        {"a\0b"sv, "a" + std::string(FFFD) + "b"},
        {"a\x01\x08\x0B\x0E\x1F\x7F\xC2\x80\xC2\x9F"
         "b"sv,
         "ab"},
        {"a\r\nb\rc\n\r\nd"sv, "a\nb\nc\n\nd"},
        {"a\t\fb"sv, "a\t\fb"},
        // A truncated sequence, an overlong form, a surrogate and a value above U+10FFFF.
        {"a\xE2\x82"sv, "a" + std::string(FFFD)},
        {"\xC0\xAF"sv, std::string(FFFD) + std::string(FFFD)},
        {"\xED\xA0\x80"sv, std::string(FFFD)},
        {"\xF4\x90\x80\x80"sv, std::string(FFFD)},
        {"\xE2\x82\xAC\xF0\x9F\x98\x80"sv, "\xE2\x82\xAC\xF0\x9F\x98\x80"},
    };
    for (const auto& [page, text] : cases)
    {
        EXPECT_EQ(sanitized(page), text) << page;
    }
}

/// A page's title, which shows decoded text without escaping (and with its whitespace collapsed).
[[nodiscard]] std::string decoded(std::string_view text)
{
    return library::readPageInfo("<title>" + std::string(text) + "</title>").title.value_or("<none>");
}

TEST(LibraryHtml, CharacterReferencesAreDecoded)
{
    EXPECT_EQ(decoded("&amp;&lt;&gt;&quot;&apos;&nbsp;&eacute;&euro;&thetasym;&AElig;"),
              "&<>\"'\xC2\xA0\xC3\xA9\xE2\x82\xAC\xCF\x91\xC3\x86");
    EXPECT_EQ(decoded("&#65;&#x42;&#X43;&#0068;&#x000045"), "ABCDE");
    // NUL, a surrogate and values above U+10FFFF, also very long ones.
    EXPECT_EQ(decoded("&#0;&#xD800;&#x110000;&#99999999999999999999;"),
              std::string(FFFD) + std::string(FFFD) + std::string(FFFD) + std::string(FFFD));
    // 0x80 to 0x9F are Windows-1252; 0x81 has no character there and is a control.
    EXPECT_EQ(decoded("&#128;&#x9F;&#x81;&#150;"), "\xE2\x82\xAC\xC5\xB8\xE2\x80\x93");
    EXPECT_EQ(decoded("&#1;x&#x7F;"), "x");
    // Text that is no reference stays as written.
    EXPECT_EQ(decoded("&amp &unknown; &AMP; &#; &#x; & &;"), "&amp &unknown; &AMP; &#; &#x; & &;");
    EXPECT_EQ(decoded("&thetasymx; &verylongnamehere;"), "&thetasymx; &verylongnamehere;");
    // In attribute values too.
    EXPECT_EQ(library::readPageInfo("<meta name=a&#98;c content='&lt;&#x3E;'>").metadata, meta({{"abc", "<>"}}));
}

// Tokenizer.

TEST(LibraryHtml, TagsAndTextAreReadAsHtmlReadsThem)
{
    const std::vector<std::pair<std::string_view, std::string_view>> cases = {
        {"<P>x</P>", "<p>x</p>"},
        {"<p\n>x</p >", "<p>x</p>"},
        {"1 < 2 > 0 <> <3 a</", "1 &lt; 2 &gt; 0 &lt;&gt; &lt;3 a&lt;/"},
        {"a</>b</ x>c", "abc"},
        {"<!DOCTYPE html><?xml version='1.0'?>t<!x>", "t"},
        {"<p class=\"a>b\" title='c>d'>x</p>", "<p>x</p>"},
        {"<p\tdir=RTL lang=en />x", R"(<p dir="rtl" lang="en">x</p>)"},
        // An unquoted value runs to the '>', so "en/" is no language tag.
        {"<p lang=en/>x", "<p>x</p>"},
        // The first of two attributes counts.
        {R"(<a href="a.html" HREF="javascript:x">t</a>)", "<a href=\"a.html\">t</a>"},
        {R"(<a href="javascript:x" href="a.html">t</a>)", "t"},
        // A tag that the page ends in is dropped.
        {"x<p title=\"a", "x"},
        {"x<p", "x"},
        {"x<p ", "x"},
        // Raw text runs to its own end tag.
        {"<script>if (a</p>b) {}</script>t", "t"},
        {"<script>x</scriptx></script >t", "t"},
        {"<style>p{}</STYLE>t", "t"},
        {"<xmp><b>x</b></xmp>", "&lt;b&gt;x&lt;/b&gt;"},
        {"<script>never closed", ""},
        // Comments.
        {"a<!-->b<!--->c<!-- x --!>d<!---->e", "abcde"},
        {"a<!-- x -- y -->b", "ab"},
        {"a<!-- unclosed", "a"},
    };
    for (const auto& [page, html] : cases)
    {
        EXPECT_EQ(sanitized(page), html) << page;
    }
    EXPECT_EQ(decoded("a<b>c&amp;"), "a<b>c&");
}

// The allowlist.

TEST(LibraryHtml, EveryKeptElementIsKept)
{
    constexpr std::string_view PAGE = "<h1>1</h1><h2>2</h2><h3>3</h3><h4>4</h4><h5>5</h5><h6>6</h6><p>p</p><div>d</div>a<br>b<hr>"
                                      "<ul><li>u</li></ul><ol><li>o</li></ol><dl><dt>t</dt><dd>d</dd></dl><blockquote>q</blockquote>"
                                      "<pre> pre\n  text </pre><em>e</em><strong>s</strong><b>b</b><i>i</i><u>u</u><sub>s</sub><sup>s</sup>"
                                      "<code>c</code><tt>t</tt>"
                                      "<table><caption>c</caption><thead><tr><th>h</th></tr></thead><tbody><tr><td>d</td></tr></tbody>"
                                      "<tfoot><tr><td>f</td></tr></tfoot></table>"
                                      "<a href=\"https://example.org/\">a</a><img src=\"a.png\" alt=\"A\" width=\"1\" height=\"2\">";
    const auto result = library::sanitizeHtml(PAGE);
    EXPECT_EQ(result.html, PAGE);
    EXPECT_EQ(result.references, (std::vector{link("https://example.org/"), image("a.png")}));
}

TEST(LibraryHtml, DangerousElementsAreDroppedWithTheirContent)
{
    for (const auto name :
         {"script", "style",  "title", "textarea", "iframe",   "noembed", "noframes", "noscript", "object", "applet",  "audio",
          "video",  "canvas", "svg",   "math",     "template", "select",  "button",   "datalist", "map",    "frameset"})
    {
        const auto page = "a<" + std::string(name) + " src=x.png href=y.html><p>inside</p><img src=z.png></" + std::string(name) + ">b";
        const auto result = library::sanitizeHtml(page);
        EXPECT_EQ(result.html, "ab") << page;
        EXPECT_TRUE(result.references.empty()) << page;
    }
    // Nested elements of the same name, and a self-closing svg or math, which has no content.
    EXPECT_EQ(sanitized("a<object><object>x</object>y</object>b"), "ab");
    EXPECT_EQ(sanitized("a<svg/>b<math />c"), "abc");
    EXPECT_EQ(sanitized("a<svg><svg/>x</svg>b"), "ab");
    // An element the page leaves open takes the rest of the page.
    EXPECT_EQ(sanitized("a<object><p>b</p>"), "a");
    // The end tag of an element open around it closes it, and a button closes the open button, as in HTML.
    EXPECT_EQ(sanitized("<div><button>Go</div><p>rest</p>"), "<div></div><p>rest</p>");
    EXPECT_EQ(sanitized("<button>a<button>b</button>rest"), "rest");
    EXPECT_EQ(sanitized("<table><tr><td><select><option>x</td><td>y</td></tr></table>"), "<table><tr><td></td><td>y</td></tr></table>");
    EXPECT_EQ(sanitized("<ul><li><video>v</ul>after"), "<ul><li></li></ul>after");
    // An element inside the dropped one closes on its own end tag, not the enclosing element's (Copilot's case).
    EXPECT_EQ(sanitized("<div><object><div></div><img src=\"hidden.png\"></object></div>"), "<div></div>");
    EXPECT_EQ(sanitized("<div><object><div><p>x</div>y</object>z</div>"), "<div>z</div>");
    // Past the nesting bound, inner elements are not followed, so their end tags cannot end the dropped element.
    std::string deep = "<div><object>";
    for (int i = 0; i < 70; ++i)
    {
        deep.insert(13, "<div>");
        deep += "</div>";
    }
    EXPECT_EQ(sanitized(deep + "x</object>y</div>"), "<div>y</div>");
    // Empty elements of the head, forms and media are left out.
    for (const auto name : {"base", "link", "meta", "input", "param", "source", "track", "embed", "area", "col", "frame", "keygen"})
    {
        EXPECT_EQ(sanitized("a<" + std::string(name) + " href=x src=y>b"), "ab") << name;
    }
}

TEST(LibraryHtml, OtherElementsAreUnwrappedOrBecomeDiv)
{
    EXPECT_EQ(sanitized("<html><head></head><body><span style=x>a</span><font color=red>b</font><label>c</label>"
                        "<small>d</small><abbr>e</abbr><blink>f</blink><x-custom>g</x-custom><image src=h.png>"
                        "</body></html>"),
              "abcdefg");
    for (const auto name : {"center",
                            "section",
                            "article",
                            "header",
                            "footer",
                            "nav",
                            "main",
                            "aside",
                            "figure",
                            "figcaption",
                            "address",
                            "details",
                            "summary",
                            "form",
                            "fieldset",
                            "legend"})
    {
        EXPECT_EQ(sanitized("<" + std::string(name) + " action=x>a</" + std::string(name) + ">"), "<div>a</div>") << name;
    }
}

TEST(LibraryHtml, OnlyTheListedAttributesAreKept)
{
    EXPECT_EQ(sanitized("<p style=\"color:red\" onclick=\"x()\" class=c id=i title=t align=center data-x=1 xmlns=y>x</p>"), "<p>x</p>");
    EXPECT_EQ(sanitized("<a href=a.html target=_blank rel=opener onmouseover=x name=n>x</a>"), "<a href=\"a.html\">x</a>");
    EXPECT_EQ(sanitized("<img src=a.png onerror=x() usemap=#m ismap srcset=\"b.png 2x\" style=x>"), "<img src=\"a.png\">");
    EXPECT_EQ(sanitized("<table border=1 bgcolor=red><tr><td valign=top>x</td></tr></table>"), "<table><tr><td>x</td></tr></table>");
    // dir and lang on every kept element, with valid values only.
    EXPECT_EQ(sanitized("<h1 dir=Auto lang=zh-Hant-TW>x</h1>"), "<h1 dir=\"auto\" lang=\"zh-Hant-TW\">x</h1>");
    EXPECT_EQ(sanitized("<td dir=rtl>x</td>"), "x");
    for (const auto* lang : {"en", "en-GB", "x-klingon", "i-default", "abcdefgh-12345678"})
    {
        EXPECT_EQ(sanitized("<p lang=\"" + std::string(lang) + "\">x</p>"), "<p lang=\"" + std::string(lang) + "\">x</p>") << lang;
    }
    for (const auto* lang : {"",
                             "en_GB",
                             "123",
                             "1en",
                             "en--GB",
                             "-en",
                             "en-",
                             "abcdefghi",
                             "en-123456789",
                             "en GB",
                             "a-b-c-d-e-f-g-h-i-j-k-l-m-n-o-p-q-r-s-t"})
    {
        EXPECT_EQ(sanitized("<p lang=\"" + std::string(lang) + "\">x</p>"), "<p>x</p>") << lang;
    }
    for (const auto* dir : {"", "up", "rtl ", "ltr;"})
    {
        EXPECT_EQ(sanitized("<p dir=\"" + std::string(dir) + "\">x</p>"), "<p>x</p>") << dir;
    }
    // Values are written in double quotes with references.
    EXPECT_EQ(sanitized("<img src='a\"b&amp;c<d>.png' alt='\"&lt;'>"), "<img src=\"a&quot;b&amp;c&lt;d&gt;.png\" alt=\"&quot;&lt;\">");
}

TEST(LibraryHtml, LinksAndImagesKeepOnlyWebAndRelativeTargets)
{
    const std::vector<std::pair<std::string, std::optional<std::string>>> cases = {
        {"https://example.org/a", "https://example.org/a"},
        {"HTTP://EXAMPLE.ORG/", "HTTP://EXAMPLE.ORG/"},
        {"http:x", "http:x"},
        {"pages/a.html", "pages/a.html"},
        {"../a.html", "../a.html"},
        {"/abs/a.html", "/abs/a.html"},
        {"//host/x", "//host/x"},
        {R"(\\host\share)", R"(\\host\share)"},
        {"#top", "#top"},
        {"?q=1", "?q=1"},
        {"1a:b", "1a:b"},
        {"  https://example.org/a \n", "https://example.org/a"},
        {"https://exa\nmp\tle.org/\r", "https://example.org/"},
        {"&#x20;https://example.org/", "https://example.org/"},
        {std::string(library::limits::MAX_TARGET_BYTES, 'a'), std::string(library::limits::MAX_TARGET_BYTES, 'a')},
        {std::string(library::limits::MAX_TARGET_BYTES + 1, 'a'), std::nullopt},
        {"", std::nullopt},
        {" \t ", std::nullopt},
        {"javascript:alert(1)", std::nullopt},
        {"JAVASCRIPT:x", std::nullopt},
        {" javascript:x", std::nullopt},
        {"\x01javascript:x", std::nullopt},
        {"java\tscript:x", std::nullopt},
        {"java\nscript:x", std::nullopt},
        {"jav&#x09;ascript:x", std::nullopt},
        {"&#106;avascript:x", std::nullopt},
        {"javascript&#58;x", std::nullopt},
        {"vbscript:x", std::nullopt},
        {"data:text/html,x", std::nullopt},
        {"file:///C:/x.html", std::nullopt},
        {"jar:file:/C:/x.jar!/a.html", std::nullopt},
        {"mailto:a@example.org", std::nullopt},
        {"ftp://example.org/", std::nullopt},
        {"about:blank", std::nullopt},
        {"C:/x.html", std::nullopt},
        {"https+x://example.org/", std::nullopt},
        {"a.b-c+d:x", std::nullopt},
    };
    for (const auto& [value, target] : cases)
    {
        SCOPED_TRACE(value);
        std::string escapedValue;
        for (const auto c : value)
        {
            escapedValue += c == '"' ? "&quot;"s : std::string(1, c);
        }
        const auto linkPage = library::sanitizeHtml("<a href=\"" + escapedValue + "\">t</a>");
        const auto imagePage = library::sanitizeHtml("<img src=\"" + escapedValue + "\" alt=t>");
        if (target)
        {
            std::string written;
            for (const auto c : *target)
            {
                written += c == '&' ? "&amp;"s : std::string(1, c);
            }
            EXPECT_EQ(linkPage.html, "<a href=\"" + written + "\">t</a>");
            EXPECT_EQ(linkPage.references, std::vector{link(*target)});
            EXPECT_EQ(imagePage.html, "<img src=\"" + written + "\" alt=\"t\">");
            EXPECT_EQ(imagePage.references, std::vector{image(*target)});
        }
        else
        {
            // The link's text and the image's alt text stay.
            EXPECT_EQ(linkPage.html, "t");
            EXPECT_EQ(imagePage.html, "t");
            EXPECT_TRUE(linkPage.references.empty());
            EXPECT_TRUE(imagePage.references.empty());
        }
    }
    EXPECT_EQ(sanitized("<a>no target</a><a name=x>anchor</a><img alt=\"no source\"><img>"), "no targetanchorno source");
}

TEST(LibraryHtml, SizesAndSpansAreClamped)
{
    const std::vector<std::pair<std::string_view, std::string_view>> images = {
        {"width=160 height=120", R"( width="160" height="120")"},
        {"width=\" 12px \" height=12.7", R"( width="12" height="12")"},
        {"width=4096 height=4097", R"( width="4096" height="4096")"},
        {"width=99999999999999999999", " width=\"4096\""},
        {"width=50% height=0", ""},
        {"width=-3 height=abc", ""},
        {"width= height=+5", ""},
    };
    for (const auto& [attributes, written] : images)
    {
        EXPECT_EQ(sanitized("<img src=a.png " + std::string(attributes) + ">"), "<img src=\"a.png\"" + std::string(written) + ">")
            << attributes;
    }
    HtmlLimits unlimitedCells;
    unlimitedCells.maxTableCells = std::size_t{1} << 40U;
    const std::vector<std::pair<std::string_view, std::string_view>> spans = {
        {"colspan=3 rowspan=2", R"( colspan="3" rowspan="2")"},
        {"rowspan=2 colspan=3", R"( colspan="3" rowspan="2")"},
        {"colspan=1 rowspan=0", ""},
        {"colspan=0 rowspan=1", ""},
        {"colspan=1000000 rowspan=70000", R"( colspan="1000" rowspan="65534")"},
        {"colspan=50% rowspan=x", " colspan=\"50\""},
    };
    for (const auto& [attributes, written] : spans)
    {
        EXPECT_EQ(sanitized("<table><tr><td " + std::string(attributes) + ">x</td><th " + std::string(attributes) + ">y</th></tr></table>",
                            unlimitedCells),
                  "<table><tr><td" + std::string(written) + ">x</td><th" + std::string(written) + ">y</th></tr></table>")
            << attributes;
    }
}

TEST(LibraryHtml, ElementsAreClosedAsHtmlReadsThem)
{
    const std::vector<std::pair<std::string_view, std::string_view>> cases = {
        {"<p>a<p>b", "<p>a</p><p>b</p>"},
        {"<p>a<div>b</div>c", "<p>a</p><div>b</div>c"},
        {"<p><b>a<p>b", "<p><b>a</b></p><p>b</p>"},
        {"<p><span>a<h1>b</h1>", "<p>a</p><h1>b</h1>"},
        {"<p>a<table><tr><td>b</td></tr></table>", "<p>a</p><table><tr><td>b</td></tr></table>"},
        {"<p>a<ul><li>b</ul>", "<p>a</p><ul><li>b</li></ul>"},
        {"<div><p>a</div>b", "<div><p>a</p></div>b"},
        {"<ul><li>a<li>b</ul>", "<ul><li>a</li><li>b</li></ul>"},
        {"<ul><li>a<ul><li>b</ul>c</ul>", "<ul><li>a<ul><li>b</li></ul>c</li></ul>"},
        {"<li>a</li>b", "ab"},
        {"<dl><dt>a<dd>b<dt>c</dl>", "<dl><dt>a</dt><dd>b</dd><dt>c</dt></dl>"},
        {"<dd>a<dt>b", "ab"},
        {"<table><td>a<td>b</table>", "<table><tr><td>a</td><td>b</td></tr></table>"},
        {"<table><tbody><td>a</tbody></table>", "<table><tbody><tr><td>a</td></tr></tbody></table>"},
        {"<table><tr><td>a<tr><td>b</table>", "<table><tr><td>a</td></tr><tr><td>b</td></tr></table>"},
        {"<table><tr><th>a<td>b</table>", "<table><tr><th>a</th><td>b</td></tr></table>"},
        {"<table><thead><tr><th>a<tbody><tr><td>b<tfoot><tr><td>c</table>",
         "<table><thead><tr><th>a</th></tr></thead><tbody><tr><td>b</td></tr></tbody><tfoot><tr><td>c</td></tr></tfoot></table>"},
        {"<table><thead><caption>c</table>", "<table><thead></thead><caption>c</caption></table>"},
        {"<table><tr><td>a<table><tr><td>b</td></tr></table>c</td></tr></table>",
         "<table><tr><td>a<table><tr><td>b</td></tr></table>c</td></tr></table>"},
        {"<td>a</td><th>b</th><tr>c</tr><tbody>d</tbody><caption>e</caption>", "abcde"},
        {"<a href=a>x<a href=b>y</a>z</a>", R"(<a href="a">x</a><a href="b">y</a>z)"},
        {"<a href=a><div>x</div></a>", "<a href=\"a\"><div>x</div></a>"},
        {"<b><i>x</b>y</i>", "<b><i>x</i></b>y"},
        {"</p></div></table></a>x", "x"},
        {"<div><table><tr><td><b>x", "<div><table><tr><td><b>x</b></td></tr></table></div>"},
        {"<pre>a<br>b</pre>", "<pre>a<br>b</pre>"},
    };
    for (const auto& [page, html] : cases)
    {
        EXPECT_EQ(sanitized(page), html) << page;
    }
}

// Bounds.

TEST(LibraryHtml, APageOverItsBytesIsCutAndShownAsText)
{
    HtmlLimits limits;
    limits.maxBytes = 10;
    EXPECT_EQ(library::sanitizeHtml("<p>abc</p>", {.limits = limits}), SanitizedHtml{.html = "<p>abc</p>"});
    EXPECT_EQ(library::sanitizeHtml("<p>abcd</p>", {.limits = limits}),
              (SanitizedHtml{.html = "<p>abcd</p>", .exceeded = HtmlBound::Bytes}));
    // The cut falls on a character boundary.
    limits.maxBytes = 2;
    EXPECT_EQ(library::sanitizeHtml("a\xC3\xA9", {.limits = limits}), (SanitizedHtml{.html = "<p>a</p>", .exceeded = HtmlBound::Bytes}));
    // The readers read the part within the bound.
    limits.maxBytes = 20;
    EXPECT_EQ(library::readPageInfo("<title>x</title><!--redirect:y-->", {.limits = limits}).title, "x");
    EXPECT_EQ(library::readPageInfo("<title>x</title><!--redirect:y-->", {.limits = limits}).redirect, std::nullopt);
}

TEST(LibraryHtml, EachBoundIsTestedAtItsEdge)
{
    struct BoundCase
    {
        HtmlBound bound;
        std::string within;
        std::string over;
    };
    const auto repeated = [](std::string_view text, std::size_t count)
    {
        std::string all;
        for (std::size_t k = 0; k < count; ++k)
        {
            all += text;
        }
        return all;
    };
    const HtmlLimits defaults;
    const std::vector<BoundCase> cases = {
        {.bound = HtmlBound::Nesting,
         .within = repeated("<div>", defaults.maxNesting) + "<br><img src=a.png>x",
         .over = repeated("<div>", defaults.maxNesting + 1) + "x"},
        {.bound = HtmlBound::Elements,
         .within = repeated("<br>", defaults.maxElements),
         .over = repeated("<br>", defaults.maxElements + 1)},
        {.bound = HtmlBound::TableCells,
         .within = "<table><tr>" + repeated("<td>", defaults.maxTableCells),
         .over = "<table><tr>" + repeated("<td>", defaults.maxTableCells + 1)},
        {.bound = HtmlBound::TableCells,
         .within = "<table><tr><td colspan=50 rowspan=100>",
         .over = "<table><tr><td colspan=50 rowspan=100><td>"},
        // Qt lays out every row as wide as the widest, so one wide row makes every row count (the review's case).
        {.bound = HtmlBound::TableCells,
         .within = "<table><tr><td colspan=1000></td></tr>" + repeated("<tr><td>x", 4),
         .over = "<table><tr><td colspan=1000></td></tr>" + repeated("<tr><td>x", 5)},
        {.bound = HtmlBound::TableCells,
         .within = "<table><tr>" + repeated("<td>", 1000) + repeated("<tr><td>", 4),
         .over = "<table><tr>" + repeated("<td>", 1000) + repeated("<tr><td>", 5)},
        // A row span keeps its columns from the next rows' cells, which Qt places after them (Copilot's case).
        {.bound = HtmlBound::TableCells,
         .within = "<table>" + repeated("<tr><td rowspan=51>", 50),
         .over = "<table>" + repeated("<tr><td rowspan=51>", 51)},
        // Tables one after the other, and nested ones, add their grids.
        {.bound = HtmlBound::TableCells,
         .within = repeated("<table><tr>" + repeated("<td>", 1000) + "</table>", 5),
         .over = repeated("<table><tr>" + repeated("<td>", 1000) + "</table>", 5) + "<table><tr><td>"},
        {.bound = HtmlBound::TableCells,
         .within = "<table><tr><td>" + repeated("<td>", 4998) + "<table><tr><td>x</table>",
         .over = "<table><tr><td>" + repeated("<td>", 4998) + "<table><tr><td><td>x</table>"},
        {.bound = HtmlBound::Bytes, .within = std::string(defaults.maxBytes, 'x'), .over = std::string(defaults.maxBytes + 1, 'x')},
    };
    for (const auto& testCase : cases)
    {
        SCOPED_TRACE(static_cast<int>(testCase.bound));
        EXPECT_EQ(library::sanitizeHtml(testCase.within).exceeded, std::nullopt);
        EXPECT_EQ(library::sanitizeHtml(testCase.over).exceeded, testCase.bound);
    }
    // The implied row counts as an element.
    HtmlLimits three;
    three.maxElements = 3;
    EXPECT_EQ(library::sanitizeHtml("<table><td>x", {.limits = three}).exceeded, std::nullopt);
    three.maxElements = 2;
    EXPECT_EQ(library::sanitizeHtml("<table><td>x", {.limits = three}).exceeded, HtmlBound::Elements);
}

TEST(LibraryHtml, APageOverABoundIsItsTextAlone)
{
    HtmlLimits limits;
    limits.maxElements = 2;
    const auto result = library::sanitizeHtml("<h1>T</h1><p>a <b>b</b></p>c<ul><li>d<li>e</ul><img alt=\"i<\" src=x.png>"
                                              "<script>s</script><a href=y>f</a><br>g<div>h</div>",
                                              {.limits = limits});
    EXPECT_EQ(result.exceeded, HtmlBound::Elements);
    EXPECT_EQ(result.html, "<p>T</p><p>a b</p><p>c</p><p>d</p><p>e</p><p>i&lt;f</p><p>g</p><p>h</p>");
    EXPECT_TRUE(result.references.empty());

    // The open elements are still followed, so the end tag of one open around a dropped element ends it.
    limits.maxElements = 1;
    EXPECT_EQ(library::sanitizeHtml("<h1>T</h1><div><button>Go</div><p>rest</p>", {.limits = limits}).html, "<p>T</p><p>rest</p>");
}

TEST(LibraryHtml, CancellationIsPolledEvery64KiB)
{
    const auto always = []
    {
        return true;
    };
    EXPECT_EQ(library::sanitizeHtml("<p>x</p>", {.cancelled = always}), SanitizedHtml{.cancelled = true});
    EXPECT_EQ(library::readPageInfo("<title>x</title>", {.cancelled = always}), PageInfo{.cancelled = true});

    const std::string page(library::limits::MAX_HTML_BYTES, 'x');
    std::size_t polls = 0;
    const auto counting = [&polls]
    {
        ++polls;
        return false;
    };
    EXPECT_FALSE(library::sanitizeHtml(page, {.cancelled = counting}).cancelled);
    // The page is read once, polled every 64 KiB; the tokenizer polls between tokens.
    EXPECT_GE(polls, library::limits::MAX_HTML_BYTES / (std::uint64_t{64} * 1024));

    for (const std::size_t stopAt : {1U, 5U, 16U, 17U})
    {
        std::size_t asked = 0;
        const auto later = [&asked, stopAt]
        {
            return ++asked >= stopAt;
        };
        const auto many = "<p>" + std::string(library::limits::MAX_HTML_BYTES - 3, 'y');
        EXPECT_TRUE(library::sanitizeHtml(many, {.cancelled = later}).cancelled) << stopAt;
        asked = 0;
        EXPECT_TRUE(library::readPageInfo(many, {.cancelled = later}).cancelled) << stopAt;
    }
}

// Seeds and random pages, checked by a validator written without the sanitizer's code.

struct Validation
{
    std::string error{};
    std::vector<HtmlReference> references{};
};

[[nodiscard]] bool validUtf8(std::string_view text)
{
    for (std::size_t at = 0; at < text.size();)
    {
        const auto lead = static_cast<unsigned char>(text[at]);
        std::size_t length = lead < 0x80                    ? 1
                             : lead >= 0xC2 && lead <= 0xDF ? 2
                             : lead >= 0xE0 && lead <= 0xEF ? 3
                             : lead >= 0xF0 && lead <= 0xF4 ? 4
                                                            : 0;
        if (length == 0 || at + length > text.size())
        {
            return false;
        }
        std::uint32_t value = length == 1 ? lead : lead & (0xFFU >> (length + 1));
        for (std::size_t k = 1; k < length; ++k)
        {
            const auto next = static_cast<unsigned char>(text[at + k]);
            if ((next & 0xC0U) != 0x80U)
            {
                return false;
            }
            value = (value << 6U) | (next & 0x3FU);
        }
        constexpr std::array<std::uint32_t, 5> SMALLEST{0, 0, 0x80, 0x800, 0x10000};
        if (value < SMALLEST.at(length) || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF) ||
            (value < 0x20 && value != '\t' && value != '\n' && value != '\f') || (value >= 0x7F && value <= 0x9F))
        {
            return false;
        }
        at += length;
    }
    return true;
}

[[nodiscard]] std::string unescaped(std::string_view text, std::string& error)
{
    std::string plain;
    for (std::size_t at = 0; at < text.size(); ++at)
    {
        if (text[at] == '<' || text[at] == '>' || text[at] == '"')
        {
            error = "a raw " + std::string(1, text[at]);
            return plain;
        }
        if (text[at] != '&')
        {
            plain.push_back(text[at]);
            continue;
        }
        bool known = false;
        for (const auto& [reference, character] :
             {std::pair{"&amp;"sv, '&'}, std::pair{"&lt;"sv, '<'}, std::pair{"&gt;"sv, '>'}, std::pair{"&quot;"sv, '"'}})
        {
            if (text.substr(at).starts_with(reference))
            {
                plain.push_back(character);
                at += reference.size() - 1;
                known = true;
                break;
            }
        }
        if (!known)
        {
            error = "a bare &";
            return plain;
        }
    }
    return plain;
}

/// Checks that `html` uses only the allowlist of html.hpp, balanced, within `limits`, and lists its references.
[[nodiscard]] Validation validate(std::string_view html, const HtmlLimits& limits)
{
    Validation result;
    if (!validUtf8(html))
    {
        result.error = "not valid text";
        return result;
    }
    const auto allowedAttributes = [](std::string_view element) -> std::vector<std::string_view>
    {
        static const std::vector<std::pair<std::string_view, std::vector<std::string_view>>> elements = {
            {"a", {"href"}},
            {"img", {"src", "alt", "width", "height"}},
            {"td", {"colspan", "rowspan"}},
            {"th", {"colspan", "rowspan"}},
            {"h1", {}},
            {"h2", {}},
            {"h3", {}},
            {"h4", {}},
            {"h5", {}},
            {"h6", {}},
            {"p", {}},
            {"div", {}},
            {"br", {}},
            {"hr", {}},
            {"ul", {}},
            {"ol", {}},
            {"li", {}},
            {"dl", {}},
            {"dt", {}},
            {"dd", {}},
            {"blockquote", {}},
            {"pre", {}},
            {"em", {}},
            {"strong", {}},
            {"b", {}},
            {"i", {}},
            {"u", {}},
            {"sub", {}},
            {"sup", {}},
            {"code", {}},
            {"tt", {}},
            {"table", {}},
            {"caption", {}},
            {"thead", {}},
            {"tbody", {}},
            {"tfoot", {}},
            {"tr", {}}};
        const auto found = std::ranges::find(elements, element, &std::pair<std::string_view, std::vector<std::string_view>>::first);
        if (found == elements.end())
        {
            return {"-"};
        }
        auto names = found->second;
        names.emplace_back("dir");
        names.emplace_back("lang");
        return names;
    };
    std::vector<std::string> open;
    std::size_t elements = 0;
    // Each open table as Qt lays it out: rows, rows reached by row spans, the current row's width, the widest row.
    // Columns a row span covers are recorded per (row, column) cell, and a new cell starts at the first free one.
    struct Grid
    {
        std::uint64_t rows = 0;
        std::uint64_t reached = 0;
        std::uint64_t width = 0;
        std::uint64_t widest = 0;
        std::set<std::pair<std::uint64_t, std::uint64_t>> covered;
    };
    std::vector<Grid> tables;
    std::uint64_t closedCells = 0;
    const auto cells = [&]
    {
        auto all = closedCells;
        for (const auto& table : tables)
        {
            all += std::max(table.rows, table.reached) * table.widest;
        }
        return all;
    };
    std::size_t at = 0;
    while (at < html.size())
    {
        if (html[at] != '<')
        {
            const auto end = std::min(html.find('<', at), html.size());
            static_cast<void>(unescaped(html.substr(at, end - at), result.error));
            if (!result.error.empty())
            {
                return result;
            }
            at = end;
            continue;
        }
        const bool closing = html.substr(at).starts_with("</");
        at += closing ? 2 : 1;
        std::string name;
        while (at < html.size() && ((html[at] >= 'a' && html[at] <= 'z') || (html[at] >= '0' && html[at] <= '9')))
        {
            name.push_back(html[at++]);
        }
        const auto allowed = allowedAttributes(name);
        if (allowed == std::vector<std::string_view>{"-"})
        {
            result.error = "the element <" + name + ">";
            return result;
        }
        const bool isVoid = name == "br" || name == "hr" || name == "img";
        if (closing)
        {
            if (at >= html.size() || html[at] != '>' || open.empty() || open.back() != name || isVoid)
            {
                result.error = "an unbalanced </" + name + ">";
                return result;
            }
            open.pop_back();
            if (name == "table")
            {
                closedCells += std::max(tables.back().rows, tables.back().reached) * tables.back().widest;
                tables.pop_back();
            }
            ++at;
            continue;
        }
        std::vector<std::string> seen;
        std::uint64_t columns = 1;
        std::uint64_t rows = 1;
        while (at < html.size() && html[at] == ' ')
        {
            ++at;
            std::string attribute;
            while (at < html.size() && html[at] >= 'a' && html[at] <= 'z')
            {
                attribute.push_back(html[at++]);
            }
            if (!html.substr(at).starts_with("=\"") || std::ranges::find(allowed, attribute) == allowed.end() ||
                std::ranges::find(seen, attribute) != seen.end())
            {
                result.error = std::format("the attribute {} of <{}>", attribute, name);
                return result;
            }
            seen.push_back(attribute);
            at += 2;
            const auto close = html.find('"', at);
            if (close == std::string_view::npos)
            {
                result.error = "an unclosed value";
                return result;
            }
            const auto value = unescaped(html.substr(at, close - at), result.error);
            if (!result.error.empty())
            {
                return result;
            }
            at = close + 1;
            const auto number = [&value]() -> std::uint64_t
            {
                if (value.empty() || value.size() > 6 || !std::ranges::all_of(value, [](char c) { return c >= '0' && c <= '9'; }) ||
                    value[0] == '0')
                {
                    return 0;
                }
                return std::stoull(value);
            };
            bool valid = true;
            if (attribute == "dir")
            {
                valid = value == "ltr" || value == "rtl" || value == "auto";
            }
            else if (attribute == "lang")
            {
                valid = !value.empty() && value.size() <= 35 && value.front() != '-' && value.back() != '-' && !value.contains("--") &&
                        std::ranges::all_of(value, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '-'; });
            }
            else if (attribute == "width" || attribute == "height")
            {
                valid = number() >= 1 && number() <= library::limits::MAX_IMAGE_DIMENSION;
            }
            else if (attribute == "colspan")
            {
                columns = number();
                valid = columns >= 2 && columns <= 1000;
            }
            else if (attribute == "rowspan")
            {
                rows = number();
                valid = rows >= 2 && rows <= 65534;
            }
            else if (attribute == "href" || attribute == "src")
            {
                const auto colon = value.find(':');
                const auto scheme = colon == std::string::npos ? std::string() : value.substr(0, colon);
                const bool hasScheme =
                    !scheme.empty() && std::isalpha(static_cast<unsigned char>(scheme[0])) != 0 &&
                    std::ranges::all_of(scheme,
                                        [](char c)
                                        { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '+' || c == '-' || c == '.'; });
                std::string lowered = scheme;
                std::ranges::transform(
                    lowered, lowered.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
                valid = !value.empty() && value.size() <= library::limits::MAX_TARGET_BYTES &&
                        static_cast<unsigned char>(value.front()) > 0x20 && static_cast<unsigned char>(value.back()) > 0x20 &&
                        !value.contains('\t') && !value.contains('\n') && (!hasScheme || lowered == "http" || lowered == "https");
                result.references.push_back(
                    {.kind = attribute == "href" ? HtmlReferenceKind::Link : HtmlReferenceKind::Image, .target = value});
            }
            if (!valid)
            {
                result.error = std::format("the value {} of {}", value, attribute);
                return result;
            }
        }
        if ((name == "a" || name == "img") && std::ranges::find(seen, name == "a" ? "href" : "src") == seen.end())
        {
            result.error = "<" + name + "> without its target";
            return result;
        }
        if (at >= html.size() || html[at] != '>')
        {
            result.error = "an unclosed <" + name + ">";
            return result;
        }
        ++at;
        if (name == "table")
        {
            tables.emplace_back();
        }
        else if (name == "tr")
        {
            ++tables.back().rows;
            tables.back().width = 0;
        }
        else if (name == "td" || name == "th")
        {
            auto& table = tables.back();
            const auto row = table.rows - 1;
            while (table.covered.contains({row, table.width}))
            {
                ++table.width;
            }
            for (std::uint64_t r = row; r < row + rows; ++r)
            {
                for (std::uint64_t c = table.width; c < table.width + columns; ++c)
                {
                    table.covered.insert({r, c});
                }
            }
            table.width += columns;
            table.widest = std::max(table.widest, table.width);
            table.reached = std::max(table.reached, row + rows);
        }
        if (++elements > limits.maxElements || cells() > limits.maxTableCells)
        {
            result.error = "too many elements or cells";
            return result;
        }
        if (!isVoid)
        {
            open.push_back(name);
            if (open.size() > limits.maxNesting)
            {
                result.error = "too deep";
                return result;
            }
            if (name == "a" && std::ranges::count(open, "a") > 1)
            {
                result.error = "a link in a link";
                return result;
            }
        }
    }
    if (!open.empty())
    {
        result.error = "<" + open.back() + "> left open";
    }
    return result;
}

/// Checks every invariant of a sanitized page.
void expectSane(std::string_view page, const HtmlLimits& limits, std::string_view label)
{
    const auto result = library::sanitizeHtml(page, {.limits = limits});
    ASSERT_FALSE(result.cancelled) << label;
    EXPECT_EQ(library::sanitizeHtml(page, {.limits = limits}), result) << label;
    EXPECT_LE(result.html.size(), 8 * std::min(page.size(), limits.maxBytes) + 16) << label;
    if (result.exceeded)
    {
        // Text alone: paragraphs without attributes.
        EXPECT_TRUE(result.references.empty()) << label;
        HtmlLimits paragraphs;
        const auto check = validate(result.html, paragraphs);
        EXPECT_EQ(check.error, "") << label << "\n" << result.html;
        std::string withoutParagraphs = result.html;
        for (const auto tag : {"<p>"sv, "</p>"sv})
        {
            for (auto found = withoutParagraphs.find(tag); found != std::string::npos; found = withoutParagraphs.find(tag))
            {
                withoutParagraphs.erase(found, tag.size());
            }
        }
        EXPECT_EQ(withoutParagraphs.find('<'), std::string::npos) << label;
        return;
    }
    const auto check = validate(result.html, limits);
    ASSERT_EQ(check.error, "") << label << "\npage: " << page << "\nhtml: " << result.html;
    EXPECT_EQ(check.references, result.references) << label;
    // Sanitizing again changes nothing.
    EXPECT_EQ(library::sanitizeHtml(result.html).html, result.html) << label << "\npage: " << page;
    // The readers accept the same page.
    const auto info = library::readPageInfo(page, {.limits = limits});
    if (info.title)
    {
        EXPECT_TRUE(validUtf8(*info.title)) << label;
        EXPECT_FALSE(info.title->empty());
    }
}

/// A fixed sequence of numbers, the same on every platform (the standard distributions are not).
class Dice
{
  public:
    explicit Dice(std::uint32_t seed) : m_Engine(seed)
    {}

    [[nodiscard]] std::size_t below(std::size_t bound)
    {
        return m_Engine() % bound;
    }

  private:
    std::mt19937 m_Engine;
};

constexpr auto PIECES = std::to_array<std::string_view>({
    "<p>",
    "</p>",
    "<div>",
    "</div>",
    "<b>",
    "</b>",
    "<i>",
    "<a href=\"x.html\">",
    "<a href='javascript:x'>",
    "<a href=https://e.org/>",
    "</a>",
    R"(<img src="i.png" alt="A" width="5000">)",
    "<img src=javascript:x alt=b>",
    "<img src=i.png>",
    "<ul>",
    "<li>",
    "</li>",
    "</ul>",
    "<ol>",
    "</ol>",
    "<dl>",
    "<dt>",
    "<dd>",
    "</dl>",
    "<table>",
    "</table>",
    "<tr>",
    "</tr>",
    "<td colspan=3>",
    "<th rowspan=2>",
    "<td>",
    "</td>",
    "<thead>",
    "<tbody>",
    "<tfoot>",
    "</tbody>",
    "<caption>",
    "<script>",
    "</script>",
    "<style>",
    "</style>",
    "<title>",
    "</title>",
    "<textarea>",
    "</textarea>",
    "<svg>",
    "</svg>",
    "<svg/>",
    "<object>",
    "</object>",
    "<iframe>",
    "</iframe>",
    "<!--",
    "-->",
    "--!>",
    "<!-->",
    "<!DOCTYPE x>",
    "<?x?>",
    "</ >",
    "<",
    ">",
    "</",
    "&",
    "&amp;",
    "&#",
    "&#x41;",
    "&#0;",
    "&#x9F;",
    "&eacute;",
    "&lt",
    "\"",
    "'",
    "=",
    " ",
    "\n",
    "\t",
    "\r",
    "x",
    "yz",
    "\xC3\xA9",
    "\xE2\x82\xAC",
    "\xFF",
    "\xC3",
    "\0"sv,
    "\x01",
    "\xC2\x85",
    "<p dir=rtl lang=en>",
    "<span>",
    "</span>",
    "<center>",
    "</center>",
    "<br>",
    "<hr>",
    "<pre>",
    "</pre>",
    "<meta name=a content=b>",
    "<!--redirect:r-->",
    "<h1>",
    "</h1>",
    "<blockquote>",
    "</blockquote>",
    "<sub>",
    "<u>",
    "<P CLASS=x>",
    "<a",
    "<td colspan=",
    "<x-y>",
    "</x-y>",
    "<noscript>",
    "</noscript>",
    "<form>",
    "<input>",
    "<select>",
    "</select>",
    "<option>",
});

[[nodiscard]] std::string randomPage(Dice& dice, std::size_t pieces)
{
    std::string page;
    for (std::size_t k = 0; k < pieces; ++k)
    {
        page += PIECES.at(dice.below(PIECES.size()));
    }
    return page;
}

/// The page with a few random edits: pieces inserted, ranges deleted or repeated.
[[nodiscard]] std::string mutated(std::string page, Dice& dice)
{
    const auto edits = 1 + dice.below(8);
    for (std::size_t k = 0; k < edits; ++k)
    {
        const auto at = dice.below(page.size() + 1);
        switch (dice.below(3))
        {
        case 0:
            page.insert(at, PIECES.at(dice.below(PIECES.size())));
            break;
        case 1:
            page.erase(at, dice.below(64));
            break;
        default:
            page.insert(at, page.substr(at, dice.below(64)));
            break;
        }
    }
    return page;
}

[[nodiscard]] HtmlLimits tightLimits()
{
    HtmlLimits limits;
    limits.maxBytes = 300;
    limits.maxNesting = 4;
    limits.maxElements = 12;
    limits.maxTableCells = 6;
    return limits;
}

constexpr std::array SEEDS{"osp-generated.html"sv, "hostile-vectors.html"sv, "malformed.html"sv, "tables.html"sv};

TEST(LibraryHtml, SeedPagesAreSanitized)
{
    for (const auto name : SEEDS)
    {
        expectSane(fixture(name), {}, name);
    }
    const auto osp = library::sanitizeHtml(fixture("osp-generated.html"));
    EXPECT_EQ(osp.references, (std::vector{image("falling_ball_thumbnail.png"), link("https://physlets.org/tracker/")}));

    const auto hostile = library::sanitizeHtml(fixture("hostile-vectors.html"));
    EXPECT_EQ(hostile.references, (std::vector{image("x.png"), link("https://example.org/ok"), link("pages/ok.html")}));
    for (const auto* never : {"<script", "<style", "<iframe", "<object", "<svg",        "<form",     "<base", "<meta", "<link", "<input",
                              "onerror", "onload", "onclick", "style=",  "javascript:", "vbscript:", "data:", "file:", "jar:",  "inside"})
    {
        EXPECT_FALSE(hostile.html.contains(never)) << never << "\n" << hostile.html;
    }
    for (const auto* kept : {"script image", "data image", "leading space", "all references", "form text", "<p>after</p>"})
    {
        EXPECT_TRUE(hostile.html.contains(kept)) << kept;
    }
}

TEST(LibraryHtml, RandomPagesKeepEveryInvariant)
{
    Dice dice(20261211);
    for (int round = 0; round < 3000; ++round)
    {
        const auto page = randomPage(dice, dice.below(60));
        expectSane(page, {}, "default");
        expectSane(page, tightLimits(), "tight");
        if (HasFatalFailure())
        {
            return;
        }
    }
}

TEST(LibraryHtml, MutatedSeedPagesKeepEveryInvariant)
{
    Dice dice(20261212);
    for (const auto name : SEEDS)
    {
        const auto seed = fixture(name);
        for (int round = 0; round < 300; ++round)
        {
            const auto page = mutated(seed, dice);
            expectSane(page, {}, name);
            expectSane(page, tightLimits(), name);
            if (HasFatalFailure())
            {
                return;
            }
        }
    }
}

TEST(LibraryHtml, WorstCasePagesFinish)
{
    // Pages of the largest size built to make a careless tokenizer quadratic or deep; each must finish and stay
    // within its bounds. Their time shows in the test's duration.
    const auto filled = [](std::string_view head, std::string_view unit)
    {
        std::string page(head);
        while (page.size() + unit.size() <= library::limits::MAX_HTML_BYTES)
        {
            page += unit;
        }
        return page;
    };
    for (const auto& page : {filled("", "<!---->"),
                             filled("", "<!--"),
                             filled("", "<!-- -- --"),
                             filled("<a ", "a "),
                             filled("<p title='", "x"),
                             filled("", "&#x"),
                             filled("", "<"),
                             filled("", "</"),
                             filled("", "<div>"),
                             filled("<table><tr>", "<td>"),
                             filled("<script>", "</scrip"),
                             filled("<p ", "x=1 "),
                             filled("", "<p><b>"),
                             filled("", "<ul><li>"),
                             filled("", "&"),
                             filled("", "<object>"),
                             filled("", "<a href=a>"),
                             filled("", "\xFF"),
                             filled("<title>", "&amp;")})
    {
        const auto result = library::sanitizeHtml(page);
        EXPECT_FALSE(result.cancelled);
        static_cast<void>(library::readPageInfo(page));
        if (!result.exceeded)
        {
            EXPECT_EQ(validate(result.html, {}).error, "") << page.substr(0, 20);
        }
    }
}

} // namespace
