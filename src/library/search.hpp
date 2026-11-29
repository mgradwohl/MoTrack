#pragma once

#include "library/resource.hpp"
#include "osp/expected.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/// The Library Browser's search grammar and its evaluation (slice I6.3 of docs/library-browser.md, §7). Pure
/// rules: no Qt, no I/O, no network, and no exception for malformed input. docs/library-collections.md has the
/// summary; the reference facts below were read from OSP's `LibraryBrowser.java` at the `swingJS` tip
/// [`d49c6ec`](https://github.com/OpenSourcePhysics/osp/blob/d49c6ecf41f48dc53fa85af1806241b46f7a90b4/src/org/opensourcephysics/tools/LibraryBrowser.java#L3448-L3961)
/// (`LibrarySearchWorker`, lines 3448-3961; identical at `9457a54`, four lines further down) and at Tracker
/// 6.3.5's
/// [`d56207b`](https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L2724-L3046)
/// (lines 2724-3046).
///
/// **Grammar** (the tip's, U20). Only the space character separates; the query is first trimmed as Java's
/// `String.trim` does (every leading and trailing character <= U+0020), and a blank query is not a search.
///
///     query       = [ disjunction ]
///     disjunction = conjunction { OR conjunction }
///     conjunction = negation { [ AND ] negation }      (AND may be left out only before NOT: `a NOT b`)
///     negation    = { NOT } primary
///     primary     = "(" disjunction ")" | quoted | phrase
///     OR          = "OR" | "|"        AND = "AND" | "&"        NOT = "NOT" | "!"
///     quoted      = '"' { any character except '"' } '"'
///     phrase      = word { spaces word }
///     word        = one or more characters other than space ( ) & | ! " that do not spell AND, OR or NOT
///
/// `NOT` binds tighter than `AND`, and `AND` tighter than `OR` (the tip's operator ranks, lines 3641-3646 and
/// `doOrPushOp`, 3826-3850). The operator words are recognized in any ASCII case (`parse`, 3747-3771). A phrase
/// is the query text from its first word to its last, inner spaces included (3737-3785), and a quoted term is
/// the text between the quotes (3670-3687); neither has an escape, so a term never contains `"`. An empty
/// quoted term matches nothing (`searchCollectionText`, 3929-3932).
///
/// **Matching** is not decided here: evaluation asks a caller's predicate whether a record contains a term.
/// Tracker lowers both sides with `String.toLowerCase()` and tests `contains` on the name, the display name
/// (tip only), the type name and each metadata value (`searchAddResource`, 3557-3584; 6.3.5's
/// `searchResourceFor`, 2892-2917). `searchResources` walks those fields for a `Resource` tree and takes the
/// folding as a function; see `SearchTextFold` for how the default differs from Java.
///
/// **Deliberate differences from the tip's parser.** Each is a defect of its hand-written scanner, not grammar;
/// tests/library_search_test.cpp holds the reference's result beside MoTrack's for each.
/// - A last term of one character is dropped, so `a`, `x AND b` and `(a)` find nothing (the end-of-text test
///   runs only from a word's second character, 3737-3744). MoTrack keeps the term.
/// - A query that starts with the letters of an operator is read as that operator: `android` is a syntax error
///   and `notebook` means `NOT ebook` (`checkOp` accepts any text after an operator at offset 0, 3914). MoTrack
///   takes an operator word only when the whole word is AND, OR or NOT, also before `)` or `"`.
/// - The character after a closing quote is skipped, so `("a")` is unbalanced (3676). MoTrack reads it.
/// - `&`, `|`, `!` or `(` directly after a word (`a&b`) is an error or joins the text (3689-3709). In MoTrack
///   they are operators wherever they stand outside quotes.
/// - Operator words are looked up in `search.toUpperCase()` at the offsets of `search` (3667, 3911), so after a
///   character whose upper case is longer (`ß`) they are no longer found. MoTrack compares ASCII letters only.
/// - Operands without an operator (`"a" b`, `(a) b`) and a dangling operator (`a AND`) pass the tip's syntax
///   check and then fail in evaluation, which looks like "not found" (`doOp`, 3858-3908). MoTrack reports all
///   of them as syntax errors with a position.
///
/// **Differences between 6.3.5 and the tip** (MoTrack follows the tip, §7). 6.3.5 knows only ` AND ` and ` OR `
/// in upper case with the spaces, and parentheses (114-117); `NOT`, `&`, `|`, `!`, lower-case operators and
/// quotes are literal text there. It applies mixed operators from left to right (`searchCollectionFor`,
/// 2841-2857), so `a OR b AND c` is `(a OR b) AND c`. A matching collection is itself a result and its
/// records are not (2860-2864), where the tip, and MoTrack, count the collection's records as matching.
namespace motrack::library
{

/// Bounds of a query. The design's limits table (§4) gives only the number of listed results; the others are
/// fixed here so that parsing, printing and evaluation use bounded stack and time.
inline constexpr std::size_t MAX_SEARCH_QUERY_BYTES = 4096;
/// Terms (phrases and quoted terms) in one query.
inline constexpr std::size_t MAX_SEARCH_TERMS = 64;
/// Open parentheses and enclosing `NOT` operators at any point. The expression tree is then at most
/// 2 * MAX_SEARCH_NESTING + 3 levels deep, which bounds the recursion of the parser, the printer and the
/// evaluator.
inline constexpr std::size_t MAX_SEARCH_NESTING = 32;
/// "5,000 results shown; the rest counted" (docs/library-browser.md §4, Limits).
inline constexpr std::size_t MAX_SEARCH_RESULTS_LISTED = 5000;

/// Why a query is not a search expression. The interface translates the code; the model has no message text.
enum class SearchSyntaxErrorCode : std::uint8_t
{
    QueryTooLong,                ///< More than `MAX_SEARCH_QUERY_BYTES`; the offset is the limit.
    UnterminatedQuote,           ///< A `"` without its closing quote; the offset is the opening quote.
    UnclosedParenthesis,         ///< A `(` without its `)`; the offset is the innermost such `(`.
    UnmatchedClosingParenthesis, ///< A `)` with no open `(`; the offset is that `)`.
    MissingOperand,              ///< A term or `(` was expected: `a AND`, `OR b`, `()`, `NOT`; the offset is what stands there.
    MissingOperator,             ///< A term or `(` follows an operand without an operator: `"a" b`, `(a) b`, `a (b)`.
    TooManyTerms,                ///< More than `MAX_SEARCH_TERMS`; the offset is the first term over the limit.
    NestedTooDeeply,             ///< More than `MAX_SEARCH_NESTING`; the offset is the `(` or `NOT` over the limit.
};

struct SearchSyntaxError
{
    SearchSyntaxErrorCode code = SearchSyntaxErrorCode::MissingOperand;
    /// Byte offset into the text given to `parseSearchQuery` (before trimming), at most its size. The error met
    /// first when reading from the left is reported; a parenthesis that never closes is known only at the end. A
    /// problem found at the end of the query has the offset just after its last character that is not trimmed.
    std::size_t offset = 0;

    friend bool operator==(const SearchSyntaxError&, const SearchSyntaxError&) = default;
};

enum class SearchOperator : std::uint8_t
{
    Term, ///< A phrase or quoted term; `text` holds it and there are no operands.
    Not,  ///< Exactly one operand.
    And,  ///< Two or more operands, in query order. `a AND b AND c` is one node; parentheses nest.
    Or,   ///< Two or more operands, in query order.
};

/// One node of a parsed query.
struct SearchExpression
{
    SearchOperator op = SearchOperator::Term;
    std::string text{}; ///< Term only: the term as written (UTF-8 when the query was), without quotes.
    std::vector<SearchExpression> operands{};

    friend bool operator==(const SearchExpression&, const SearchExpression&) = default;
};

/// Says whether the record being tested contains `term` (never empty). The caller decides which text is
/// searched and how case is folded. An empty function matches nothing.
using SearchTermPredicate = std::function<bool(std::string_view term)>;

class SearchQuery;

/// Parses `text` in time linear in its size. Precondition for UTF-8 terms: `text` is UTF-8; the parser splits
/// only at ASCII characters, so every term is then valid UTF-8, and any other byte sequence is still read
/// safely with its bytes kept.
[[nodiscard]] osp::Expected<SearchQuery, SearchSyntaxError> parseSearchQuery(std::string_view text);

/// A parsed query: an immutable expression within the bounds above, or blank. Only `parseSearchQuery` makes a
/// query that is not blank, so every function that takes one has bounded recursion.
class SearchQuery
{
  public:
    /// The blank query, which Tracker does not search for (`doSearch`, 6.3.5 lines 2002-2005) and which matches
    /// no record.
    SearchQuery() = default;
    SearchQuery(const SearchQuery&) = default;
    SearchQuery& operator=(const SearchQuery&) = default;
    /// Moving leaves the other query blank. A moved-from optional still holds a value, whose operands are gone.
    SearchQuery(SearchQuery&& other) noexcept : m_Root(std::exchange(other.m_Root, std::nullopt))
    {}
    SearchQuery& operator=(SearchQuery&& other) noexcept
    {
        m_Root = std::exchange(other.m_Root, std::nullopt);
        return *this;
    }
    ~SearchQuery() = default;

    [[nodiscard]] bool blank() const noexcept
    {
        return !m_Root.has_value();
    }
    /// The root of the expression; nullptr for the blank query. Valid while the query lives.
    [[nodiscard]] const SearchExpression* expression() const noexcept
    {
        return m_Root ? &*m_Root : nullptr;
    }
    /// Evaluates the query for one record. `containsTerm` is called for terms in query order until the result
    /// is known (`AND` and `OR` stop early) and never for an empty term, which matches nothing.
    [[nodiscard]] bool matches(const SearchTermPredicate& containsTerm) const;

    friend bool operator==(const SearchQuery&, const SearchQuery&) = default;

  private:
    explicit SearchQuery(SearchExpression root) : m_Root(std::move(root))
    {}
    friend osp::Expected<SearchQuery, SearchSyntaxError> parseSearchQuery(std::string_view text);

    std::optional<SearchExpression> m_Root{};
};

/// The query in canonical spelling: every term quoted, `AND`, `OR` and `NOT` in upper case, single spaces and
/// only the parentheses the structure needs; "" for the blank query. Parsing the result gives an equal query,
/// unless it is longer than `MAX_SEARCH_QUERY_BYTES`: the quotes and the longer operators can make it so.
[[nodiscard]] std::string formatSearchQuery(const SearchQuery& query);

/// Normalizes text for comparison. `searchResources` applies it once to each term and once to each searched
/// field and then tests for a substring byte by byte, which for valid UTF-8 is Java's `String.contains` on
/// UTF-16 (a match can neither start nor end inside a character).
///
/// The default is `asciiLower`. It equals Tracker's `toLowerCase()` when neither text has a cased character
/// outside ASCII. Java also lowers other letters (`É`, `Σ`, the Kelvin sign U+212A to `k`) and does so with the
/// user's locale, so under Turkish settings `I` becomes `ı` there and "TITLE" no longer finds "title". With the
/// default, "é" does not find "É". motrack_library has no Unicode tables (docs/library-browser.md §3): the
/// Library Browser's service passes a Unicode, locale-independent folding here.
using SearchTextFold = std::function<std::string(std::string_view text)>;

struct SearchOptions
{
    SearchTextFold fold{}; ///< Empty: `asciiLower`. A term that folds to "" matches nothing.
    /// The tip's `displayName` of the root (`LibraryResource.getTitle`: the tab title of a collection without
    /// a name), searched after the root's name. Empty: none.
    std::string_view rootDisplayName{};
    std::size_t maxListed = MAX_SEARCH_RESULTS_LISTED;
    /// Polled before each resource is tested. When it returns true the walk stops and the result says so.
    std::function<bool()> cancelled{};
};

/// Where a resource is in its tree: the child index at each level from the root; empty for the root itself.
using ResourcePath = std::vector<std::size_t>;

struct SearchMatches
{
    /// The first `maxListed` matching records in document order: a depth-first walk that visits a collection's
    /// children in their stored order.
    std::vector<ResourcePath> listed{};
    /// The number of matching records, each counted once, listed or not.
    std::size_t total = 0;
    bool cancelled = false; ///< The walk stopped early; `listed` and `total` cover the part that was visited.

    friend bool operator==(const SearchMatches&, const SearchMatches&) = default;
};

/// Searches one tree. A *record* is a resource that is not a collection; collections are never results.
///
/// A record contains a term when the term is a substring, after folding, of its name, its type name
/// (`resourceTypeName(effectiveType)`: "Tracker", "Video", "Unknown", ...) or one of its metadata values, or
/// when an enclosing collection contains the term the same way (with type name "Collection"): at the tip a
/// matching collection selects everything inside it (`searchCollectionText`, lines 3926-3949). The query's
/// operators then apply per record, so `NOT x` selects the records that do not contain x.
///
/// Each matching record is listed and counted exactly once, wherever it is nested (MoTrack #418). The tip
/// also puts the matching collections and every collection nested in them into the result set through an
/// empty `if` (`addWithAllChildren`, 3951-3961), counts them in the result's name and lists a nested record
/// under each of them again.
///
/// Records are identified by position, so two entries of one collection that describe the same file are two
/// results. Merging several targets, where the same record can occur again, and ordering across them belong to
/// the search service (I6.13).
[[nodiscard]] SearchMatches searchResources(const SearchQuery& query, const Resource& root, const SearchOptions& options = {});

/// The resource at `path`, or nullptr when the path leaves the tree.
[[nodiscard]] const Resource* resourceAt(const Resource& root, std::span<const std::size_t> path) noexcept;

} // namespace motrack::library
