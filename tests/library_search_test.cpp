#include "library/resource.hpp"
#include "library/search.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

/// Tests of the Library Browser's search grammar (slice I6.3). The reference values marked "6.3.5" and "tip" are
/// what OSP's own code returns: its search methods were copied line for line from `LibraryBrowser.java` at
/// d56207b (Tracker 6.3.5, lines 2814-3046) and at the swingJS tip d49c6ec (lines 3557-3961) into a standalone
/// Java program with a minimal resource class, and run on the fixtures below with JDK 17 (no OSP class, no
/// Swing, no network). They are recorded here as constants; the tests need no Java.
namespace
{

namespace library = motrack::library;
using library::Resource;
using library::ResourcePath;
using library::ResourceType;
using library::SearchExpression;
using library::SearchOperator;
using library::SearchSyntaxErrorCode;
using namespace std::string_view_literals;

[[nodiscard]] std::string_view codeName(SearchSyntaxErrorCode code)
{
    switch (code)
    {
    case SearchSyntaxErrorCode::QueryTooLong:
        return "QueryTooLong";
    case SearchSyntaxErrorCode::UnterminatedQuote:
        return "UnterminatedQuote";
    case SearchSyntaxErrorCode::UnclosedParenthesis:
        return "UnclosedParenthesis";
    case SearchSyntaxErrorCode::UnmatchedClosingParenthesis:
        return "UnmatchedClosingParenthesis";
    case SearchSyntaxErrorCode::MissingOperand:
        return "MissingOperand";
    case SearchSyntaxErrorCode::MissingOperator:
        return "MissingOperator";
    case SearchSyntaxErrorCode::TooManyTerms:
        return "TooManyTerms";
    case SearchSyntaxErrorCode::NestedTooDeeply:
        return "NestedTooDeeply";
    }
    return "?";
}

/// The tree in prefix form: `[term]`, `(not x)`, `(and x y ...)`, `(or x y ...)`.
void appendTree(const SearchExpression& expression, std::string& out)
{
    if (expression.op == SearchOperator::Term)
    {
        out += '[';
        out += expression.text;
        out += ']';
        return;
    }
    out += expression.op == SearchOperator::Not ? "(not" : expression.op == SearchOperator::And ? "(and" : "(or";
    for (const auto& operand : expression.operands)
    {
        out += ' ';
        appendTree(operand, out);
    }
    out += ')';
}

/// What a query parses to: the tree, "blank", or "Code@offset".
[[nodiscard]] std::string parsed(std::string_view text)
{
    const auto query = library::parseSearchQuery(text);
    if (!query)
    {
        return std::string(codeName(query.error().code)) + "@" + std::to_string(query.error().offset);
    }
    if (query->blank())
    {
        return "blank";
    }
    std::string out;
    appendTree(*query->expression(), out);
    return out;
}

[[nodiscard]] library::SearchQuery mustParse(std::string_view text)
{
    auto query = library::parseSearchQuery(text);
    EXPECT_TRUE(query.has_value()) << text;
    return query ? std::move(*query) : library::SearchQuery{};
}

[[nodiscard]] std::string repeated(std::string_view unit, std::size_t count)
{
    std::string out;
    out.reserve(unit.size() * count);
    for (std::size_t index = 0; index < count; ++index)
    {
        out += unit;
    }
    return out;
}

/// A query and the tree it parses to.
using GrammarCase = std::pair<std::string_view, std::string_view>;

void expectTrees(std::span<const GrammarCase> cases)
{
    for (const auto& [query, tree] : cases)
    {
        EXPECT_EQ(parsed(query), tree) << "query: " << query;
    }
}

TEST(LibrarySearch, ReadsTermsAndPhrases)
{
    static constexpr auto CASES = std::to_array<GrammarCase>({
        {"ball", "[ball]"},
        {"Ball", "[Ball]"}, // Case is the matcher's business: the term keeps its spelling.
        {"ball toss", "[ball toss]"},
        {"ball  toss", "[ball  toss]"}, // The text between the first and the last word, as the tip takes it.
        {"a b c d", "[a b c d]"},
        {"  ball toss  ", "[ball toss]"},
        {"\t ball\r\n", "[ball]"}, // Java's trim removes every character <= U+0020 at both ends.
        {"x-y_z.1", "[x-y_z.1]"},
        {"C++", "[C++]"},
        {"f=ma", "[f=ma]"},
        {"9.8 m/s^2", "[9.8 m/s^2]"},
        {"50%", "[50%]"},
        {"a,b;c:d'e", "[a,b;c:d'e]"},
        {"a\tb", "[a\tb]"}, // Only the space separates: the tip reads `aa<TAB>AND<TAB>bb` as one term too.
        {"a\tAND\tb", "[a\tAND\tb]"},
        {"a\nOR\nb", "[a\nOR\nb]"},
    });
    expectTrees(CASES);
}

TEST(LibrarySearch, ReadsQuotedTerms)
{
    static constexpr auto CASES = std::to_array<GrammarCase>({
        {R"("ball toss")", "[ball toss]"},
        {R"(" ball ")", "[ ball ]"},
        {R"("")", "[]"},
        {R"(" ")", "[ ]"},
        {R"("AND")", "[AND]"},
        {R"("a AND b")", "[a AND b]"},
        {R"("NOT (x) | y & !z")", "[NOT (x) | y & !z]"},
        {R"("rock and roll")", "[rock and roll]"},
        {R"(a AND "b OR c")", "(and [a] [b OR c])"},
        {R"("a"AND"b")", "(and [a] [b])"},
        {R"("a"&"b")", "(and [a] [b])"},
        {R"("a"|b)", "(or [a] [b])"},
        {R"(("a"))", "[a]"},
        {R"(NOT"a")", "(not [a])"},
        {R"(not"a")", "(not [a])"},
        {R"(!"a b")", "(not [a b])"},
        {"\"a\tb\"", "[a\tb]"},
    });
    expectTrees(CASES);
}

TEST(LibrarySearch, ReadsEachOperatorInEverySpelling)
{
    static constexpr auto CASES = std::to_array<GrammarCase>({
        {"a AND b", "(and [a] [b])"},
        {"a and b", "(and [a] [b])"},
        {"a And b", "(and [a] [b])"},
        {"a aNd b", "(and [a] [b])"},
        {"a & b", "(and [a] [b])"},
        {"a&b", "(and [a] [b])"},
        {"a &b", "(and [a] [b])"},
        {"a& b", "(and [a] [b])"},
        {"a  AND  b", "(and [a] [b])"},
        {"a AND(b)", "(and [a] [b])"},
        {"(a)AND b", "(and [a] [b])"},
        {"a OR b", "(or [a] [b])"},
        {"a or b", "(or [a] [b])"},
        {"a oR b", "(or [a] [b])"},
        {"a | b", "(or [a] [b])"},
        {"a|b", "(or [a] [b])"},
        {"NOT a", "(not [a])"},
        {"not a", "(not [a])"},
        {"Not a", "(not [a])"},
        {"! a", "(not [a])"},
        {"!a", "(not [a])"},
        {"NOT(a)", "(not [a])"},
        {"!(a)", "(not [a])"},
        {"rock and roll", "(and [rock] [roll])"},
        {"sand or gravel", "(or [sand] [gravel])"},
        {"one two AND three four", "(and [one two] [three four])"},
    });
    expectTrees(CASES);
}

TEST(LibrarySearch, TakesAnOperatorWordOnlyWhenItIsTheWholeWord)
{
    static constexpr auto CASES = std::to_array<GrammarCase>({
        {"android", "[android]"},
        {"Android", "[Android]"},
        {"orbit", "[orbit]"},
        {"notebook", "[notebook]"},
        {"note", "[note]"},
        {"band", "[band]"},
        {"floor", "[floor]"},
        {"knot", "[knot]"},
        {"and1", "[and1]"},
        {"or-gate", "[or-gate]"},
        {"not.", "[not.]"},
        {"ANDROID OR ORBIT", "(or [ANDROID] [ORBIT])"},
        {"standard model", "[standard model]"},
        {"hand andes", "[hand andes]"},
        {"\xEF\xBC\xA1\xEF\xBC\xAE\xEF\xBC\xA4", "[\xEF\xBC\xA1\xEF\xBC\xAE\xEF\xBC\xA4]"}, // Fullwidth "AND" is text.
        {"\xCE\x91ND", "[\xCE\x91ND]"},                                                     // Greek capital alpha, then "ND".
        {"a\xC2\xA0"
         "AND\xC2\xA0"
         "b",
         "[a\xC2\xA0"
         "AND\xC2\xA0"
         "b]"}, // A no-break space does not separate.
    });
    expectTrees(CASES);
}

TEST(LibrarySearch, NotBindsTighterThanAndAndAndTighterThanOr)
{
    static constexpr auto CASES = std::to_array<GrammarCase>({
        {"a OR b AND c", "(or [a] (and [b] [c]))"},
        {"a AND b OR c", "(or (and [a] [b]) [c])"},
        {"a OR b AND c OR d", "(or [a] (and [b] [c]) [d])"},
        {"a AND b OR c AND d", "(or (and [a] [b]) (and [c] [d]))"},
        {"a | b & c", "(or [a] (and [b] [c]))"},
        {"a & b | c", "(or (and [a] [b]) [c])"},
        {"NOT a AND b", "(and (not [a]) [b])"},
        {"NOT a OR b", "(or (not [a]) [b])"},
        {"a AND NOT b", "(and [a] (not [b]))"},
        {"a OR NOT b", "(or [a] (not [b]))"},
        {"a OR NOT b AND c", "(or [a] (and (not [b]) [c]))"},
        {"a AND NOT b OR c", "(or (and [a] (not [b])) [c])"},
        {"!a & !b | !c", "(or (and (not [a]) (not [b])) (not [c]))"},
        {"NOT a b AND c", "(and (not [a b]) [c])"},
    });
    expectTrees(CASES);
}

TEST(LibrarySearch, ChainsAreOneNodeAndParenthesesNest)
{
    static constexpr auto CASES = std::to_array<GrammarCase>({
        {"a AND b AND c", "(and [a] [b] [c])"},
        {"a OR b OR c OR d", "(or [a] [b] [c] [d])"},
        {"a & b AND c and d", "(and [a] [b] [c] [d])"},
        {"a AND (b AND c)", "(and [a] (and [b] [c]))"},
        {"(a AND b) AND c", "(and (and [a] [b]) [c])"},
        {"a OR (b OR c)", "(or [a] (or [b] [c]))"},
        {"NOT NOT a", "(not (not [a]))"},
        {"!!a", "(not (not [a]))"},
        {"! NOT ! a", "(not (not (not [a])))"},
        {"NOT (NOT a)", "(not (not [a]))"},
        {"(a)", "[a]"},
        {"((a))", "[a]"},
        {"( a )", "[a]"},
        {"(a b)", "[a b]"},
        {"( a  b )", "[a  b]"},
        {"(a OR b) AND c", "(and (or [a] [b]) [c])"},
        {"a AND (b OR c)", "(and [a] (or [b] [c]))"},
        {"(a OR b) AND (c OR d)", "(and (or [a] [b]) (or [c] [d]))"},
        {"((a OR b) AND (c OR d))", "(and (or [a] [b]) (or [c] [d]))"},
        {"NOT (a OR b)", "(not (or [a] [b]))"},
        {"NOT (a AND b) OR c", "(or (not (and [a] [b])) [c])"},
        {"(a)|(b)", "(or [a] [b])"},
    });
    expectTrees(CASES);
}

TEST(LibrarySearch, AndMayBeLeftOutOnlyBeforeNot)
{
    static constexpr auto CASES = std::to_array<GrammarCase>({
        {"a NOT b", "(and [a] (not [b]))"},
        {"a not b", "(and [a] (not [b]))"},
        {"a !b", "(and [a] (not [b]))"},
        {"a!b", "(and [a] (not [b]))"},
        {"a ! b ! c", "(and [a] (not [b]) (not [c]))"},
        {"a NOT NOT b", "(and [a] (not (not [b])))"},
        {"a b NOT c d", "(and [a b] (not [c d]))"},
        {R"("a" NOT (b))", "(and [a] (not [b]))"},
        {"(a) !b", "(and [a] (not [b]))"},
        {"a OR b NOT c", "(or [a] (and [b] (not [c])))"},
        {"a AND b NOT c", "(and [a] [b] (not [c]))"},
        {"NOT a NOT b", "(and (not [a]) (not [b]))"},
    });
    expectTrees(CASES);
}

TEST(LibrarySearch, KeepsNonAsciiTextAndSplitsOnlyAtAsciiCharacters)
{
    static constexpr auto CASES = std::to_array<GrammarCase>({
        {"Ørsted", "[Ørsted]"},
        {"énergie cinétique", "[énergie cinétique]"},
        {"力学 AND 運動", "(and [力学] [運動])"},
        {"力学|運動", "(or [力学] [運動])"},
        {"NOT физика", "(not [физика])"},
        {"straße AND auto", "(and [straße] [auto])"}, // The tip loses AND here: "STRASSE" is one character longer.
        {"İstanbul or ıspanak", "(or [İstanbul] [ıspanak])"},
        {"\"مرحبا بالعالم\"", "[مرحبا بالعالم]"},
        {"\xF0\x9F\x9A\x80 & \xF0\x9F\x8C\x8D", "(and [\xF0\x9F\x9A\x80] [\xF0\x9F\x8C\x8D])"}, // Two emoji (4 bytes each).
        {"e\xCC\x81t\xC3\xA9", "[e\xCC\x81t\xC3\xA9]"}, // Decomposed and precomposed é stay as written.
    });
    expectTrees(CASES);

    // Bytes that are not UTF-8 are a broken precondition, not a crash: they stay in the term.
    EXPECT_EQ(parsed("\xFF\xFE AND \xC3"), "(and [\xFF\xFE] [\xC3])");
    EXPECT_EQ(parsed("\x80|\xBF"), "(or [\x80] [\xBF])");
}

TEST(LibrarySearch, ABlankQueryIsNotASearch)
{
    for (const auto text : {""sv, " "sv, "     "sv, "\t"sv, "\r\n"sv, " \t \n "sv, "\0"sv, "\x01\x02\x1F"sv})
    {
        const auto query = library::parseSearchQuery(text);
        ASSERT_TRUE(query.has_value());
        EXPECT_TRUE(query->blank());
        EXPECT_EQ(query->expression(), nullptr);
        EXPECT_EQ(library::formatSearchQuery(*query), "");
        EXPECT_FALSE(query->matches([](std::string_view) { return true; }));
        EXPECT_EQ(*query, library::SearchQuery{});
    }
    EXPECT_FALSE(mustParse("a").blank());
    EXPECT_NE(mustParse("a"), library::SearchQuery{});
}

TEST(LibrarySearch, AMovedFromQueryIsBlank)
{
    // NOT is the node that needs its operand: evaluating or printing one without it would be undefined.
    const auto query = mustParse("NOT a AND (b OR c)");
    const auto isBlank = [](const library::SearchQuery& moved)
    {
        // NOLINTNEXTLINE(clang-analyzer-cplusplus.Move): a moved-from query may be read, and this test shows it is blank.
        return moved.blank() && moved.expression() == nullptr && library::formatSearchQuery(moved).empty() &&
               !moved.matches([](std::string_view) { return true; }) && moved == library::SearchQuery{};
    };
    for (const auto text : {"NOT a"sv, "NOT a AND (b OR c)"sv, "a"sv})
    {
        auto source = mustParse(text);
        const auto copy = source;
        library::SearchQuery constructed(std::move(source));
        EXPECT_EQ(constructed, copy) << text;
        EXPECT_TRUE(isBlank(source)) << text; // NOLINT(bugprone-use-after-move): the point of the test.
        auto assigned = query;
        assigned = std::move(constructed);
        EXPECT_EQ(assigned, copy) << text;
        EXPECT_TRUE(isBlank(constructed)) << text; // NOLINT(bugprone-use-after-move)
        auto& same = assigned;
        assigned = std::move(same);
        EXPECT_EQ(assigned, copy) << text;
        source = assigned; // A moved-from query can be given a value again.
        EXPECT_EQ(source, copy) << text;
    }
}

struct ErrorCase
{
    constexpr ErrorCase(std::string_view text, SearchSyntaxErrorCode expectedCode, std::size_t expectedOffset)
        : query(text), code(expectedCode), offset(expectedOffset)
    {}

    std::string_view query;
    SearchSyntaxErrorCode code;
    std::size_t offset;
};

TEST(LibrarySearch, ReportsEverySyntaxErrorWithItsPosition)
{
    using enum SearchSyntaxErrorCode;
    static constexpr auto CASES = std::to_array<ErrorCase>({
        // A quote that never closes: the opening quote.
        {R"("abc)", UnterminatedQuote, 0},
        {R"(")", UnterminatedQuote, 0},
        {R"(a AND "bc)", UnterminatedQuote, 6},
        {R"(a AND "b c )", UnterminatedQuote, 6},
        {R"("a" AND ")", UnterminatedQuote, 8},
        {R"(a "bc)", UnterminatedQuote, 2}, // Not "missing operator": the quote is the certain mistake.
        {R"(a")", UnterminatedQuote, 1},
        {R"(("a" "b)", UnterminatedQuote, 5},
        {R"(  "abc)", UnterminatedQuote, 2},
        // A parenthesis that never closes: the innermost one.
        {"(a", UnclosedParenthesis, 0},
        {"((a)", UnclosedParenthesis, 0},
        {"(a AND (b", UnclosedParenthesis, 7},
        {"a AND (b OR c", UnclosedParenthesis, 6},
        {"NOT (a", UnclosedParenthesis, 4},
        {"  (a", UnclosedParenthesis, 2},
        // A closing parenthesis without an opening one.
        {")", UnmatchedClosingParenthesis, 0},
        {"a)", UnmatchedClosingParenthesis, 1},
        {"a AND b)", UnmatchedClosingParenthesis, 7},
        {"(a))", UnmatchedClosingParenthesis, 3},
        {"a AND )", UnmatchedClosingParenthesis, 6},
        {") a", UnmatchedClosingParenthesis, 0},
        {"NOT )", UnmatchedClosingParenthesis, 4},
        // An operator without its operand: what stands where the operand should be, or the end of the query.
        {"a AND", MissingOperand, 5},
        {"a AND   ", MissingOperand, 5},
        {"a OR", MissingOperand, 4},
        {"a &", MissingOperand, 3},
        {"a |", MissingOperand, 3},
        {"NOT", MissingOperand, 3},
        {"!", MissingOperand, 1},
        {"a NOT", MissingOperand, 5},
        {"a AND NOT", MissingOperand, 9},
        {"AND a", MissingOperand, 0},
        {"OR a", MissingOperand, 0},
        {"& a", MissingOperand, 0},
        {"AND", MissingOperand, 0},
        {"or", MissingOperand, 0},
        {"a AND AND b", MissingOperand, 6},
        {"a AND OR b", MissingOperand, 6},
        {"a OR AND b", MissingOperand, 5},
        {"a | | b", MissingOperand, 4},
        {"a && b", MissingOperand, 3},
        {"NOT AND a", MissingOperand, 4},
        {"NOT OR a", MissingOperand, 4},
        {"(", MissingOperand, 1},
        {"()", MissingOperand, 1},
        {"( )", MissingOperand, 2},
        {"a AND ()", MissingOperand, 7},
        {"(a AND )", MissingOperand, 7},
        {"(a OR)", MissingOperand, 5},
        {"(OR a)", MissingOperand, 1},
        {"(NOT)", MissingOperand, 4},
        {"wow!", MissingOperand, 4},
        // Two operands without an operator: the second one.
        {R"("a" b)", MissingOperator, 4},
        {R"("a"b)", MissingOperator, 3},
        {R"(a "b")", MissingOperator, 2},
        {R"("a" "b")", MissingOperator, 4},
        {R"("a""b")", MissingOperator, 3},
        {"(a) b", MissingOperator, 4},
        {"a (b)", MissingOperator, 2},
        {"a(b)", MissingOperator, 1},
        {"(a)(b)", MissingOperator, 3},
        {"(a b) c", MissingOperator, 6},
        {R"((a "b"))", MissingOperator, 3},
        {"a AND b (c OR d)", MissingOperator, 8},
        {"NOT a (b)", MissingOperator, 6},
    });
    for (const auto& [query, code, offset] : CASES)
    {
        const auto result = library::parseSearchQuery(query);
        ASSERT_FALSE(result.has_value()) << "query: " << query << " parsed to " << parsed(query);
        EXPECT_EQ(codeName(result.error().code), codeName(code)) << "query: " << query;
        EXPECT_EQ(result.error().offset, offset) << "query: " << query;
        EXPECT_EQ(result.error(), (library::SearchSyntaxError{.code = code, .offset = offset}));
    }
}

TEST(LibrarySearch, ReportsTheFirstErrorInReadingOrder)
{
    EXPECT_EQ(parsed(R"(a AND AND "b)"), "MissingOperand@6");
    EXPECT_EQ(parsed(R"(a) AND "b)"), "UnmatchedClosingParenthesis@1");
    EXPECT_EQ(parsed(R"((a AND "b)"), "UnterminatedQuote@7"); // The open parenthesis is known only at the end.
    EXPECT_EQ(parsed("(a b) c ) OR"), "MissingOperator@6");
    EXPECT_EQ(parsed("( AND a"), "MissingOperand@2");
}

TEST(LibrarySearch, BoundsTheQueryLength)
{
    EXPECT_EQ(library::MAX_SEARCH_QUERY_BYTES, 4096U);
    const std::string longest(library::MAX_SEARCH_QUERY_BYTES, 'a');
    EXPECT_EQ(parsed(longest), "[" + longest + "]");
    EXPECT_EQ(parsed(longest + "a"), "QueryTooLong@4096");
    // The bound is on the text as given, whatever it holds: spaces, an error, or UTF-8 cut at the limit.
    EXPECT_EQ(parsed(std::string(4096, ' ')), "blank");
    EXPECT_EQ(parsed(std::string(4097, ' ')), "QueryTooLong@4096");
    EXPECT_EQ(parsed(std::string(5000, '(')), "QueryTooLong@4096");
    EXPECT_EQ(parsed(repeated("é", 2048)), "[" + repeated("é", 2048) + "]");
    EXPECT_EQ(parsed(repeated("é", 2049)), "QueryTooLong@4096");
    EXPECT_EQ(parsed(std::string(1U << 20U, '"')), "QueryTooLong@4096");

    // The canonical spelling adds quotes, so that of a query at the bound is too long to be a query.
    EXPECT_EQ(parsed(library::formatSearchQuery(mustParse(longest))), "QueryTooLong@4096");
    const std::string quotable(library::MAX_SEARCH_QUERY_BYTES - 2, 'a');
    EXPECT_EQ(parsed(library::formatSearchQuery(mustParse(quotable))), "[" + quotable + "]");
}

TEST(LibrarySearch, BoundsTheNumberOfTerms)
{
    EXPECT_EQ(library::MAX_SEARCH_TERMS, 64U);
    std::string query = "t";
    for (std::size_t term = 1; term < library::MAX_SEARCH_TERMS; ++term)
    {
        query += term % 2 == 0 ? " AND t" : " OR t";
    }
    ASSERT_TRUE(library::parseSearchQuery(query).has_value());
    const auto offset = query.size() + 5; // After " AND ".
    EXPECT_EQ(parsed(query + " AND t"), "TooManyTerms@" + std::to_string(offset));
    EXPECT_EQ(parsed(repeated("a&", 2048)), "TooManyTerms@128");
    EXPECT_EQ(parsed(repeated("a|", 2000) + "a"), "TooManyTerms@128");
    EXPECT_EQ(parsed(repeated("\"\"&", 70) + "x"), "TooManyTerms@192"); // Empty terms count too.
    // A phrase is one term however many words it has.
    EXPECT_TRUE(library::parseSearchQuery(repeated("word ", 800)).has_value());
}

TEST(LibrarySearch, BoundsTheNesting)
{
    EXPECT_EQ(library::MAX_SEARCH_NESTING, 32U);
    const std::string open(library::MAX_SEARCH_NESTING, '(');
    const std::string close(library::MAX_SEARCH_NESTING, ')');
    EXPECT_EQ(parsed(open + "a" + close), "[a]");
    EXPECT_EQ(parsed("(" + open + "a" + close + ")"), "NestedTooDeeply@32");
    EXPECT_EQ(parsed(std::string(4096, '(')), "NestedTooDeeply@32");
    EXPECT_EQ(parsed("a AND " + std::string(100, '(')), "NestedTooDeeply@38");

    const auto negations = repeated("!", library::MAX_SEARCH_NESTING);
    const auto negated = library::parseSearchQuery(negations + "a");
    ASSERT_TRUE(negated.has_value());
    EXPECT_TRUE(negated->matches([](std::string_view) { return true; })); // An even number of negations.
    EXPECT_EQ(parsed("!" + negations + "a"), "NestedTooDeeply@32");
    EXPECT_EQ(parsed(std::string(4096, '!')), "NestedTooDeeply@32");
    EXPECT_EQ(parsed(repeated("NOT ", 1024)), "NestedTooDeeply@128");

    // Parentheses and negations share the bound, and it is the depth at a point that counts, not the total.
    EXPECT_TRUE(library::parseSearchQuery(repeated("!(", 16) + "a" + std::string(16, ')')).has_value());
    EXPECT_EQ(parsed(repeated("!(", 16) + "!a" + std::string(16, ')')), "NestedTooDeeply@32");
    EXPECT_EQ(parsed(repeated("!(", 16) + "(a)" + std::string(16, ')')), "NestedTooDeeply@32");
    EXPECT_TRUE(library::parseSearchQuery(repeated("(a)|", 60) + "!!!!a").has_value());
}

TEST(LibrarySearch, TheDeepestAllowedTreeParsesPrintsAndEvaluates)
{
    // An OR and an AND at every one of 31 levels: the tallest tree the bounds allow with 63 terms.
    const auto text = repeated("a OR b AND (", 31) + "c" + std::string(31, ')');
    const auto query = mustParse(text);
    std::size_t depth = 0;
    for (const auto* node = query.expression(); node->op != SearchOperator::Term; node = &node->operands.back())
    {
        ++depth;
    }
    EXPECT_EQ(depth, 62U);
    const auto canonical = library::formatSearchQuery(query);
    EXPECT_EQ(mustParse(canonical), query);
    EXPECT_FALSE(query.matches([](std::string_view term) { return term == "b"; }));
    EXPECT_TRUE(query.matches([](std::string_view term) { return term != "a"; }));
}

TEST(LibrarySearch, SurvivesAdversarialText)
{
    EXPECT_EQ(parsed(std::string(4096, '"')), "MissingOperator@2"); // 2048 empty terms side by side.
    EXPECT_EQ(parsed(std::string(4095, '"')), "MissingOperator@2");
    EXPECT_EQ(parsed(std::string(4096, ')')), "UnmatchedClosingParenthesis@0");
    EXPECT_EQ(parsed(std::string(4096, '&')), "MissingOperand@0");
    EXPECT_EQ(parsed(std::string(4096, '|')), "MissingOperand@0");
    EXPECT_EQ(parsed(repeated("()", 2048)), "MissingOperand@1");
    EXPECT_EQ(parsed(repeated("AND ", 1024)), "MissingOperand@0");
    EXPECT_EQ(parsed(repeated("a AND ", 600)), "TooManyTerms@384");
    EXPECT_EQ(parsed(repeated(") (", 1000)), "UnmatchedClosingParenthesis@0");
    EXPECT_EQ(parsed(repeated("(\"", 2048)), "MissingOperator@4"); // ( "(" ( "(" ...: quoted parentheses.
    EXPECT_EQ(parsed(std::string(20, '(') + "\""), "UnterminatedQuote@20");

    // Control characters and NUL are ordinary characters inside a word; at the ends Java's trim removes them.
    EXPECT_EQ(parsed("a\x01"
                     "b"),
              "[a\x01"
              "b]");
    EXPECT_EQ(parsed("\x01 a \x02"), "[a]");
    EXPECT_EQ(parsed("\x7F"), "[\x7F]");
    const auto withNul = mustParse("a\0b AND \"c\0\""sv);
    ASSERT_EQ(withNul.expression()->operands.size(), 2U);
    EXPECT_EQ(withNul.expression()->operands[0].text, "a\0b"sv);
    EXPECT_EQ(withNul.expression()->operands[1].text, "c\0"sv);
    EXPECT_EQ(parsed("\"\0"sv), "UnterminatedQuote@0");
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
    [[nodiscard]] bool coin()
    {
        return below(2) == 0;
    }

  private:
    std::mt19937 m_Engine;
};

TEST(LibrarySearch, RandomTextEitherParsesAndRoundTripsOrFailsInsideTheText)
{
    static constexpr auto ALPHABET =
        std::to_array<std::string_view>({" ",   " ",   " ",  "(",  ")",   "&",   "|",  "!",  "\"", "a",        "b",
                                         "AND", "and", "OR", "or", "NOT", "not", "an", "no", "\t", "\xC3\xA9", "\0"sv});
    Dice dice(20261128);
    std::size_t queries = 0;
    std::size_t errors = 0;
    for (int round = 0; round < 20000; ++round)
    {
        std::string text;
        const auto pieces = dice.below(14);
        for (std::size_t piece = 0; piece < pieces; ++piece)
        {
            text += ALPHABET[dice.below(ALPHABET.size())];
        }
        const auto query = library::parseSearchQuery(text);
        if (!query)
        {
            ++errors;
            EXPECT_LE(query.error().offset, text.size());
            EXPECT_NE(codeName(query.error().code), "?");
            continue;
        }
        ++queries;
        const auto canonical = library::formatSearchQuery(*query);
        const auto again = library::parseSearchQuery(canonical);
        ASSERT_TRUE(again.has_value()) << canonical;
        EXPECT_EQ(*again, *query) << canonical;
        EXPECT_EQ(library::formatSearchQuery(*again), canonical);
        static_cast<void>(query->matches([](std::string_view term) { return term.size() % 2 == 0; }));
    }
    EXPECT_GT(queries, 1000U);
    EXPECT_GT(errors, 1000U);
}

/// A query and its canonical spelling.
using FormatCase = std::pair<std::string_view, std::string_view>;

TEST(LibrarySearch, PrintsTheCanonicalSpelling)
{
    static constexpr auto CASES = std::to_array<FormatCase>({
        {"a", R"("a")"},
        {"  ball  toss ", R"("ball  toss")"},
        {R"("")", R"("")"},
        {"a and b", R"("a" AND "b")"},
        {"a&b&c", R"("a" AND "b" AND "c")"},
        {"a | b & c", R"("a" OR "b" AND "c")"},
        {"(a AND b) OR c", R"("a" AND "b" OR "c")"},
        {"(a | b) & c", R"(("a" OR "b") AND "c")"},
        {"a AND (b AND c)", R"("a" AND ("b" AND "c"))"},
        {"(a AND b) AND c", R"(("a" AND "b") AND "c")"},
        {"a OR (b OR c)", R"("a" OR ("b" OR "c"))"},
        {"!a", R"(NOT "a")"},
        {"NOT NOT a", R"(NOT NOT "a")"},
        {"NOT (NOT a)", R"(NOT NOT "a")"},
        {"!(a b | c)", R"(NOT ("a b" OR "c"))"},
        {"NOT (a AND b)", R"(NOT ("a" AND "b"))"},
        {"NOT a AND b", R"(NOT "a" AND "b")"},
        {"a NOT b", R"("a" AND NOT "b")"},
        {"a OR NOT b AND c", R"("a" OR NOT "b" AND "c")"},
        {"((a))", R"("a")"},
        {"力学 or \"x y\"", "\"力学\" OR \"x y\""},
    });
    for (const auto& [text, canonical] : CASES)
    {
        const auto query = mustParse(text);
        EXPECT_EQ(library::formatSearchQuery(query), canonical) << "query: " << text;
        EXPECT_EQ(mustParse(canonical), query) << "query: " << text;
    }
}

TEST(LibrarySearch, EvaluatesWithAPredicateAndStopsEarly)
{
    const auto contains = [](std::string_view letters)
    {
        return [letters](std::string_view term)
        {
            return letters.find(term) != std::string_view::npos;
        };
    };
    EXPECT_TRUE(mustParse("a").matches(contains("a")));
    EXPECT_FALSE(mustParse("a").matches(contains("b")));
    EXPECT_TRUE(mustParse("a AND b").matches(contains("ab")));
    EXPECT_FALSE(mustParse("a AND b").matches(contains("a")));
    EXPECT_TRUE(mustParse("a OR b").matches(contains("b")));
    EXPECT_FALSE(mustParse("a OR b").matches(contains("c")));
    EXPECT_TRUE(mustParse("NOT a").matches(contains("b")));
    EXPECT_FALSE(mustParse("NOT a").matches(contains("a")));
    EXPECT_TRUE(mustParse("a OR b AND c").matches(contains("a")));
    EXPECT_FALSE(mustParse("(a OR b) AND c").matches(contains("a")));
    EXPECT_TRUE(mustParse("a NOT b").matches(contains("a")));
    EXPECT_FALSE(mustParse("a NOT b").matches(contains("ab")));

    // Terms are asked in query order, and only until the result is known.
    std::vector<std::string> asked;
    const auto record = [&asked](bool answer)
    {
        return [&asked, answer](std::string_view term)
        {
            asked.emplace_back(term);
            return answer;
        };
    };
    EXPECT_FALSE(mustParse("a AND b AND c").matches(record(false)));
    EXPECT_EQ(asked, (std::vector<std::string>{"a"}));
    asked.clear();
    EXPECT_TRUE(mustParse("a OR b OR c").matches(record(true)));
    EXPECT_EQ(asked, (std::vector<std::string>{"a"}));
    asked.clear();
    EXPECT_TRUE(mustParse("a b AND (c OR d) AND NOT e")
                    .matches(
                        [&asked](std::string_view term)
                        {
                            asked.emplace_back(term);
                            return term == "a b" || term == "d";
                        }));
    EXPECT_EQ(asked, (std::vector<std::string>{"a b", "c", "d", "e"}));

    // The tip's searchCollectionText returns nothing for an empty term; the predicate is not even asked.
    asked.clear();
    EXPECT_FALSE(mustParse(R"("")").matches(record(true)));
    EXPECT_TRUE(mustParse(R"(NOT "")").matches(record(true)));
    EXPECT_TRUE(mustParse(R"(a OR "")").matches(record(true)));
    EXPECT_EQ(asked, (std::vector<std::string>{"a"}));
    // An empty function is no predicate: nothing matches, and nothing throws.
    EXPECT_FALSE(mustParse("a").matches(library::SearchTermPredicate{}));
    EXPECT_FALSE(mustParse("NOT a").matches(library::SearchTermPredicate{}));
}

// ---------------------------------------------------------------------------------------------------------------
// Fixtures shared with the reference run.

/// Which of the four letter pairs a record's name holds.
struct Letters
{
    bool a = false;
    bool b = false;
    bool c = false;
    bool d = false;
};
using Rule = bool (*)(Letters);

[[nodiscard]] constexpr Letters lettersOf(std::size_t mask) noexcept
{
    return {.a = (mask & 1U) != 0, .b = (mask & 2U) != 0, .c = (mask & 4U) != 0, .d = (mask & 8U) != 0};
}

[[nodiscard]] std::string flatName(std::size_t mask)
{
    const auto letters = lettersOf(mask);
    std::string name;
    name += letters.a ? "aa" : "";
    name += letters.b ? "bb" : "";
    name += letters.c ? "cc" : "";
    name += letters.d ? "dd" : "";
    return name.empty() ? "-" : name;
}

/// A collection "ROOT" with sixteen records, one for each subset of "aa", "bb", "cc", "dd" (named "-" for none).
[[nodiscard]] Resource flatFixture()
{
    auto root = library::makeCollection("ROOT");
    for (std::size_t mask = 0; mask < 16; ++mask)
    {
        root.children.push_back(library::makeResource(flatName(mask)));
    }
    return root;
}

[[nodiscard]] std::vector<std::string> namesWhere(Rule rule)
{
    std::vector<std::string> names;
    for (std::size_t mask = 0; mask < 16; ++mask)
    {
        if (rule != nullptr && rule(lettersOf(mask)))
        {
            names.push_back(flatName(mask));
        }
    }
    return names;
}

[[nodiscard]] std::vector<std::string> listedNames(const Resource& root, const library::SearchMatches& matches)
{
    std::vector<std::string> names;
    for (const auto& path : matches.listed)
    {
        const auto* resource = library::resourceAt(root, path);
        names.emplace_back(resource != nullptr ? resource->name : "<bad path>");
    }
    return names;
}

/// The names MoTrack lists for a query, in document order; `{"<error>"}` when the query does not parse.
[[nodiscard]] std::vector<std::string> found(const Resource& root, std::string_view text, const library::SearchOptions& options = {})
{
    const auto query = library::parseSearchQuery(text);
    if (!query)
    {
        return {"<error>"};
    }
    const auto matches = library::searchResources(*query, root, options);
    EXPECT_EQ(matches.total, matches.listed.size()) << text;
    EXPECT_FALSE(matches.cancelled);
    return listedNames(root, matches);
}

using Names = std::vector<std::string>;

/// "Lab" holds "Mechanics" (Ball toss: Tracker, Author Ada; Pendulum: Video), "Optics" (Lens: Tracker), the empty
/// collection "Empty mechanics" and the record Readme (HTML).
[[nodiscard]] Resource labFixture()
{
    auto ballToss = library::makeResource("Ball toss");
    ballToss.type = ResourceType::Tracker;
    library::addMetadata(ballToss, {.key = "Author", .value = "Ada"});
    auto pendulum = library::makeResource("Pendulum");
    pendulum.type = ResourceType::Video;
    auto mechanics = library::makeCollection("Mechanics");
    mechanics.children = {ballToss, pendulum};

    auto lens = library::makeResource("Lens");
    lens.type = ResourceType::Tracker;
    auto optics = library::makeCollection("Optics");
    optics.children = {lens};

    auto readme = library::makeResource("Readme");
    readme.type = ResourceType::Html;

    auto lab = library::makeCollection("Lab");
    lab.children = {mechanics, optics, library::makeCollection("Empty mechanics"), readme};
    return lab;
}

/// MoTrack #418's case: "C" holds the collection "S" (with the record r1) and the record r2.
[[nodiscard]] Resource nestedFixture()
{
    auto inner = library::makeCollection("S");
    inner.children = {library::makeResource("r1")};
    auto outer = library::makeCollection("C");
    outer.children = {inner, library::makeResource("r2")};
    return outer;
}

// ---------------------------------------------------------------------------------------------------------------
// Tracker 6.3.5, the tip and MoTrack side by side.

struct ReferenceCase
{
    constexpr ReferenceCase(std::string_view text, std::size_t count635, Rule rule635, std::size_t countTip, Rule ruleTip)
        : query(text), tracker635Count(count635), tracker635(rule635), tipRecords(countTip), tip(ruleTip)
    {}

    std::string_view query;
    std::size_t tracker635Count; ///< Size of 6.3.5's result (all of them records in this fixture).
    Rule tracker635;             ///< The records 6.3.5 finds; nullptr for none.
    std::size_t tipRecords;      ///< Records in the tip's result (its N also counts "ROOT" when NOT selects it).
    Rule tip;                    ///< The records the tip finds; MoTrack must find the same.
};

TEST(LibrarySearch, FollowsTheTipWhereItDiffersFromTracker635)
{
    static constexpr auto CASES = std::to_array<ReferenceCase>({
        // Read alike by both.
        {"aa", 8, [](Letters l) { return l.a; }, 8, [](Letters l) { return l.a; }},
        {"AA", 8, [](Letters l) { return l.a; }, 8, [](Letters l) { return l.a; }},
        {"aabb", 4, [](Letters l) { return l.a && l.b; }, 4, [](Letters l) { return l.a && l.b; }},
        {"aa bb", 0, nullptr, 0, nullptr}, // One phrase with a space; no name has one.
        {"aa AND bb", 4, [](Letters l) { return l.a && l.b; }, 4, [](Letters l) { return l.a && l.b; }},
        {"aa OR bb", 12, [](Letters l) { return l.a || l.b; }, 12, [](Letters l) { return l.a || l.b; }},
        {"aa AND bb AND cc", 2, [](Letters l) { return l.a && l.b && l.c; }, 2, [](Letters l) { return l.a && l.b && l.c; }},
        {"aa OR bb OR cc", 14, [](Letters l) { return l.a || l.b || l.c; }, 14, [](Letters l) { return l.a || l.b || l.c; }},
        {"(aa OR bb) AND cc", 6, [](Letters l) { return (l.a || l.b) && l.c; }, 6, [](Letters l) { return (l.a || l.b) && l.c; }},
        {"aa AND (bb OR cc)", 6, [](Letters l) { return l.a && (l.b || l.c); }, 6, [](Letters l) { return l.a && (l.b || l.c); }},
        {"aa AND bb OR cc", 10, [](Letters l) { return (l.a && l.b) || l.c; }, 10, [](Letters l) { return (l.a && l.b) || l.c; }},
        {"(aa OR bb) AND cc OR dd",
         11,
         [](Letters l) { return ((l.a || l.b) && l.c) || l.d; },
         11,
         [](Letters l) { return ((l.a || l.b) && l.c) || l.d; }},
        {"aa AND (bb OR cc) AND dd",
         3,
         [](Letters l) { return l.a && (l.b || l.c) && l.d; },
         3,
         [](Letters l) { return l.a && (l.b || l.c) && l.d; }},

        // Mixed operators: 6.3.5 applies them from left to right, the tip gives AND the higher rank.
        {"aa OR bb AND cc", 6, [](Letters l) { return (l.a || l.b) && l.c; }, 10, [](Letters l) { return l.a || (l.b && l.c); }},
        {"aa OR bb AND cc OR dd",
         11,
         [](Letters l) { return ((l.a || l.b) && l.c) || l.d; },
         13,
         [](Letters l) { return l.a || (l.b && l.c) || l.d; }},
        {"aa AND bb OR cc AND dd",
         5,
         [](Letters l) { return ((l.a && l.b) || l.c) && l.d; },
         7,
         [](Letters l) { return (l.a && l.b) || (l.c && l.d); }},
        // 6.3.5 loses the first group when the whole query is parenthesized.
        {"((aa OR bb) AND (cc OR dd))", 4, [](Letters l) { return l.b && l.c; }, 9, [](Letters l) { return (l.a || l.b) && (l.c || l.d); }},

        // 6.3.5 knows only " AND " and " OR " in upper case with single spaces; everything else is literal text.
        {"aa and bb", 0, nullptr, 4, [](Letters l) { return l.a && l.b; }},
        {"Aa And Bb", 0, nullptr, 4, [](Letters l) { return l.a && l.b; }},
        {"aa or bb", 0, nullptr, 12, [](Letters l) { return l.a || l.b; }},
        {"aa & bb", 0, nullptr, 4, [](Letters l) { return l.a && l.b; }},
        {"aa &bb", 0, nullptr, 4, [](Letters l) { return l.a && l.b; }},
        {"aa | bb", 0, nullptr, 12, [](Letters l) { return l.a || l.b; }},
        {"aa  AND  bb", 0, nullptr, 4, [](Letters l) { return l.a && l.b; }},
        {"aa AND(bb)", 0, nullptr, 4, [](Letters l) { return l.a && l.b; }},
        {"(aa)", 0, nullptr, 8, [](Letters l) { return l.a; }},
        {"((aa))", 0, nullptr, 8, [](Letters l) { return l.a; }},
        {R"("aa")", 0, nullptr, 8, [](Letters l) { return l.a; }},
        {R"("aa" AND "bb")", 0, nullptr, 4, [](Letters l) { return l.a && l.b; }},
        {R"(("aa" ))", 0, nullptr, 8, [](Letters l) { return l.a; }},

        // NOT exists only at the tip. 6.3.5 searches for the text "NOT aa".
        {"NOT aa", 0, nullptr, 8, [](Letters l) { return !l.a; }},
        {"not aa", 0, nullptr, 8, [](Letters l) { return !l.a; }},
        {"! aa", 0, nullptr, 8, [](Letters l) { return !l.a; }},
        {"!aa", 0, nullptr, 8, [](Letters l) { return !l.a; }},
        {"NOT(aa)", 0, nullptr, 8, [](Letters l) { return !l.a; }},
        {"NOT NOT aa", 0, nullptr, 8, [](Letters l) { return l.a; }},
        {"!!aa", 0, nullptr, 8, [](Letters l) { return l.a; }},
        {"aa AND NOT bb", 0, nullptr, 4, [](Letters l) { return l.a && !l.b; }},
        {"aa NOT bb", 0, nullptr, 4, [](Letters l) { return l.a && !l.b; }},
        {"aa !bb", 0, nullptr, 4, [](Letters l) { return l.a && !l.b; }},
        {"aa ! bb ! cc", 0, nullptr, 2, [](Letters l) { return l.a && !l.b && !l.c; }},
        {"NOT aa AND bb", 0, nullptr, 4, [](Letters l) { return !l.a && l.b; }},
        {"NOT aa AND NOT bb", 0, nullptr, 4, [](Letters l) { return !l.a && !l.b; }},
        {"NOT (aa OR bb)", 0, nullptr, 4, [](Letters l) { return !l.a && !l.b; }},
        {"NOT aa OR bb", 8, [](Letters l) { return l.b; }, 12, [](Letters l) { return !l.a || l.b; }},
        {"aa OR NOT bb AND cc", 4, [](Letters l) { return l.a && l.c; }, 10, [](Letters l) { return l.a || (!l.b && l.c); }},
    });

    const auto root = flatFixture();
    for (const auto& item : CASES)
    {
        // The recorded counts guard the rules written beside them.
        EXPECT_EQ(namesWhere(item.tracker635).size(), item.tracker635Count) << "query: " << item.query;
        EXPECT_EQ(namesWhere(item.tip).size(), item.tipRecords) << "query: " << item.query;
        EXPECT_EQ(found(root, item.query), namesWhere(item.tip)) << "query: " << item.query;
    }
}

struct ScannerCase
{
    constexpr ScannerCase(std::string_view text, Rule ruleTip, Rule ruleMoTrack) : query(text), tip(ruleTip), motrack(ruleMoTrack)
    {}

    std::string_view query;
    Rule tip; ///< The records the tip returns; nullptr when it finds nothing or rejects the query.
    Rule motrack;
};

TEST(LibrarySearch, DoesNotReproduceTheDefectsOfTheTipsScanner)
{
    static constexpr auto ALL = [](Letters)
    {
        return true;
    };
    static constexpr auto CASES = std::to_array<ScannerCase>({
        // A last term of one character is dropped (LibraryBrowser.java lines 3737-3744 at d49c6ec).
        {"a", nullptr, [](Letters l) { return l.a; }},
        {"aa AND b", nullptr, [](Letters l) { return l.a && l.b; }},
        {"aa b", nullptr, nullptr}, // The phrase "aa b": MoTrack searches for it, and no name has it.
        {"(a)", nullptr, [](Letters l) { return l.a; }},
        // The character after a closing quote is skipped (line 3676).
        {R"(("aa"))", nullptr, [](Letters l) { return l.a; }},
        {R"("aa"AND bb)", nullptr, [](Letters l) { return l.a && l.b; }},
        // An operator character directly after a word (lines 3689-3709).
        {"aa&bb", nullptr, [](Letters l) { return l.a && l.b; }},
        {"aa& bb", nullptr, [](Letters l) { return l.a && l.b; }},
        {"aa|bb", nullptr, [](Letters l) { return l.a || l.b; }},
        {"aa!bb", ALL, [](Letters l) { return l.a && !l.b; }}, // The tip: NOT "aa!bb", every record.
        // Operator letters at the start of the query (checkOp, line 3914).
        {"notaa", [](Letters l) { return !l.a; }, nullptr}, // The tip: NOT aa. MoTrack: the word "notaa".
        {"andaa", nullptr, nullptr},
        {"orbb", nullptr, nullptr},
    });
    const auto root = flatFixture();
    for (const auto& item : CASES)
    {
        EXPECT_EQ(found(root, item.query), namesWhere(item.motrack)) << "query: " << item.query;
        if (item.tip != nullptr || item.motrack != nullptr)
        {
            EXPECT_NE(namesWhere(item.tip), namesWhere(item.motrack)) << "query: " << item.query;
        }
    }

    // The same defects with words a user would type. `6.3.5` and `tip` are the reference's results.
    auto words = library::makeCollection("W");
    for (const auto* name : {"android", "notebook", "orbit", "Straße 7", "x"})
    {
        words.children.push_back(library::makeResource(name));
    }
    // 6.3.5: [android]. Tip: "Search term error and".
    EXPECT_EQ(found(words, "android"), Names{"android"});
    EXPECT_EQ(found(words, "Android"), Names{"android"});
    // 6.3.5: [notebook]. Tip: NOT "ebook", so [Straße 7, W, android, orbit, x] with N = 5.
    EXPECT_EQ(found(words, "notebook"), Names{"notebook"});
    // 6.3.5: [orbit]. Tip: "Search term error or".
    EXPECT_EQ(found(words, "orbit"), Names{"orbit"});
    // 6.3.5: [android, orbit]. Tip: "Search term error AND".
    EXPECT_EQ(found(words, "ANDROID OR ORBIT"), (Names{"android", "orbit"}));
    // 6.3.5: [x]. Tip: nothing (a single character).
    EXPECT_EQ(found(words, "x"), Names{"x"});
    // 6.3.5: [Straße 7, orbit]. Tip: nothing; it reads one term "straße OR orbit" because it looks for OR in
    // "STRASSE OR ORBIT" at the offsets of the original text (lines 3667 and 3911).
    EXPECT_EQ(found(words, "straße OR orbit"), (Names{"orbit", "Straße 7"}));
    EXPECT_EQ(found(words, "NOT android"), (Names{"notebook", "orbit", "Straße 7", "x"}));

    // Queries the tip accepts or fails silently ("not found") and MoTrack reports with a position.
    EXPECT_EQ(parsed("(aa or)"), "MissingOperand@6");                 // Tip: the term "aa or".
    EXPECT_EQ(parsed("aa(bb)"), "MissingOperator@2");                 // Tip: no error and no result.
    EXPECT_EQ(parsed(R"("aa" bb)"), "MissingOperator@5");             // Tip: passes its syntax check, fails in evaluation.
    EXPECT_EQ(parsed("(aa) bb"), "MissingOperator@5");                // The same.
    EXPECT_EQ(parsed("aa AND"), "MissingOperand@6");                  // The same.
    EXPECT_EQ(parsed("aa NOT"), "MissingOperand@6");                  // The same.
    EXPECT_EQ(parsed(R"(aa "bb")"), "MissingOperator@3");             // Tip: "Search term error".
    EXPECT_EQ(parsed("aa AND AND bb"), "MissingOperand@7");           // Tip: "Search term error".
    EXPECT_EQ(parsed("aa AND bb)"), "UnmatchedClosingParenthesis@9"); // Tip: "Search term mismatched ()".
    EXPECT_EQ(parsed(R"("aa)"), "UnterminatedQuote@0");               // Tip: "Search term mismatched "".
}

// ---------------------------------------------------------------------------------------------------------------
// Result collection.

/// A query and the names MoTrack lists for it in the lab fixture.
using LabCase = std::pair<std::string_view, Names>;

TEST(LibrarySearch, ACollectionThatMatchesContributesItsRecordsAndIsNeverAResult)
{
    const auto lab = labFixture();
    // The comments give the reference run's results where they differ: the tip's N counts collections too.
    const std::vector<LabCase> cases = {
        {"mechanics", {"Ball toss", "Pendulum"}},   // Tip: N = 3. 6.3.5: [Empty mechanics, Mechanics], the collections.
        {"NOT mechanics", {"Lens", "Readme"}},      // Tip: N = 4 with Lab and Optics.
        {"mechanics AND tracker", {"Ball toss"}},   // 6.3.5: nothing; no single resource has both.
        {"mechanics AND NOT video", {"Ball toss"}}, // Tip: N = 2 with Mechanics.
        {"tracker", {"Ball toss", "Lens"}},
        {"TRACKER", {"Ball toss", "Lens"}},
        {"ada", {"Ball toss"}},
        {"author", {}},                                              // Metadata values are searched, keys are not.
        {"lab", {"Ball toss", "Pendulum", "Lens", "Readme"}},        // Tip: N = 7. 6.3.5: [Lab].
        {"empty", {}},                                               // Only the empty collection matches; 6.3.5 lists it.
        {"optics OR pendulum", {"Pendulum", "Lens"}},                // Tip: N = 3. 6.3.5: [Optics, Pendulum].
        {"collection", {"Ball toss", "Pendulum", "Lens", "Readme"}}, // The type name of every collection. Tip: N = 7.
        {"NOT collection", {}},
        {"html", {"Readme"}},
        {"video OR html", {"Pendulum", "Readme"}},
        {"unknown", {}},
        {"toss ball", {}},
        {"ball toss", {"Ball toss"}},
        {"\"ball  toss\"", {}},
        {"lab AND optics AND lens AND tracker", {"Lens"}}, // 6.3.5: nothing.
    };
    for (const auto& [query, expected] : cases)
    {
        EXPECT_EQ(found(lab, query), expected) << "query: " << query;
    }
}

/// The tip's result for one term and for NOT, transcribed from LibraryBrowser.java at d49c6ec:
/// `searchCollectionText` (3926-3949), `addWithAllChildren` with its empty `if` (3951-3961), the NOT universe
/// (`doOp`, 3884-3895), the `hasSelectedResources` filter and the clones under the result node (3523-3547,
/// `LibraryCollection.getClone(selected)`). Pointers stand for Java's object sets.
class TipResult
{
  public:
    using Set = std::vector<const Resource*>;

    [[nodiscard]] static Set termSet(const Resource& collection, std::string_view lowerCaseTerm)
    {
        Set selected;
        searchCollectionText(collection, lowerCaseTerm, selected);
        return selected;
    }

    [[nodiscard]] static Set complement(const Resource& collection, const Set& selected)
    {
        Set all;
        addWithAllChildren(collection, all);
        Set rest;
        for (const auto* resource : all)
        {
            if (!contains(selected, resource))
            {
                rest.push_back(resource);
            }
        }
        return rest;
    }

    /// The final result: members without a selected record below them are removed.
    [[nodiscard]] static Set filtered(const Set& selected)
    {
        Set kept;
        for (const auto* resource : selected)
        {
            if (hasSelectedResources(*resource, selected))
            {
                kept.push_back(resource);
            }
        }
        return kept;
    }

    /// Every record name shown under the result node, once per place it is listed.
    [[nodiscard]] static Names listedRecords(const Set& result)
    {
        Names names;
        for (const auto* resource : result)
        {
            appendClone(*resource, result, names);
        }
        std::ranges::sort(names);
        return names;
    }

  private:
    [[nodiscard]] static bool contains(const Set& set, const Resource* resource)
    {
        return std::ranges::find(set, resource) != set.end();
    }

    [[nodiscard]] static bool matches(const Resource& resource, std::string_view lowerCaseTerm)
    {
        const auto lower = [](std::string_view text)
        {
            std::string out(text);
            std::ranges::transform(out, out.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
            return out;
        };
        return lower(resource.name).find(lowerCaseTerm) != std::string::npos ||
               lower(library::resourceTypeName(library::effectiveType(resource))).find(lowerCaseTerm) != std::string::npos;
    }

    static void addWithAllChildren(const Resource& resource, Set& found)
    {
        // `if (resource.getResourceCount() == 0);` ends at its semicolon, so this runs for collections too.
        found.push_back(&resource);
        for (const auto& child : resource.children)
        {
            addWithAllChildren(child, found);
        }
    }

    static void searchCollectionText(const Resource& collection, std::string_view term, Set& found)
    {
        if (matches(collection, term))
        {
            addWithAllChildren(collection, found);
            return;
        }
        for (const auto& record : collection.children)
        {
            if (record.isCollection())
            {
                searchCollectionText(record, term, found);
            }
            else if (matches(record, term))
            {
                found.push_back(&record);
            }
        }
    }

    [[nodiscard]] static bool hasSelectedResources(const Resource& resource, const Set& selected)
    {
        if (!resource.isCollection())
        {
            return contains(selected, &resource);
        }
        return std::ranges::any_of(resource.children,
                                   [&selected](const Resource& child)
                                   { return child.children.empty() ? contains(selected, &child) : hasSelectedResources(child, selected); });
    }

    static void appendClone(const Resource& resource, const Set& selected, Names& names)
    {
        if (!resource.isCollection())
        {
            names.push_back(resource.name);
            return;
        }
        for (const auto& child : resource.children)
        {
            if (contains(selected, &child))
            {
                appendClone(child, selected, names);
            }
        }
    }
};

TEST(LibrarySearch, ListsAndCountsEachRecordOnceWhereTheTipRepeatsNestedRecords)
{
    // MoTrack #418 (osp#65). The reference run printed for `collection`:
    //   N=4 set=[C, S, r1, r2] listing=[C{S{r1},r2}, S{r1}, r1, r2]
    // and for `NOT r1`:  N=2 set=[C, r2] listing=[C{r2}, r2].
    const auto root = nestedFixture();

    const auto everything = TipResult::filtered(TipResult::termSet(root, "collection"));
    EXPECT_EQ(everything.size(), 4U); // The tip's N: two collections and two records.
    EXPECT_EQ(TipResult::listedRecords(everything), (Names{"r1", "r1", "r1", "r2", "r2"}));

    const auto matches = library::searchResources(mustParse("collection"), root);
    EXPECT_EQ(matches.total, 2U);
    EXPECT_EQ(matches.listed, (std::vector<ResourcePath>{{0, 0}, {1}}));
    EXPECT_EQ(listedNames(root, matches), (Names{"r1", "r2"}));

    const auto negated = TipResult::filtered(TipResult::complement(root, TipResult::termSet(root, "r1")));
    EXPECT_EQ(negated.size(), 2U); // The tip's N counts "C".
    EXPECT_EQ(TipResult::listedRecords(negated), (Names{"r2", "r2"}));

    const auto withoutFirst = library::searchResources(mustParse("NOT r1"), root);
    EXPECT_EQ(withoutFirst.total, 1U);
    EXPECT_EQ(withoutFirst.listed, (std::vector<ResourcePath>{{1}}));

    // A nested collection that matches. Reference run for `"S"`: N=2 set=[S, r1]; 6.3.5 lists the collection S
    // alone for `S`, which the tip cannot read (one character).
    const auto inner = TipResult::filtered(TipResult::termSet(root, "s"));
    EXPECT_EQ(inner.size(), 2U);
    EXPECT_EQ(TipResult::listedRecords(inner), (Names{"r1", "r1"}));
    EXPECT_EQ(found(root, R"("S")"), Names{"r1"});
    EXPECT_EQ(found(root, "s"), Names{"r1"});
    EXPECT_EQ(found(root, R"("S" AND r1)"), Names{"r1"}); // Reference run: tip [r1]; 6.3.5 nothing.
    EXPECT_EQ(found(root, R"("C" AND r1)"), Names{"r1"}); // The same.
    EXPECT_EQ(found(root, R"(NOT "S")"), Names{"r2"});    // Tip: N=2 set=[C, r2].
    EXPECT_EQ(found(root, "r1 OR r2"), (Names{"r1", "r2"}));
    EXPECT_EQ(found(root, R"("S" OR r1 OR "C" OR collection)"), (Names{"r1", "r2"})); // Tip: N=4. 6.3.5: [C, S, r1].

    // The same on the larger fixture, for terms and their negations. `tipCount` is the N the reference run
    // printed (0 where it reported "not found"). MoTrack's records are exactly the records of the tip's set, each
    // once, and the tip's N is larger by the collections it counts.
    using TipCount = std::tuple<std::string_view, std::size_t, std::size_t>; // Term, N, N of its negation.
    static constexpr auto COUNTS = std::to_array<TipCount>({
        {"mechanics", 3, 4},
        {"lab", 7, 0},
        {"optics", 2, 5},
        {"tracker", 2, 4},
        {"collection", 7, 0},
        {"lens", 1, 5},
        {"readme", 1, 6},
        {"empty", 0, 7},
        {"video", 1, 6},
        {"html", 1, 6},
    });
    const auto lab = labFixture();
    std::size_t collectionsCounted = 0;
    for (const auto& [term, tipCount, tipCountNegated] : COUNTS)
    {
        for (const bool negate : {false, true})
        {
            auto set = TipResult::termSet(lab, term);
            if (negate)
            {
                set = TipResult::complement(lab, set);
            }
            const auto result = TipResult::filtered(set);
            const auto text = std::string(negate ? "NOT " : "") + std::string(term);
            EXPECT_EQ(result.size(), negate ? tipCountNegated : tipCount) << text;

            Names tipRecords;
            for (const auto* resource : result)
            {
                if (!resource->isCollection())
                {
                    tipRecords.push_back(resource->name);
                }
            }
            std::ranges::sort(tipRecords);
            auto mine = found(lab, text);
            std::ranges::sort(mine);
            EXPECT_EQ(mine, tipRecords) << text;
            EXPECT_GE(TipResult::listedRecords(result).size(), mine.size()) << text;
            collectionsCounted += result.size() - tipRecords.size();
        }
    }
    EXPECT_GT(collectionsCounted, 0U);
}

TEST(LibrarySearch, SearchesNameTypeNameAndMetadataValuesOnly)
{
    auto record = library::makeResource("Projectile");
    record.description = "<p>quantum</p>";
    record.basePath = "https://example.org/quantum/";
    record.htmlPath = "quantum.html";
    record.target = "quantum.trz";
    record.type = ResourceType::Tracker;
    record.thumbnail = "quantum.png";
    library::setProperty(record, "quantum", "quantum");
    library::addMetadata(record, {.key = "Keywords", .value = "gravity, parabola"});
    library::addMetadata(record, {.key = "quantumKey", .value = "Second Value"});
    auto root = library::makeCollection("");
    root.children = {record};

    EXPECT_EQ(found(root, "projectile"), Names{"Projectile"});
    EXPECT_EQ(found(root, "tracker"), Names{"Projectile"});
    EXPECT_EQ(found(root, "parabola"), Names{"Projectile"});
    EXPECT_EQ(found(root, "\"gravity, parabola\""), Names{"Projectile"});
    EXPECT_EQ(found(root, "second value"), Names{"Projectile"});
    EXPECT_EQ(found(root, "parabola AND second AND projectile AND tracker"), Names{"Projectile"});
    EXPECT_EQ(found(root, "quantum"), Names{});
    EXPECT_EQ(found(root, "keywords"), Names{});
    EXPECT_EQ(found(root, "example.org"), Names{});
    EXPECT_EQ(found(root, "trz"), Names{});
    // A term must lie inside one field.
    EXPECT_EQ(found(root, "\"projectile tracker\""), Names{});
    EXPECT_EQ(found(root, "\"parabola second\""), Names{});

    // Every type is found by its OSP name.
    static constexpr auto TYPES = std::to_array<std::pair<ResourceType, std::string_view>>({
        {ResourceType::Unknown, "unknown"},
        {ResourceType::Tracker, "tracker"},
        {ResourceType::Ejs, "ejs"},
        {ResourceType::Video, "video"},
        {ResourceType::Image, "image"},
        {ResourceType::Html, "html"},
        {ResourceType::Pdf, "pdf"},
        {ResourceType::Data, "data"},
        {ResourceType::Url, "url"},
    });
    auto typed = library::makeCollection("");
    for (std::size_t index = 0; index < TYPES.size(); ++index)
    {
        auto resource = library::makeResource("#" + std::to_string(index));
        resource.type = TYPES[index].first;
        typed.children.push_back(std::move(resource));
    }
    for (std::size_t index = 0; index < TYPES.size(); ++index)
    {
        EXPECT_EQ(found(typed, TYPES[index].second), Names{"#" + std::to_string(index)}) << TYPES[index].second;
    }
    EXPECT_EQ(found(typed, "collection").size(), TYPES.size());
}

TEST(LibrarySearch, TheRootsDisplayNameIsSearchedWhenGiven)
{
    auto root = library::makeCollection("");
    root.children = {library::makeResource("one"), library::makeCollection("inner")};
    root.children[1].children = {library::makeResource("two")};

    EXPECT_EQ(found(root, "physlets"), Names{});
    const library::SearchOptions titled{.rootDisplayName = "physlets.org: tracker_library.xml"};
    EXPECT_EQ(found(root, "physlets", titled), (Names{"one", "two"}));
    EXPECT_EQ(found(root, "TRACKER_LIBRARY", titled), (Names{"one", "two"}));
    EXPECT_EQ(found(root, "NOT physlets", titled), Names{});
    EXPECT_EQ(found(root, "one AND physlets", titled), Names{"one"});

    // A root that is a single record is searched as such; its path is empty.
    auto single = library::makeResource("Solo");
    single.type = ResourceType::Video;
    const auto alone = library::searchResources(mustParse("solo AND video"), single);
    EXPECT_EQ(alone.total, 1U);
    EXPECT_EQ(alone.listed, std::vector<ResourcePath>{ResourcePath{}});
    EXPECT_EQ(library::resourceAt(single, alone.listed.front()), &single);
    EXPECT_EQ(library::searchResources(mustParse("NOT solo"), single).total, 0U);
    EXPECT_EQ(library::searchResources(mustParse("tab title"), single, {.rootDisplayName = "Tab title"}).total, 1U);

    // An empty collection and a blank query find nothing.
    EXPECT_EQ(library::searchResources(mustParse("NOT x"), library::makeCollection("x")), library::SearchMatches{});
    EXPECT_EQ(library::searchResources(library::SearchQuery{}, flatFixture()), library::SearchMatches{});
    EXPECT_EQ(library::searchResources(mustParse("  "), flatFixture()), library::SearchMatches{});
}

TEST(LibrarySearch, FoldsAsciiCaseOnlyUnlessTheCallerSuppliesAFolding)
{
    auto root = library::makeCollection("Cours");
    for (const auto* name : {"École Polytechnique", "ÉNERGIE", "énergie cinétique", "300 \xE2\x84\xAA", "古典力学入門", "İstanbul", "Maße"})
    {
        root.children.push_back(library::makeResource(name));
    }

    // ASCII letters fold; other letters must be written as stored. Java's toLowerCase would find all of these.
    EXPECT_EQ(found(root, "POLYTECHNIQUE"), Names{"École Polytechnique"});
    EXPECT_EQ(found(root, "École"), Names{"École Polytechnique"});
    EXPECT_EQ(found(root, "ÉCOLE"), Names{"École Polytechnique"}); // É is untouched, "COLE" folds.
    EXPECT_EQ(found(root, "école"), Names{});                      // Java: [École Polytechnique].
    EXPECT_EQ(found(root, "énergie"), Names{"énergie cinétique"}); // Java: also ÉNERGIE.
    EXPECT_EQ(found(root, "\"300 k\""), Names{});                  // Java lowers the Kelvin sign U+212A to k.
    EXPECT_EQ(found(root, "\"300 \xE2\x84\xAA\""), Names{"300 \xE2\x84\xAA"});
    EXPECT_EQ(found(root, "力学"), Names{"古典力学入門"});
    EXPECT_EQ(found(root, "力学 AND NOT 入門"), Names{});
    EXPECT_EQ(found(root, "istanbul"), Names{}); // Java: "İ" lowers to i and U+0307, so it does not find it either.
    EXPECT_EQ(found(root, "maße"), Names{"Maße"});
    EXPECT_EQ(found(root, "masse"), Names{}); // Neither Java's toLowerCase nor MoTrack expands ß.
    // A term never matches part of a character: é is C3 A9, and © (C2 A9) shares only its last byte.
    EXPECT_EQ(found(root, "©"), Names{});

    // The service's hook: here a toy folding that also lowers É.
    const library::SearchOptions folding{.fold = [](std::string_view text)
                                         {
                                             auto folded = library::asciiLower(text);
                                             for (auto position = folded.find("É"); position != std::string::npos;
                                                  position = folded.find("É", position))
                                             {
                                                 folded.replace(position, 2, "é");
                                             }
                                             return folded;
                                         }};
    EXPECT_EQ(found(root, "école", folding), Names{"École Polytechnique"});
    EXPECT_EQ(found(root, "énergie", folding), (Names{"ÉNERGIE", "énergie cinétique"}));
    EXPECT_EQ(found(root, "ÉNERGIE AND NOT cinétique", folding), Names{"ÉNERGIE"});

    // A term that folds to nothing matches nothing, like the empty term, instead of matching everything.
    const library::SearchOptions dropDigits{.fold = [](std::string_view text)
                                            {
                                                std::string out;
                                                std::ranges::copy_if(
                                                    text, std::back_inserter(out), [](char c) { return c < '0' || c > '9'; });
                                                return out;
                                            }};
    EXPECT_EQ(found(root, "300", dropDigits), Names{});
    EXPECT_EQ(found(root, "\"\""), Names{});
    EXPECT_EQ(found(root, "NOT \"\"").size(), 7U);
    EXPECT_EQ(found(root, "NOT 300", dropDigits).size(), 7U);
}

TEST(LibrarySearch, ListsInDocumentOrderUpToTheLimitAndCountsTheRest)
{
    const auto root = flatFixture();
    const auto everything = mustParse("NOT zz");
    const auto all = library::searchResources(everything, root);
    EXPECT_EQ(all.total, 16U);
    ASSERT_EQ(all.listed.size(), 16U);
    for (std::size_t index = 0; index < 16; ++index)
    {
        EXPECT_EQ(all.listed[index], ResourcePath{index});
    }

    const auto firstFive = library::searchResources(everything, root, {.maxListed = 5});
    EXPECT_EQ(firstFive.total, 16U);
    EXPECT_EQ(listedNames(root, firstFive), (Names{"-", "aa", "bb", "aabb", "cc"}));
    const auto countOnly = library::searchResources(everything, root, {.maxListed = 0});
    EXPECT_EQ(countOnly.total, 16U);
    EXPECT_TRUE(countOnly.listed.empty());

    // The design's bound: 5,000 listed, the rest counted.
    EXPECT_EQ(library::MAX_SEARCH_RESULTS_LISTED, 5000U);
    auto large = library::makeCollection("large");
    auto group = library::makeCollection("group");
    for (int index = 0; index < 2503; ++index)
    {
        group.children.push_back(library::makeResource("item"));
    }
    large.children = {group, library::makeResource("between"), group};
    const auto many = library::searchResources(mustParse("item OR between"), large);
    EXPECT_EQ(many.total, 5007U);
    ASSERT_EQ(many.listed.size(), 5000U);
    EXPECT_EQ(many.listed.front(), (ResourcePath{0, 0}));
    EXPECT_EQ(many.listed[2503], ResourcePath{1});
    EXPECT_EQ(many.listed.back(), (ResourcePath{2, 2495}));

    // Document order through nested collections: a collection's records come where the collection stands.
    const auto lab = labFixture();
    EXPECT_EQ(library::searchResources(mustParse("NOT zz"), lab).listed, (std::vector<ResourcePath>{{0, 0}, {0, 1}, {1, 0}, {3}}));
}

TEST(LibrarySearch, ResourceAtFollowsAPathOrReturnsNull)
{
    const auto lab = labFixture();
    EXPECT_EQ(library::resourceAt(lab, {}), &lab);
    EXPECT_EQ(library::resourceAt(lab, ResourcePath{0, 1})->name, "Pendulum");
    EXPECT_EQ(library::resourceAt(lab, ResourcePath{2})->name, "Empty mechanics");
    EXPECT_EQ(library::resourceAt(lab, ResourcePath{4}), nullptr);
    EXPECT_EQ(library::resourceAt(lab, ResourcePath{2, 0}), nullptr);
    EXPECT_EQ(library::resourceAt(lab, ResourcePath{3, 0}), nullptr);
    EXPECT_EQ(library::resourceAt(lab, ResourcePath{0, 1, 0, 0}), nullptr);
}

TEST(LibrarySearch, StopsWhenCancelled)
{
    const auto root = flatFixture();
    const auto everything = mustParse("NOT zz");

    const auto never = library::searchResources(everything, root, {.cancelled = [] { return false; }});
    EXPECT_FALSE(never.cancelled);
    EXPECT_EQ(never.total, 16U);

    const auto atOnce = library::searchResources(everything, root, {.cancelled = [] { return true; }});
    EXPECT_TRUE(atOnce.cancelled);
    EXPECT_EQ(atOnce.total, 0U);
    EXPECT_TRUE(atOnce.listed.empty());

    // The flag is polled before every resource: the root, then each child.
    int polls = 0;
    const auto partial = library::searchResources(everything, root, {.cancelled = [&polls] { return ++polls > 6; }});
    EXPECT_TRUE(partial.cancelled);
    EXPECT_EQ(partial.total, 5U);
    EXPECT_EQ(listedNames(root, partial), (Names{"-", "aa", "bb", "aabb", "cc"}));
    EXPECT_EQ(polls, 7);

    polls = 0;
    const auto single = library::makeResource("solo");
    EXPECT_TRUE(library::searchResources(mustParse("solo"), single, {.cancelled = [&polls] { return ++polls > 0; }}).cancelled);
    EXPECT_EQ(polls, 1);
}

TEST(LibrarySearch, WalksADeepTreeWithoutRecursion)
{
    // 300 nested collections; the term is found in the outermost one and inherited all the way down.
    auto tree = library::makeResource("leaf");
    for (int level = 0; level < 300; ++level)
    {
        auto collection = library::makeCollection(level == 299 ? "outermost" : "level");
        collection.children.push_back(std::move(tree));
        collection.children.push_back(library::makeResource("side"));
        tree = std::move(collection);
    }
    const auto matches = library::searchResources(mustParse("outermost AND leaf"), tree);
    EXPECT_EQ(matches.total, 1U);
    ASSERT_EQ(matches.listed.size(), 1U);
    EXPECT_EQ(matches.listed.front(), ResourcePath(300, 0));
    EXPECT_EQ(library::resourceAt(tree, matches.listed.front())->name, "leaf");
    EXPECT_EQ(library::searchResources(mustParse("outermost"), tree).total, 301U);
    EXPECT_EQ(library::searchResources(mustParse("NOT level"), tree).total, 1U); // Only the outermost "side".
}

// ---------------------------------------------------------------------------------------------------------------
// Random queries against an evaluator written here, independently of the parser.

/// A boolean expression over the terms aa, bb, cc, dd.
struct Formula
{
    char kind = 't'; ///< 't' term, '!' not, '&' and, '|' or.
    std::size_t term = 0;
    std::vector<Formula> operands{};
};

constexpr std::array<std::string_view, 4> FORMULA_TERMS = {"aa", "bb", "cc", "dd"};

[[nodiscard]] Formula randomFormula(Dice& dice, int depth)
{
    const auto choice = depth == 0 ? 0 : dice.below(7);
    if (choice < 2)
    {
        return {.kind = 't', .term = dice.below(FORMULA_TERMS.size())};
    }
    if (choice == 2)
    {
        return {.kind = '!', .operands = {randomFormula(dice, depth - 1)}};
    }
    Formula formula{.kind = choice < 5 ? '&' : '|'};
    const auto operands = 2 + dice.below(2);
    for (std::size_t index = 0; index < operands; ++index)
    {
        formula.operands.push_back(randomFormula(dice, depth - 1));
    }
    return formula;
}

[[nodiscard]] bool holds(const Formula& formula, std::size_t containedTerms)
{
    switch (formula.kind)
    {
    case 't':
        return ((containedTerms >> formula.term) & 1U) != 0;
    case '!':
        return !holds(formula.operands.front(), containedTerms);
    case '&':
        return std::ranges::all_of(formula.operands, [containedTerms](const Formula& operand) { return holds(operand, containedTerms); });
    default:
        return std::ranges::any_of(formula.operands, [containedTerms](const Formula& operand) { return holds(operand, containedTerms); });
    }
}

/// Writes the formula as a query, choosing a spelling for every operator and term at random. `parent` is the
/// operator around it ('\0' at the top); parentheses are added where the grammar needs them and sometimes
/// where it does not.
void writeFormula(const Formula& formula, char parent, Dice& dice, std::string& out)
{
    const bool lowerRank = (parent == '&' && formula.kind == '|') || (parent == '!' && (formula.kind == '&' || formula.kind == '|'));
    // A nested chain of the same operator needs no parentheses for its meaning, and gets them at random.
    const bool parentheses = lowerRank || dice.below(6) == 0;
    if (parentheses)
    {
        out += dice.coin() ? "(" : "( ";
    }
    switch (formula.kind)
    {
    case 't':
    {
        const auto name = FORMULA_TERMS[formula.term];
        if (dice.below(3) == 0)
        {
            out += '"';
            out += name;
            out += '"';
        }
        else if (dice.below(4) == 0)
        {
            out += static_cast<char>(name[0] - 'a' + 'A'); // Case is for the matcher to fold.
            out += name.substr(1);
        }
        else
        {
            out += name;
        }
        break;
    }
    case '!':
    {
        static constexpr std::array<std::string_view, 5> SPELLINGS = {"NOT ", "not ", "Not  ", "!", "! "};
        out += SPELLINGS[dice.below(SPELLINGS.size())];
        writeFormula(formula.operands.front(), '!', dice, out);
        break;
    }
    default:
    {
        static constexpr std::array<std::string_view, 6> AND_SPELLINGS = {" AND ", " and ", "  And  ", "&", " & ", " &"};
        static constexpr std::array<std::string_view, 6> OR_SPELLINGS = {" OR ", " or ", "  oR  ", "|", " | ", "| "};
        for (std::size_t index = 0; index < formula.operands.size(); ++index)
        {
            const auto& operand = formula.operands[index];
            if (index > 0)
            {
                // Before a negation without parentheses the AND may be left out.
                std::string next;
                writeFormula(operand, formula.kind, dice, next);
                const bool startsWithNot =
                    next.starts_with('!') || next.starts_with("NOT") || next.starts_with("not") || next.starts_with("Not");
                if (formula.kind == '&' && startsWithNot && dice.coin())
                {
                    out += ' ';
                }
                else
                {
                    out += formula.kind == '&' ? AND_SPELLINGS[dice.below(6)] : OR_SPELLINGS[dice.below(6)];
                }
                out += next;
                continue;
            }
            writeFormula(operand, formula.kind, dice, out);
        }
        break;
    }
    }
    if (parentheses)
    {
        out += dice.coin() ? ")" : " )";
    }
}

TEST(LibrarySearch, RandomQueriesAgreeWithAnIndependentEvaluator)
{
    const auto root = flatFixture();
    Dice dice(418);
    for (int round = 0; round < 3000; ++round)
    {
        const auto formula = randomFormula(dice, 1 + static_cast<int>(dice.below(3))); // At most 27 terms.
        std::string text;
        writeFormula(formula, '\0', dice, text);
        const auto query = library::parseSearchQuery(text);
        ASSERT_TRUE(query.has_value()) << text << " -> " << parsed(text);

        // One record at a time through the predicate. The terms arrive as written, so fold their case here.
        Names expected;
        for (std::size_t mask = 0; mask < 16; ++mask)
        {
            const bool wanted = holds(formula, mask);
            const bool got = query->matches(
                [mask](std::string_view term)
                {
                    for (std::size_t index = 0; index < FORMULA_TERMS.size(); ++index)
                    {
                        if (library::asciiLower(term) == FORMULA_TERMS[index])
                        {
                            return ((mask >> index) & 1U) != 0;
                        }
                    }
                    ADD_FAILURE() << "unexpected term " << term;
                    return false;
                });
            ASSERT_EQ(got, wanted) << text << " for record " << flatName(mask);
            if (wanted)
            {
                expected.push_back(flatName(mask));
            }
        }
        // The whole collection at once.
        ASSERT_EQ(found(root, text), expected) << text;
        // And through the canonical spelling.
        const auto canonical = library::formatSearchQuery(*query);
        const auto again = library::parseSearchQuery(canonical);
        ASSERT_TRUE(again.has_value()) << canonical;
        ASSERT_EQ(*again, *query) << text << " -> " << canonical;
    }
}

/// A random tree of collections and records whose names, types and metadata hold some of the four terms.
[[nodiscard]] Resource randomTree(Dice& dice, int depth)
{
    const auto decorate = [&dice](Resource& resource)
    {
        static constexpr std::array<std::string_view, 6> WORDS = {"aa", "BB", "cC", "dd", "xx", "a a"};
        resource.name =
            std::string(WORDS[dice.below(WORDS.size())]) + (dice.coin() ? std::string(" ") + std::string(WORDS[dice.below(6)]) : "");
        if (dice.below(3) == 0)
        {
            library::addMetadata(resource, {.key = "aa bb cc dd", .value = std::string(WORDS[dice.below(WORDS.size())])});
        }
    };
    if (depth == 0 || dice.below(3) == 0)
    {
        auto record = library::makeResource("");
        decorate(record);
        return record;
    }
    auto collection = library::makeCollection("");
    decorate(collection);
    const auto children = dice.below(5);
    for (std::size_t index = 0; index < children; ++index)
    {
        collection.children.push_back(randomTree(dice, depth - 1));
    }
    return collection;
}

/// The terms a resource holds itself: bit i for FORMULA_TERMS[i], compared without regard to ASCII case.
[[nodiscard]] std::size_t ownTerms(const Resource& resource)
{
    const auto holdsTerm = [](std::string_view text, std::string_view term)
    {
        return !std::ranges::search(
                    text, term, [](char left, char right) { return (left >= 'A' && left <= 'Z' ? left + 32 : left) == right; })
                    .empty();
    };
    std::size_t terms = 0;
    for (std::size_t index = 0; index < FORMULA_TERMS.size(); ++index)
    {
        bool held = holdsTerm(resource.name, FORMULA_TERMS[index]);
        for (const auto& data : resource.metadata)
        {
            held = held || holdsTerm(data.value, FORMULA_TERMS[index]);
        }
        terms |= held ? std::size_t{1} << index : 0U;
    }
    return terms;
}

/// The reference walk: a record matches when the formula holds for the terms it or an enclosing collection has.
void expectedMatches(
    const Resource& resource, std::size_t inherited, ResourcePath& path, const Formula& formula, std::vector<ResourcePath>& matches)
{
    const auto terms = inherited | ownTerms(resource);
    if (!resource.isCollection())
    {
        if (holds(formula, terms))
        {
            matches.push_back(path);
        }
        return;
    }
    for (std::size_t index = 0; index < resource.children.size(); ++index)
    {
        path.push_back(index);
        expectedMatches(resource.children[index], terms, path, formula, matches);
        path.pop_back();
    }
}

TEST(LibrarySearch, RandomTreesAgreeWithAnIndependentWalk)
{
    Dice dice(92);
    std::size_t matched = 0;
    for (int round = 0; round < 1500; ++round)
    {
        const auto tree = randomTree(dice, 4);
        const auto formula = randomFormula(dice, 3);
        std::string text;
        writeFormula(formula, '\0', dice, text);
        const auto query = library::parseSearchQuery(text);
        ASSERT_TRUE(query.has_value()) << text;

        std::vector<ResourcePath> expected;
        ResourcePath path;
        expectedMatches(tree, 0, path, formula, expected);
        const auto matches = library::searchResources(*query, tree);
        ASSERT_EQ(matches.listed, expected) << text;
        ASSERT_EQ(matches.total, expected.size()) << text;
        matched += expected.size();
    }
    EXPECT_GT(matched, 500U);
}

} // namespace
