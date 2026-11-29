#include "library/search.hpp"

#include "library/java_string.hpp"

#include <algorithm>
#include <utility>

namespace motrack::library
{
namespace
{

using ParseResult = osp::Expected<SearchExpression, SearchSyntaxError>;

enum class TokenKind : std::uint8_t
{
    Term,
    And,
    Or,
    Not,
    Open,
    Close,
    UnterminatedQuote,
    End,
};

struct Token
{
    TokenKind kind = TokenKind::End;
    std::size_t offset = 0; ///< Where the token starts in the query.
    std::size_t begin = 0;  ///< Term only: the term's text is [begin, end).
    std::size_t end = 0;
    bool quoted = false;
};

/// The characters that end a word outside quotes (the tip's `operators`, line 3647, plus the space and the
/// quote).
[[nodiscard]] constexpr bool endsWord(char character) noexcept
{
    return character == ' ' || character == '(' || character == ')' || character == '&' || character == '|' || character == '!' ||
           character == '"';
}

[[nodiscard]] constexpr char asciiUpper(char character) noexcept
{
    return character >= 'a' && character <= 'z' ? static_cast<char>(character - 'a' + 'A') : character;
}

/// `word` spells `upperCaseName` in any ASCII case.
[[nodiscard]] constexpr bool spells(std::string_view word, std::string_view upperCaseName) noexcept
{
    return std::ranges::equal(word, upperCaseName, [](char left, char right) { return asciiUpper(left) == right; });
}

[[nodiscard]] constexpr TokenKind wordKind(std::string_view word) noexcept
{
    if (spells(word, "AND"))
    {
        return TokenKind::And;
    }
    if (spells(word, "OR"))
    {
        return TokenKind::Or;
    }
    if (spells(word, "NOT"))
    {
        return TokenKind::Not;
    }
    return TokenKind::Term;
}

/// The token of a character that ends a word and is neither the space nor the quote.
[[nodiscard]] constexpr TokenKind symbolKind(char character) noexcept
{
    if (character == '(')
    {
        return TokenKind::Open;
    }
    if (character == ')')
    {
        return TokenKind::Close;
    }
    if (character == '&')
    {
        return TokenKind::And;
    }
    return character == '|' ? TokenKind::Or : TokenKind::Not;
}

/// `String.trim`: Java strips every leading and trailing char <= U+0020.
[[nodiscard]] constexpr bool javaTrims(char character) noexcept
{
    return static_cast<unsigned char>(character) <= 0x20U;
}

/// Splits the query into tokens in one pass. The list always ends with `End`, whose offset is the end of the
/// trimmed query. An unterminated quote ends the list early with its own token so that the parser reports the
/// first error in reading order.
[[nodiscard]] std::vector<Token> tokenize(std::string_view text)
{
    std::size_t first = 0;
    std::size_t last = text.size();
    while (first < last && javaTrims(text[first]))
    {
        ++first;
    }
    while (last > first && javaTrims(text[last - 1]))
    {
        --last;
    }

    std::vector<Token> tokens;
    std::size_t position = first;
    while (position < last)
    {
        const char character = text[position];
        if (character == ' ')
        {
            ++position;
            continue;
        }
        if (character == '"')
        {
            const auto closing = text.find('"', position + 1);
            if (closing == std::string_view::npos || closing >= last)
            {
                tokens.push_back({.kind = TokenKind::UnterminatedQuote, .offset = position});
                break;
            }
            tokens.push_back({.kind = TokenKind::Term, .offset = position, .begin = position + 1, .end = closing, .quoted = true});
            position = closing + 1;
            continue;
        }
        if (endsWord(character))
        {
            tokens.push_back({.kind = symbolKind(character), .offset = position});
            ++position;
            continue;
        }

        std::size_t wordEnd = position + 1;
        while (wordEnd < last && !endsWord(text[wordEnd]))
        {
            ++wordEnd;
        }
        const auto kind = wordKind(text.substr(position, wordEnd - position));
        if (kind != TokenKind::Term)
        {
            tokens.push_back({.kind = kind, .offset = position});
        }
        else if (!tokens.empty() && tokens.back().kind == TokenKind::Term && !tokens.back().quoted)
        {
            // Only spaces lie between the previous word and this one: the phrase continues (tip lines 3773-3783).
            tokens.back().end = wordEnd;
        }
        else
        {
            tokens.push_back({.kind = TokenKind::Term, .offset = position, .begin = position, .end = wordEnd});
        }
        position = wordEnd;
    }
    tokens.push_back({.kind = TokenKind::End, .offset = last});
    return tokens;
}

/// Recursive descent over the tokens. One parenthesis level costs four frames, and `m_Nesting` stops at
/// `MAX_SEARCH_NESTING`; a run of `NOT` is a loop.
class Parser
{
  public:
    Parser(std::string_view text, std::span<const Token> tokens) : m_Text(text), m_Tokens(tokens)
    {}

    [[nodiscard]] ParseResult parseQuery()
    {
        auto expression = parseDisjunction();
        if (!expression)
        {
            return expression;
        }
        // parseDisjunction stops only at End, at `)` or where an operator is missing.
        if (current().kind == TokenKind::Close)
        {
            return fail(SearchSyntaxErrorCode::UnmatchedClosingParenthesis);
        }
        if (current().kind != TokenKind::End)
        {
            return failAtOperand();
        }
        return expression;
    }

  private:
    [[nodiscard]] const Token& current() const noexcept
    {
        return m_Tokens[m_Next];
    }

    void advance() noexcept
    {
        ++m_Next; // Never past End: no caller advances over it.
    }

    [[nodiscard]] ParseResult fail(SearchSyntaxErrorCode code) const
    {
        return fail(code, current().offset);
    }

    [[nodiscard]] static ParseResult fail(SearchSyntaxErrorCode code, std::size_t offset)
    {
        return osp::Unexpected(SearchSyntaxError{.code = code, .offset = offset});
    }

    /// The error for an operand that follows another operand directly. A quote that never closes is reported as
    /// that, whatever stands before it.
    [[nodiscard]] ParseResult failAtOperand() const
    {
        return fail(current().kind == TokenKind::UnterminatedQuote ? SearchSyntaxErrorCode::UnterminatedQuote
                                                                   : SearchSyntaxErrorCode::MissingOperator);
    }

    /// One node for `operands` joined by `op`, or the single operand itself.
    [[nodiscard]] static SearchExpression joined(SearchOperator op, std::vector<SearchExpression> operands)
    {
        if (operands.size() == 1)
        {
            return std::move(operands.front());
        }
        return SearchExpression{.op = op, .operands = std::move(operands)};
    }

    [[nodiscard]] ParseResult parseDisjunction()
    {
        std::vector<SearchExpression> operands;
        while (true)
        {
            auto operand = parseConjunction();
            if (!operand)
            {
                return operand;
            }
            operands.push_back(std::move(*operand));
            if (current().kind != TokenKind::Or)
            {
                break;
            }
            advance();
        }
        return joined(SearchOperator::Or, std::move(operands));
    }

    [[nodiscard]] ParseResult parseConjunction()
    {
        std::vector<SearchExpression> operands;
        while (true)
        {
            auto operand = parseNegation();
            if (!operand)
            {
                return operand;
            }
            operands.push_back(std::move(*operand));
            if (current().kind == TokenKind::And)
            {
                advance();
            }
            else if (current().kind != TokenKind::Not)
            {
                break; // `a NOT b` is `a AND NOT b` (the tip inserts the AND, lines 3700-3703).
            }
        }
        return joined(SearchOperator::And, std::move(operands));
    }

    [[nodiscard]] ParseResult parseNegation()
    {
        std::size_t negations = 0;
        while (current().kind == TokenKind::Not)
        {
            if (m_Nesting + negations == MAX_SEARCH_NESTING)
            {
                return fail(SearchSyntaxErrorCode::NestedTooDeeply);
            }
            ++negations;
            advance();
        }
        m_Nesting += negations;
        auto operand = parsePrimary();
        m_Nesting -= negations;
        if (!operand)
        {
            return operand;
        }
        auto expression = std::move(*operand);
        for (; negations > 0; --negations)
        {
            std::vector<SearchExpression> negated;
            negated.push_back(std::move(expression));
            expression = SearchExpression{.op = SearchOperator::Not, .operands = std::move(negated)};
        }
        return expression;
    }

    [[nodiscard]] ParseResult parsePrimary()
    {
        const Token token = current();
        switch (token.kind)
        {
        case TokenKind::Term:
            if (m_Terms == MAX_SEARCH_TERMS)
            {
                return fail(SearchSyntaxErrorCode::TooManyTerms);
            }
            ++m_Terms;
            advance();
            return SearchExpression{.op = SearchOperator::Term, .text = std::string(m_Text.substr(token.begin, token.end - token.begin))};
        case TokenKind::Open:
            return parseGroup(token);
        case TokenKind::UnterminatedQuote:
            return fail(SearchSyntaxErrorCode::UnterminatedQuote);
        case TokenKind::Close:
            return fail(m_OpenGroups == 0 ? SearchSyntaxErrorCode::UnmatchedClosingParenthesis : SearchSyntaxErrorCode::MissingOperand);
        case TokenKind::And:
        case TokenKind::Or:
        case TokenKind::End:
            return fail(SearchSyntaxErrorCode::MissingOperand);
        case TokenKind::Not:
            break; // parseNegation consumed every NOT.
        }
        return fail(SearchSyntaxErrorCode::MissingOperand);
    }

    [[nodiscard]] ParseResult parseGroup(const Token& open)
    {
        if (m_Nesting == MAX_SEARCH_NESTING)
        {
            return fail(SearchSyntaxErrorCode::NestedTooDeeply);
        }
        advance();
        ++m_Nesting;
        ++m_OpenGroups;
        auto inner = parseDisjunction();
        --m_OpenGroups;
        --m_Nesting;
        if (!inner)
        {
            return inner;
        }
        if (current().kind == TokenKind::Close)
        {
            advance();
            return inner;
        }
        if (current().kind == TokenKind::End)
        {
            return fail(SearchSyntaxErrorCode::UnclosedParenthesis, open.offset);
        }
        return failAtOperand();
    }

    std::string_view m_Text;
    std::span<const Token> m_Tokens;
    std::size_t m_Next = 0;
    std::size_t m_Nesting = 0;    ///< Open parentheses plus enclosing NOT operators.
    std::size_t m_OpenGroups = 0; ///< Open parentheses.
    std::size_t m_Terms = 0;
};

[[nodiscard]] bool evaluate(const SearchExpression& expression, const SearchTermPredicate& containsTerm)
{
    switch (expression.op)
    {
    case SearchOperator::Term:
        return !expression.text.empty() && containsTerm(expression.text);
    case SearchOperator::Not:
        return !evaluate(expression.operands.front(), containsTerm);
    case SearchOperator::And:
        return std::ranges::all_of(expression.operands,
                                   [&containsTerm](const SearchExpression& operand) { return evaluate(operand, containsTerm); });
    case SearchOperator::Or:
        return std::ranges::any_of(expression.operands,
                                   [&containsTerm](const SearchExpression& operand) { return evaluate(operand, containsTerm); });
    }
    return false;
}

/// Whether `operand` needs parentheses under `parent` for the text to parse back into the same tree.
[[nodiscard]] bool needsParentheses(SearchOperator parent, SearchOperator operand) noexcept
{
    switch (parent)
    {
    case SearchOperator::Not:
    case SearchOperator::And:
        return operand == SearchOperator::And || operand == SearchOperator::Or;
    case SearchOperator::Or:
        return operand == SearchOperator::Or;
    case SearchOperator::Term:
        break;
    }
    return false;
}

void format(const SearchExpression& expression, std::string& out);

void formatOperand(SearchOperator parent, const SearchExpression& operand, std::string& out)
{
    const bool parentheses = needsParentheses(parent, operand.op);
    if (parentheses)
    {
        out += '(';
    }
    format(operand, out);
    if (parentheses)
    {
        out += ')';
    }
}

void format(const SearchExpression& expression, std::string& out)
{
    switch (expression.op)
    {
    case SearchOperator::Term:
        out += '"';
        out += expression.text;
        out += '"';
        return;
    case SearchOperator::Not:
        out += "NOT ";
        formatOperand(expression.op, expression.operands.front(), out);
        return;
    case SearchOperator::And:
    case SearchOperator::Or:
        for (std::size_t index = 0; index < expression.operands.size(); ++index)
        {
            if (index > 0)
            {
                out += expression.op == SearchOperator::And ? " AND " : " OR ";
            }
            formatOperand(expression.op, expression.operands[index], out);
        }
        return;
    }
}

/// One bit per term of a query, numbered in query order; `MAX_SEARCH_TERMS` is the width.
using TermSet = std::uint64_t;
static_assert(MAX_SEARCH_TERMS == 64);

void collectTerms(const SearchExpression& expression, std::vector<std::string_view>& terms)
{
    if (expression.op == SearchOperator::Term)
    {
        terms.push_back(expression.text);
        return;
    }
    for (const auto& operand : expression.operands)
    {
        collectTerms(operand, terms);
    }
}

/// Evaluates the expression for a record that contains exactly the terms in `contained`. Every term is
/// visited, so `nextTerm` numbers them as `collectTerms` does.
[[nodiscard]] bool evaluateTermSet(const SearchExpression& expression, TermSet contained, std::size_t& nextTerm)
{
    switch (expression.op)
    {
    case SearchOperator::Term:
        return ((contained >> nextTerm++) & 1U) != 0;
    case SearchOperator::Not:
        return !evaluateTermSet(expression.operands.front(), contained, nextTerm);
    case SearchOperator::And:
    case SearchOperator::Or:
    {
        const bool isAnd = expression.op == SearchOperator::And;
        bool result = isAnd;
        for (const auto& operand : expression.operands)
        {
            const bool value = evaluateTermSet(operand, contained, nextTerm);
            result = isAnd ? (result && value) : (result || value);
        }
        return result;
    }
    }
    return false;
}

/// The walk of one tree for one query.
class TreeSearch
{
  public:
    TreeSearch(const SearchExpression& expression, const SearchOptions& options) : m_Expression(expression), m_Options(options)
    {
        std::vector<std::string_view> terms;
        collectTerms(expression, terms);
        m_Terms.reserve(terms.size());
        for (std::size_t index = 0; index < terms.size(); ++index)
        {
            m_Terms.push_back(fold(terms[index]));
            if (!m_Terms.back().empty())
            {
                m_Searchable |= TermSet{1} << index;
            }
        }
    }

    [[nodiscard]] SearchMatches run(const Resource& root)
    {
        struct Level
        {
            const Resource* collection = nullptr;
            std::size_t nextChild = 0;
            TermSet inherited = 0; ///< Terms the collection or one of its ancestors contains.
        };

        if (cancelled())
        {
            return std::move(m_Matches);
        }
        if (!root.isCollection())
        {
            test(root, 0, {});
            return std::move(m_Matches);
        }

        ResourcePath path;
        std::vector<Level> levels;
        levels.push_back({.collection = &root, .inherited = contained(root, m_Options.rootDisplayName, 0)});
        while (!levels.empty())
        {
            auto& level = levels.back();
            if (level.nextChild == level.collection->children.size())
            {
                levels.pop_back();
                if (!path.empty())
                {
                    path.pop_back();
                }
                continue;
            }
            if (cancelled())
            {
                break;
            }
            const std::size_t index = level.nextChild++;
            const Resource& child = level.collection->children[index];
            const TermSet inherited = level.inherited;
            path.push_back(index);
            if (child.isCollection())
            {
                levels.push_back({.collection = &child, .inherited = contained(child, {}, inherited)}); // Invalidates `level`.
            }
            else
            {
                test(child, inherited, path);
                path.pop_back();
            }
        }
        return std::move(m_Matches);
    }

  private:
    [[nodiscard]] std::string fold(std::string_view text) const
    {
        return m_Options.fold ? m_Options.fold(text) : asciiLower(text);
    }

    [[nodiscard]] bool cancelled()
    {
        if (m_Options.cancelled && m_Options.cancelled())
        {
            m_Matches.cancelled = true;
        }
        return m_Matches.cancelled;
    }

    /// `inherited` plus the terms the resource itself contains, in Tracker's order of fields: name, display
    /// name, type name, metadata values. Fields are folded only while a term is still open.
    [[nodiscard]] TermSet contained(const Resource& resource, std::string_view displayName, TermSet inherited) const
    {
        TermSet found = inherited & m_Searchable;
        const auto search = [this, &found](std::string_view field)
        {
            if (found == m_Searchable)
            {
                return;
            }
            const std::string folded = fold(field);
            for (std::size_t index = 0; index < m_Terms.size(); ++index)
            {
                const TermSet bit = TermSet{1} << index;
                if ((m_Searchable & bit) != 0 && (found & bit) == 0 && folded.find(m_Terms[index]) != std::string::npos)
                {
                    found |= bit;
                }
            }
        };
        search(resource.name);
        if (!displayName.empty())
        {
            search(displayName);
        }
        search(resourceTypeName(effectiveType(resource)));
        for (const auto& data : resource.metadata)
        {
            search(data.value);
        }
        return found;
    }

    void test(const Resource& record, TermSet inherited, const ResourcePath& path)
    {
        std::size_t nextTerm = 0;
        const auto displayName = path.empty() ? m_Options.rootDisplayName : std::string_view{};
        if (!evaluateTermSet(m_Expression, contained(record, displayName, inherited), nextTerm))
        {
            return;
        }
        ++m_Matches.total;
        if (m_Matches.listed.size() < m_Options.maxListed)
        {
            m_Matches.listed.push_back(path);
        }
    }

    const SearchExpression& m_Expression;
    const SearchOptions& m_Options;
    std::vector<std::string> m_Terms; ///< Folded, in query order.
    TermSet m_Searchable = 0;         ///< The terms that are not empty after folding.
    SearchMatches m_Matches;
};

} // namespace

osp::Expected<SearchQuery, SearchSyntaxError> parseSearchQuery(std::string_view text)
{
    if (text.size() > MAX_SEARCH_QUERY_BYTES)
    {
        return osp::Unexpected(SearchSyntaxError{.code = SearchSyntaxErrorCode::QueryTooLong, .offset = MAX_SEARCH_QUERY_BYTES});
    }
    const auto tokens = tokenize(text);
    if (tokens.front().kind == TokenKind::End)
    {
        return SearchQuery{};
    }
    auto expression = Parser(text, tokens).parseQuery();
    if (!expression)
    {
        return osp::Unexpected(expression.error());
    }
    return SearchQuery(std::move(*expression));
}

bool SearchQuery::matches(const SearchTermPredicate& containsTerm) const
{
    return m_Root.has_value() && containsTerm && evaluate(*m_Root, containsTerm);
}

std::string formatSearchQuery(const SearchQuery& query)
{
    std::string out;
    if (const auto* expression = query.expression())
    {
        format(*expression, out);
    }
    return out;
}

SearchMatches searchResources(const SearchQuery& query, const Resource& root, const SearchOptions& options)
{
    const auto* expression = query.expression();
    if (expression == nullptr)
    {
        return {};
    }
    return TreeSearch(*expression, options).run(root);
}

const Resource* resourceAt(const Resource& root, std::span<const std::size_t> path) noexcept
{
    const Resource* resource = &root;
    for (const std::size_t index : path)
    {
        if (index >= resource->children.size())
        {
            return nullptr;
        }
        resource = &resource->children[index];
    }
    return resource;
}

} // namespace motrack::library
