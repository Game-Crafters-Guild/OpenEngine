#include "StructParser.h"

#include "Lexical.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <iterator>
#include <string>

namespace GameEngine::ComponentScanner::StructParser
{
namespace
{

using namespace Lexical;

std::size_t FirstNonSpace(std::string_view src, std::size_t from, std::size_t end)
{
    std::size_t i = from;
    while (i < end && IsWhiteSpace(src[i]))
        ++i;
    return i;
}

constexpr std::size_t kNoMatch = std::string_view::npos;

// A byte of a struct name: [A-Za-z0-9_] or a UTF-8 byte past ASCII (MSVC, Clang and GCC
// accept UTF-8 letters in identifiers).
bool IsStructNameChar(char c)
{
    return IsIdentifierChar(c) || static_cast<unsigned char>(c) >= 0x80;
}

std::size_t MatchParen(std::string_view src, std::size_t openIndex, std::size_t end)
{
    int depth = 0;
    for (std::size_t i = openIndex; i < end; ++i)
    {
        const char c = src[i];
        if (c == '(')
            ++depth;
        else if (c == ')')
        {
            --depth;
            if (depth == 0)
                return i;
        }
    }
    return kNoMatch;
}

// A keyword at `pos` with an identifier boundary before it and `keyword.size()` bytes
// of exact text; the caller checks what follows.
bool KeywordAt(std::string_view src, std::size_t pos, std::string_view keyword)
{
    if (pos > 0 && IsIdentifierChar(src[pos - 1]))
        return false;
    return src.substr(pos, keyword.size()) == keyword;
}

std::size_t SkipWhitespace(std::string_view src, std::size_t pos)
{
    while (pos < src.size() && IsWhiteSpace(src[pos]))
        ++pos;
    return pos;
}

// The position after an attribute or an alignment at `pos`, such as [[maybe_unused]], alignas(16) or __declspec(align(16)), or
// `pos` when there is none.
std::size_t SkipAttribute(std::string_view src, std::size_t pos, std::size_t end)
{
    if (src.substr(pos).starts_with("[["))
    {
        const std::size_t close = src.find("]]", pos);
        return close == kNoMatch || close >= end ? pos : close + 2;
    }
    for (const std::string_view word : {"alignas", "__attribute__", "__declspec"})
    {
        const std::size_t open = KeywordAt(src, pos, word) ? SkipWhitespace(src, pos + word.size()) : end;
        const std::size_t close = open < end && src[open] == '(' ? MatchParen(src, open, end) : kNoMatch;
        if (close != kNoMatch)
            return close + 1;
    }
    return pos;
}

// ALL_CAPS with underscores/digits, length >= 4, at least one underscore, starting with a
// letter: a field-injection macro name, never a fixed-width-int style alias.
bool IsMacroLikeToken(std::string_view t)
{
    if (t.size() < 4)
        return false;
    if (!IsUpper(t[0]))
        return false;
    for (char c : t)
        if (!(IsUpper(c) || IsAsciiDigit(c) || c == '_'))
            return false;
    return t.find('_') != std::string_view::npos;
}

constexpr std::string_view kFinal = "final";

bool IsFinalAt(std::string_view src, std::size_t pos)
{
    return KeywordAt(src, pos, kFinal) && (pos + kFinal.size() >= src.size() || !IsStructNameChar(src[pos + kFinal.size()]));
}

// "namespace Name {" at `pos` (Name may be qualified, "A::B"). Returns the index of the
// '{' and the name, or npos.
std::size_t MatchNamespaceHead(std::string_view src, std::size_t pos, std::string& outName)
{
    constexpr std::string_view kNamespace = "namespace";
    if (!KeywordAt(src, pos, kNamespace))
        return kNoMatch;
    std::size_t i = pos + kNamespace.size();
    if (i >= src.size() || !IsWhiteSpace(src[i]))
        return kNoMatch;
    i = SkipWhitespace(src, i);
    if (i >= src.size() || !IsIdentifierStart(src[i]))
        return kNoMatch;
    const std::size_t nameStart = i;
    while (i < src.size() && (IsIdentifierChar(src[i]) || src[i] == ':'))
        ++i;
    outName.assign(src.substr(nameStart, i - nameStart));
    i = SkipWhitespace(src, i);
    if (i >= src.size() || src[i] != '{')
        return kNoMatch;
    return i;
}

// Matches the head of a struct or a class at `pos`, with what SkipToTypeName skips and an optional `final`. Returns the
// index of the '{', or kNoMatch. The base clause is untrimmed, and empty when the head has none.
std::size_t MatchStructHead(std::string_view src, std::size_t pos, std::string& outKind, std::string& outName,
                            std::string& outBases)
{
    constexpr std::string_view kStruct = "struct";
    constexpr std::string_view kClass = "class";
    std::string_view kind;
    if (KeywordAt(src, pos, kStruct))
        kind = kStruct;
    else if (KeywordAt(src, pos, kClass))
        kind = kClass;
    else
        return kNoMatch;

    std::size_t i = pos + kind.size();
    if (i >= src.size() || (!IsWhiteSpace(src[i]) && src[i] != '['))
        return kNoMatch;
    bool isElaborated = false;
    i = SkipToTypeName(src, i, isElaborated);
    if (i >= src.size() || IsAsciiDigit(src[i]) || !IsStructNameChar(src[i]))
        return kNoMatch;
    const std::size_t nameStart = i;
    while (i < src.size() && IsStructNameChar(src[i]))
        ++i;
    const std::string_view name = src.substr(nameStart, i - nameStart);
    i = SkipWhitespace(src, i);
    if (IsFinalAt(src, i))
        i = SkipWhitespace(src, i + kFinal.size());
    if (i >= src.size())
        return kNoMatch;

    std::string_view bases;
    if (isElaborated && (src[i] == '{' || src.substr(i).starts_with("::")))
        return kNoMatch; // "struct Door front {" and "struct Door Castle::MakeGate() {"
    if (src[i] == ':')
    {
        const std::size_t basesStart = i + 1;
        std::size_t j = basesStart;
        while (j < src.size() && src[j] != '{' && src[j] != '}' && src[j] != ';')
            ++j;
        if (j >= src.size() || src[j] != '{')
            return kNoMatch;
        bases = src.substr(basesStart, j - basesStart);
        i = j;
    }
    else if (src[i] != '{')
    {
        return kNoMatch;
    }

    outKind.assign(kind);
    outName.assign(name);
    outBases.assign(bases);
    return i;
}

// True if the struct/class keyword at `structIndex` is immediately preceded by a template
// parameter clause ("template< ... >"), i.e. this is a template definition rather than a
// concrete type. Walks back over whitespace, a balanced <...>, and checks for the
// `template` keyword. `lowerBound` clamps the backward walk to the enclosing scope.
bool IsTemplatePrefixed(std::string_view src, std::size_t structIndex, std::size_t lowerBound)
{
    std::ptrdiff_t j = static_cast<std::ptrdiff_t>(structIndex) - 1;
    const std::ptrdiff_t bound = static_cast<std::ptrdiff_t>(lowerBound);
    while (j >= bound && IsWhiteSpace(src[static_cast<std::size_t>(j)]))
        --j;
    if (j < bound || src[static_cast<std::size_t>(j)] != '>')
        return false;

    int depth = 0;
    while (j >= bound)
    {
        const char ch = src[static_cast<std::size_t>(j)];
        if (ch == '>')
            ++depth;
        else if (ch == '<')
        {
            --depth;
            if (depth == 0)
            {
                --j;
                break;
            }
        }
        --j;
    }
    if (depth != 0)
        return false;

    while (j >= bound && IsWhiteSpace(src[static_cast<std::size_t>(j)]))
        --j;
    const std::ptrdiff_t wordEnd = j + 1;
    while (j >= bound && IsIdentifierChar(src[static_cast<std::size_t>(j)]))
        --j;
    const std::size_t wordStart = static_cast<std::size_t>(j + 1);
    return src.substr(wordStart, static_cast<std::size_t>(wordEnd) - wordStart) == "template";
}

// Split on a delimiter that is at brace/paren/bracket depth 0.
std::vector<std::string> SplitTopLevel(std::string_view s, char delim)
{
    std::vector<std::string> parts;
    int depth = 0;
    std::string current;
    for (char c : s)
    {
        if (c == '(' || c == '{' || c == '[')
            ++depth;
        else if (c == ')' || c == '}' || c == ']')
            --depth;

        if (c == delim && depth == 0)
        {
            parts.push_back(current);
            current.clear();
        }
        else
        {
            current.push_back(c);
        }
    }
    if (!current.empty() || !parts.empty())
        parts.push_back(current);
    return parts;
}

// "int A[Max(1, 2)], B[2]" gives "int A, B".
std::string WithoutArraySizes(std::string_view statement)
{
    std::string out;
    int depth = 0;
    for (const char c : statement)
    {
        depth += c == '[' ? 1 : 0;
        if (depth == 0)
            out.push_back(c);
        depth -= c == ']' ? 1 : 0;
    }
    return out;
}

// True when `parts[at]` ends in template arguments that a later part closes: the type "Pair<int" or the initializer
// "int A = Sum<1", and not the comparison in "bool A = 1 < 2, B = 3 > 2" or the shift in "int A = 1 << 3, B[sizeof(Pair<int, int>)]".
bool EndsInTemplateArguments(const std::vector<std::string>& parts, std::size_t at)
{
    const std::string part = WithoutArraySizes(parts[at]);
    if (std::ranges::count(part, '<') <= std::ranges::count(part, '>'))
        return false;
    for (std::size_t next = at + 1; next < parts.size(); ++next)
    {
        const std::string following = WithoutArraySizes(parts[next]);
        const std::string_view beforeInitializer = std::string_view(following).substr(0, following.find('='));
        if (beforeInitializer.find('>') != std::string_view::npos)
            return true;
        if (beforeInitializer.size() < following.size())
            return false;
    }
    return false;
}

// The declarators of a statement: "int A, B" gives "int A" and " B". A comma in template arguments is no end.
std::vector<std::string> SplitDeclarators(std::string_view statement)
{
    std::vector<std::string> parts = SplitTopLevel(statement, ',');
    for (std::size_t at = 0; at < parts.size(); ++at)
        while (EndsInTemplateArguments(parts, at))
        {
            parts[at] += "," + parts[at + 1];
            parts.erase(parts.begin() + static_cast<std::ptrdiff_t>(at) + 1);
        }
    return parts;
}

std::size_t IndexOfTopLevel(std::string_view s, char target)
{
    int depth = 0;
    for (std::size_t i = 0; i < s.size(); ++i)
    {
        const char c = s[i];
        if (c == '(' || c == '{' || c == '[')
            ++depth;
        else if (c == ')' || c == '}' || c == ']')
            --depth;
        else if (c == target && depth == 0)
            return i;
    }
    return kNoMatch;
}

// True when `text` ends in "operator", optional whitespace, then a run of non-whitespace:
// the declarator before the '=' of operator=, operator+=, operator() and the like.
bool EndsWithOperatorToken(std::string_view text)
{
    constexpr std::string_view kOperator = "operator";
    std::size_t pos = text.find(kOperator);
    while (pos != std::string_view::npos)
    {
        if (pos == 0 || !IsIdentifierChar(text[pos - 1]))
        {
            std::string_view rest = text.substr(pos + kOperator.size());
            std::size_t k = 0;
            while (k < rest.size() && IsWhiteSpace(rest[k]))
                ++k;
            rest = rest.substr(k);
            if (rest.find_first_of(" \t\n\r\v\f") == std::string_view::npos)
                return true;
        }
        pos = text.find(kOperator, pos + 1);
    }
    return false;
}

// True if `s` (the declarator text accumulated before a '(') contains a top-level
// copy-initializer '=' — i.e. the '(' begins an initializer expression, not a function
// parameter list. Excludes comparison operators (==, <=, >=, !=) and operator-overload
// functions (operator=, operator+=, operator(), ...), which are not data members. The
// accumulated text never contains '(' or '{' (both are consumed by their own handlers),
// so only '[' ']' affect depth here.
bool HasTopLevelAssign(std::string_view s)
{
    int depth = 0;
    for (std::size_t i = 0; i < s.size(); ++i)
    {
        const char c = s[i];
        if (c == '(' || c == '{' || c == '[')
            ++depth;
        else if (c == ')' || c == '}' || c == ']')
            --depth;
        else if (c == '=' && depth == 0)
        {
            const char prev = i > 0 ? s[i - 1] : '\0';
            const char next = i + 1 < s.size() ? s[i + 1] : '\0';
            if (prev == '=' || prev == '<' || prev == '>' || prev == '!' || next == '=')
                continue;
            if (EndsWithOperatorToken(s.substr(0, i)))
                continue;
            return true;
        }
    }
    return false;
}

// Remove leading "public:" / "private:" / "protected:", possibly repeated.
std::string StripAccessSpecifiers(std::string_view s)
{
    std::string_view t = s;
    while (true)
    {
        const std::string_view trimmed = TrimAnyOfView(t, kWhiteSpace);
        std::size_t len = 0;
        for (std::string_view specifier : {std::string_view("public"), std::string_view("private"), std::string_view("protected")})
        {
            if (trimmed.starts_with(specifier))
            {
                std::size_t k = specifier.size();
                while (k < trimmed.size() && IsWhiteSpace(trimmed[k]))
                    ++k;
                if (k < trimmed.size() && trimmed[k] == ':')
                    len = k + 1;
                break;
            }
        }
        if (len == 0)
            break;
        t = trimmed.substr(len);
    }
    return std::string(TrimAnyOfView(t, kWhiteSpace));
}

// True when a '(' after `head` is in an expression and starts no parameter list: it is in the default argument of a template
// parameter, as in "template <typename T, typename U = decltype(", or in an initializer, as in "int A = Max(".
bool EndsInAnExpression(std::string_view head)
{
    const std::string statement = StripAccessSpecifiers(head);
    std::string_view declaration = statement;
    if (FirstToken(statement) == "template")
    {
        int depth = 0;
        std::size_t end = declaration.find('<');
        for (; end < declaration.size(); ++end)
        {
            depth += declaration[end] == '<' ? 1 : 0;
            depth -= declaration[end] == '>' ? 1 : 0;
            if (depth == 0)
                break;
        }
        if (end >= declaration.size())
            return true;
        declaration = declaration.substr(end + 1);
    }
    return HasTopLevelAssign(declaration);
}

// True if `head` (text accumulated before a '{') ends in a declarator that would make the
// following braces an initializer rather than a nested type body: at least a type and a
// name ("float32 Threshold", "float32 Color[3]") and no type-introducing keyword first. A
// lone identifier ("Foo") before '{' with no preceding type is a nested type.
bool LooksLikeMemberInitializer(std::string_view head)
{
    const std::string t = StripAccessSpecifiers(head);
    if (t.empty())
        return false;

    const std::string first = FirstToken(t);
    if (first == "struct" || first == "class" || first == "enum" || first == "union" || first == "namespace")
        return false;

    return TokenizeDeclarator(t).size() >= 2;
}

// True when `head`, the text before a '(', ends inside the brackets of an array size, as "int Items[2 *" does.
bool EndsInArraySize(std::string_view head)
{
    return std::ranges::count(head, '[') > std::ranges::count(head, ']');
}

// The first bare macro-like token that appears as a leading token of a declarator
// statement (all but the last token, the field name), or a statement that is just one.
std::optional<std::string> FindBareMacroToken(std::string_view statement)
{
    const std::vector<std::string> tokens = TokenizeDeclarator(statement);
    const std::size_t upTo = tokens.empty() ? 0 : tokens.size() - 1;
    for (std::size_t i = 0; i < upTo; ++i)
        if (IsMacroLikeToken(tokens[i]))
            return tokens[i];
    if (tokens.size() == 1 && IsMacroLikeToken(tokens[0]))
        return tokens[0];
    return std::nullopt;
}

// The '*' and '&' of a declarator. One in template arguments, as in "std::vector<Door*> Doors", makes no pointer of the field.
std::string ExtractPointerRefMarkers(std::string_view text)
{
    std::string markers;
    for (char ch : text.substr(text.rfind('>') + 1))
        if (ch == '*' || ch == '&')
            markers.push_back(ch);
    return markers;
}

// Parse a single declarator chunk. Without knownType, the type prefix is derived from the
// chunk (everything before the final name); otherwise knownType is reused (comma-separated
// declarators share the leading type).
std::optional<FieldDecl> ParseDeclarator(std::string_view chunk, const std::string* knownType, int declLine,
                                         int endLine, std::string& outTypePrefix)
{
    outTypePrefix = knownType ? *knownType : "";

    const std::string_view c = TrimAnyOfView(chunk, kWhiteSpace);
    if (c.empty())
        return std::nullopt;

    // Cut off the initializer at a top-level '='; an array '[' stays, it is part of the name.
    const std::size_t eq = IndexOfTopLevel(c, '=');
    const std::string declPart = eq != kNoMatch ? std::string(TrimAnyOfView(c.substr(0, eq), kWhiteSpace)) : std::string(c);

    const std::size_t bracket = declPart.find('[');
    const std::string beforeBracket = bracket != std::string::npos ? std::string(TrimAnyOfView(std::string_view(declPart).substr(0, bracket), kWhiteSpace)) : declPart;

    // The name is the last identifier in beforeBracket; the type is everything before it.
    const std::vector<std::string> tokens = TokenizeDeclarator(beforeBracket);
    if (tokens.empty())
        return std::nullopt;

    const std::string& name = tokens.back();
    if (!IsAsciiIdentifier(name))
        return std::nullopt;

    if (!knownType)
    {
        const std::size_t nameIdx = beforeBracket.rfind(name);
        outTypePrefix = (nameIdx != std::string::npos && nameIdx > 0)
                            ? std::string(TrimAnyOfView(std::string_view(beforeBracket).substr(0, nameIdx), kWhiteSpace))
                            : "";
        // A bare single token with no type ("Enabled" alone) is not a field.
        if (outTypePrefix.empty() && tokens.size() < 2)
            return std::nullopt;
    }

    // Type string used for skip checks: the type prefix plus any pointer/ref markers that
    // attached to the declarator ("Foo* p" -> '*' lands in beforeBracket).
    std::string effectiveType;
    if (knownType)
    {
        std::string declMarkers;
        for (std::size_t i = 0; i + 1 < tokens.size(); ++i)
            declMarkers += tokens[i] + " ";
        effectiveType = *knownType + " " + declMarkers + ExtractPointerRefMarkers(beforeBracket);
    }
    else
    {
        effectiveType = outTypePrefix + " " + ExtractPointerRefMarkers(beforeBracket);
    }

    std::optional<std::string> arrayExtent;
    if (bracket != std::string::npos)
    {
        const std::size_t close = declPart.rfind(']');
        if (close != std::string::npos && close > bracket)
            arrayExtent = std::string(TrimAnyOfView(std::string_view(declPart).substr(bracket + 1, close - bracket - 1), kWhiteSpace));
    }

    return FieldDecl{std::string(TrimAnyOfView(effectiveType, kWhiteSpace)), name, declLine, endLine, arrayExtent};
}

// The initializer of one declarator as written: the text after a top-level '=', or a brace
// initializer from its '{'; nullopt when the declarator has none.
std::optional<std::string> InitializerText(std::string_view rawDeclarator)
{
    if (const std::size_t eq = IndexOfTopLevel(rawDeclarator, '='); eq != kNoMatch)
        return std::string(TrimAnyOfView(rawDeclarator.substr(eq + 1), kWhiteSpace));
    if (const std::size_t brace = rawDeclarator.find('{'); brace != std::string_view::npos)
        return std::string(TrimAnyOfView(rawDeclarator.substr(brace), kWhiteSpace));
    return std::nullopt;
}

// True when a declaration without its initializer has a ':' that is not in a "::": a bit-field, or an enum with its type.
bool HasSingleColon(std::string_view statement)
{
    const std::string_view declaration = statement.substr(0, IndexOfTopLevel(statement, '='));
    for (std::size_t at = declaration.find(':'); at != std::string_view::npos; at = declaration.find(':', at + 1))
    {
        if (at + 1 >= declaration.size() || declaration[at + 1] != ':')
            return true;
        ++at;
    }
    return false;
}

// True for "struct Door Front" and "enum Mode Current", which declare a member, and false for "struct Door" and
// "enum class Mode : uint8", which declare a type.
bool DeclaresMemberOfElaboratedType(std::string_view statement)
{
    return !HasSingleColon(statement) && TokenizeDeclarator(statement).size() > (ContainsWord(statement, "enum class") ? 3 : 2);
}

// Adds a field once: the branches of an `#if` can declare it twice, and the compiler sees one of them.
void AddField(ParsedStruct& ps, FieldDecl field)
{
    if (std::ranges::find(ps.Fields, field.Name, &FieldDecl::Name) == ps.Fields.end())
        ps.Fields.push_back(std::move(field));
}

// Parse "type declarator [, declarator]..." into FieldDecls. The first chunk carries the
// type; subsequent chunks are bare declarators sharing that type. `raw` is the same
// statement with its initializers' braces and parentheses kept, which `s` has lost.
void ExtractDeclarators(std::string_view s, std::string_view raw, ParsedStruct& ps, int startLine, int endLine)
{
    const std::vector<std::string> chunks = SplitDeclarators(s);
    if (chunks.empty())
        return;
    const std::vector<std::string> rawChunks = SplitDeclarators(raw);
    const auto initializerOf = [&rawChunks](std::size_t k) {
        return k < rawChunks.size() ? InitializerText(rawChunks[k]) : std::nullopt;
    };

    std::string typePrefix;
    std::optional<FieldDecl> firstField = ParseDeclarator(chunks[0], nullptr, startLine, endLine, typePrefix);
    // No type prefix means there was no real type.
    if (!firstField || TrimAnyOfView(typePrefix, kWhiteSpace).empty())
    {
        ps.UnreadMembers.push_back(startLine);
        return;
    }
    if (HasSingleColon(s))
        ps.UnreadMembers.push_back(startLine);

    firstField->Initializer = initializerOf(0);
    AddField(ps, std::move(*firstField));

    for (std::size_t k = 1; k < chunks.size(); ++k)
    {
        std::string unused;
        if (std::optional<FieldDecl> f = ParseDeclarator(chunks[k], &typePrefix, startLine, endLine, unused))
        {
            f->Initializer = initializerOf(k);
            AddField(ps, std::move(*f));
        }
        else
        {
            ps.UnreadMembers.push_back(startLine);
        }
    }
}

// True when a statement that starts with `head` declares no data member of an object. A data member with `inline` is static, and
// `static` can follow another word, as in `const static int`.
bool DeclaresNoDataMember(std::string_view head)
{
    constexpr std::string_view kFirstWords[] = {"using",     "typedef",  "friend",        "inline",
                                                "constexpr", "template", "static_assert", "explicit", "catch"};
    return ContainsWord(head, "static") || std::ranges::find(kFirstWords, FirstToken(head)) != std::end(kFirstWords);
}

// Handle a single ';'-terminated statement: decide skip vs. extract field name(s). `raw` is
// the statement's source text, initializers included.
void ProcessStatement(std::string_view statement, std::string_view raw, ParsedStruct& ps, int startLine, int endLine)
{
    std::string s(TrimAnyOfView(statement, kWhiteSpace));
    if (s.empty())
        return;

    // A virtual member anywhere makes the whole struct non-POD.
    if (ContainsWord(s, "virtual"))
    {
        ps.HasVirtual = true;
        return;
    }

    // Access specifiers arrive with a trailing colon and no ';', possibly as a leftover
    // before the next ';'.
    s = StripAccessSpecifiers(s);
    if (s.empty())
        return;

    const std::string first = FirstToken(s);
    if (first == "enum" || first == "struct" || first == "class" || first == "union")
    {
        if (DeclaresMemberOfElaboratedType(s))
            ps.UnreadMembers.push_back(startLine);
        return;
    }
    if (DeclaresNoDataMember(s))
        return;

    // Function-like: defensive, because ExtractMembers normally swallows a '(' that is not in the size of an array.
    const std::string withoutSizes = WithoutArraySizes(s);
    if (withoutSizes.find('(') != std::string::npos)
        return;

    // A bare ALL-CAPS token with no type + name pair following it is an unexpanded macro
    // pulling in fields the scanner cannot see; the struct is skipped by the caller.
    if (std::optional<std::string> macro = FindBareMacroToken(withoutSizes))
        ps.UnexpandedMacro = std::move(macro);

    // A complex field type is still recorded; the caller's skip evaluation decides whether
    // to drop the whole struct. The right field NAME(s) and a representative TYPE string
    // must still be extracted.
    ExtractDeclarators(s, StripAccessSpecifiers(raw), ps, startLine, endLine);
}

// Records the function whose parameter list is between `open` and `close`; `head` is its statement before the '(', and
// `tail` is the text from the ')' to the body or the ';'.
// Records nothing for a friend and for a field such as "void (*Callback)(int)", whose parentheses start with '*' or '&'.
void RecordMethod(std::string_view src, std::size_t open, std::size_t close, std::string_view head, std::string_view tail,
                  LineCounter& lines, ParsedStruct& ps)
{
    std::size_t nameEnd = open;
    while (nameEnd > 0 && IsWhiteSpace(src[nameEnd - 1]))
        --nameEnd;
    std::size_t nameStart = nameEnd;
    while (nameStart > 0 && IsIdentifierChar(src[nameStart - 1]))
        --nameStart;
    const std::size_t first = SkipWhitespace(src, open + 1);
    if (nameStart == nameEnd || first >= src.size() || src[first] == '*' || src[first] == '&' || ContainsWord(head, "friend"))
        return;
    if (nameStart > 0 && src[nameStart - 1] == '~')
        --nameStart;
    ps.Methods.push_back(MethodDecl{std::string(src.substr(nameStart, nameEnd - nameStart)),
                                    std::string(src.substr(open + 1, close - open - 1)), lines.LineAt(nameStart),
                                    ContainsWord(tail, "override") || ContainsWord(tail, "final"),
                                    ContainsWord(head, "virtual")});
}

// True when a statement with a '(' at `open` in the struct `name` declares a data member: "void (*Callback)(int)",
// "std::function<void(int)> Callback", "decltype(1) Door", or a macro, which can declare one. `head` is the statement before the
// '(', and `tail` the text from the ')' to the body or the ';'.
bool IsUnreadMember(std::string_view src, std::size_t open, std::string_view head, std::string_view tail, std::string_view name)
{
    // Only the constructor has no type before its name. "int (Door)" and "FIELD(int, Door)" are members.
    const std::string beforeParen = StripAccessSpecifiers(head);
    if (DeclaresNoDataMember(beforeParen) || ContainsWord(head, "friend") || ContainsWord(head, "operator"))
        return false;
    const std::string_view inside = src.substr(SkipWhitespace(src, open + 1));
    const bool isOneName = !beforeParen.empty() && std::ranges::all_of(beforeParen, IsIdentifierChar);
    if ((isOneName && beforeParen != LastScopeSegment(name)) || inside.starts_with('*') || inside.starts_with('&'))
        return true;
    if (std::ranges::count(head, '<') > std::ranges::count(head, '>'))
        return tail.substr(0, tail.find('=')).find('(') == std::string_view::npos;
    constexpr std::string_view kWordsOfAFunction[] = {"const", "volatile", "noexcept", "override", "final", "requires", "try"};
    tail = TrimAnyOfView(tail, kWhiteSpace);
    const bool startsWithAName = tail.starts_with("::") || (!tail.empty() && IsIdentifierStart(tail.front()));
    return startsWithAName && tail.substr(0, tail.find('=')).find('(') == std::string_view::npos &&
           std::find(std::begin(kWordsOfAFunction), std::end(kWordsOfAFunction), FirstToken(tail)) == std::end(kWordsOfAFunction);
}

// True when the block of `head` in "union { ... };" or "struct { ... } Place;" has members of the struct. `after` is the text
// between the block and the ';'.
bool BlockDeclaresMembers(std::string_view head, std::string_view after)
{
    const std::string type = StripAccessSpecifiers(head);
    return !TrimAnyOfView(after, kWhiteSpace).empty() || type == "union" || type == "struct" || type == "class";
}

// The position of the '{' of the body, or of the ';', of a function whose parameter list ends before `after`. The braces of a
// member's initializer, as in "Door(float angle) : Angle{angle} {}", and braces in parentheses are no body.
std::size_t FindFunctionEnd(std::string_view src, std::size_t after, std::size_t end)
{
    std::size_t at = after;
    while (at < end && src[at] != ';')
    {
        if (src[at] == '(')
        {
            at = std::min(MatchParen(src, at, end), end - 1);
        }
        else if (src[at] == '{')
        {
            const std::string_view tail = TrimAnyOfView(src.substr(after, at - after), kWhiteSpace);
            const bool followsAName = !tail.empty() && (IsIdentifierChar(tail.back()) || tail.back() == '>');
            const std::size_t close = MatchBrace(src, at, end);
            if (!followsAName || !HasSingleColon(tail) || close == kNoMatch)
                return at;
            at = close;
        }
        ++at;
    }
    return at;
}

// True when the attribute or the word at `at`, after a macro call, starts a new member: the word is not one that can follow a
// parameter list.
bool StartsMember(std::string_view src, std::size_t at)
{
    if (src.substr(at).starts_with("[["))
        return true;
    std::size_t end = at;
    while (end < src.size() && IsIdentifierChar(src[end]))
        ++end;
    const std::string_view word = src.substr(at, end - at);
    return !word.empty() && word != "const" && word != "volatile" && word != "noexcept" && word != "override" && word != "final";
}

// Extracts top-level member declarations from a struct body [start, end). Splits on
// top-level ';' (depth 0 wrt () {} []), skips nested braces, and ignores anything that
// is neither a plain data member nor a function.
void ExtractMembers(std::string_view src, std::size_t start, std::size_t end, LineCounter& lines, ParsedStruct& ps)
{
    std::size_t i = start;
    std::string stmt;
    // Source index of the first non-whitespace char of the statement being accumulated, or
    // npos between statements; it gives the field's first line.
    std::size_t stmtStartIndex = kNoMatch;

    while (i < end)
    {
        const char c = src[i];

        // An attribute or an alignment changes neither the name nor the type of a member.
        if (const std::size_t next = SkipAttribute(src, i, end); next != i)
        {
            if (stmtStartIndex == kNoMatch)
                stmtStartIndex = i;
            stmt.push_back(' ');
            i = next;
            continue;
        }

        if (c == '{')
        {
            // A nested type body OR a brace-init "type name{...};": a statement that already
            // holds a plausible declarator makes it an initializer, else a nested definition.
            if (LooksLikeMemberInitializer(stmt))
            {
                // Consume the balanced braces; the field name was before the '{'.
                std::size_t close = MatchBrace(src, i, end);
                if (close == kNoMatch)
                    close = end - 1;
                i = close + 1;
                continue;
            }

            // Nested struct/enum/class/union/anonymous block: skip it and any trailing
            // declarator up to the next ';'.
            std::size_t close = MatchBrace(src, i, end);
            if (close == kNoMatch)
                close = end - 1;
            const std::size_t after = close + 1;
            std::size_t semi = src.find(';', after);
            if (semi == std::string_view::npos || semi >= end)
                semi = end - 1;
            if (after <= semi && BlockDeclaresMembers(stmt, src.substr(after, semi - after)))
                ps.UnreadMembers.push_back(lines.LineAt(stmtStartIndex != kNoMatch ? stmtStartIndex : i));
            i = semi + 1;
            stmt.clear();
            stmtStartIndex = kNoMatch;
            continue;
        }

        if (c == '(')
        {
            if (EndsInArraySize(stmt))
            {
                const std::size_t sizeClose = MatchParen(src, i, end);
                const std::size_t next = sizeClose == kNoMatch ? end : sizeClose + 1;
                stmt.append(src.substr(i, next - i));
                i = next;
                continue;
            }

            // Consume the balanced parens of an expression and keep accumulating toward the ';', so the field survives (its
            // name and type come from the part before '=').
            if (EndsInAnExpression(stmt))
            {
                const std::size_t initClose = MatchParen(src, i, end);
                i = initClose == kNoMatch ? end : initClose + 1;
                continue;
            }

            // A virtual function is consumed here as a function and never reaches
            // ProcessStatement, so flag it now.
            if (ContainsWord(stmt, "virtual"))
                ps.HasVirtual = true;

            // Method / constructor / function-like: consume balanced parens, then skip to the
            // terminating ';' or '{' (function body), past any trailing qualifiers (const,
            // noexcept, override, final, = default, ref-qualifiers, a trailing return).
            std::size_t close = MatchParen(src, i, end);
            if (close == kNoMatch)
                close = end - 1;
            const std::size_t after = close + 1;

            // A macro call without a ';', such as GAME_BODY(Doors), ends here.
            if (IsMacroLikeToken(StripAccessSpecifiers(stmt)) && StartsMember(src, SkipWhitespace(src, after)))
            {
                ps.UnreadMembers.push_back(lines.LineAt(stmtStartIndex));
                i = after;
                stmt.clear();
                stmtStartIndex = kNoMatch;
                continue;
            }

            const std::size_t j = FindFunctionEnd(src, after, end);
            if (close > i)
            {
                const std::string_view tail = src.substr(after, j - after);
                if (IsUnreadMember(src, i, stmt, tail, ps.Name))
                    ps.UnreadMembers.push_back(lines.LineAt(stmtStartIndex != kNoMatch ? stmtStartIndex : i));
                RecordMethod(src, i, close, stmt, tail, lines, ps);
            }

            if (j < end && src[j] == '{')
            {
                // Function body: skip the balanced braces. A member function body is not
                // followed by a required ';', so resume right after the '}' and only swallow
                // a ';' that sits adjacent (as after a lambda-assigned member).
                std::size_t bclose = MatchBrace(src, j, end);
                if (bclose == kNoMatch)
                    bclose = end - 1;
                const std::size_t afterBody = bclose + 1;
                std::size_t k = afterBody;
                while (k < end && IsWhiteSpace(src[k]))
                    ++k;
                i = (k < end && src[k] == ';') ? k + 1 : afterBody;
            }
            else if (j < end && src[j] == ';')
            {
                i = j + 1;
            }
            else
            {
                i = after;
            }
            stmt.clear();
            stmtStartIndex = kNoMatch;
            continue;
        }

        if (c == ';')
        {
            const int startLine = lines.LineAt(stmtStartIndex != kNoMatch ? stmtStartIndex : i);
            const int endLine = lines.LineAt(i);
            const std::string_view raw =
                stmtStartIndex != kNoMatch ? src.substr(stmtStartIndex, i - stmtStartIndex) : std::string_view();
            ProcessStatement(stmt, raw, ps, startLine, endLine);
            stmt.clear();
            stmtStartIndex = kNoMatch;
            ++i;
            continue;
        }

        if (stmtStartIndex == kNoMatch && !IsWhiteSpace(c))
            stmtStartIndex = i;
        stmt.push_back(c);
        ++i;
    }
    // A macro without a ';' at the end of the struct.
    if (!StripAccessSpecifiers(stmt).empty())
        ps.UnreadMembers.push_back(lines.LineAt(stmtStartIndex));
}

// The struct with its head at `head` and its body between the braces at `open` and `close`. Its Namespace is left empty.
ParsedStruct ParseBody(std::string_view src, std::size_t head, std::string_view name, std::string_view bases, std::size_t open,
                       std::size_t close, LineCounter& lines)
{
    ParsedStruct ps;
    ps.Name = name;
    ps.DeclLine = lines.LineAt(head);
    ps.HeadBegin = head;
    ps.Bases = std::string(TrimAnyOfView(bases, kWhiteSpace));
    ps.BodyBegin = open + 1;
    ps.BodyEnd = close;
    ExtractMembers(src, ps.BodyBegin, ps.BodyEnd, lines, ps);
    return ps;
}

// Walks [start, end) recording the structs declared at this scope and recursing into
// namespaces. Struct bodies are parsed for their own members only; a struct nested in a struct is not
// a component candidate. `depth` counts the namespace bodies around this scope; one that would nest
// past kMaxNamespaceDepth is skipped with a warning, so the recursion stays bounded.
void ParseScope(std::string_view src, std::size_t start, std::size_t end, int depth, LineCounter& lines,
                std::vector<std::string>& nsStack, std::vector<ParsedStruct>& results, std::vector<SourceWarning>& warnings)
{
    std::size_t i = start;
    while (i < end)
    {
        const char c = src[i];

        if (c == '}')
        {
            // Stray closing brace inside this scope (defensive): skip it so a malformed region
            // cannot truncate the rest of the namespace.
            ++i;
            continue;
        }

        const std::size_t p = FirstNonSpace(src, i, end);

        std::string nsName;
        if (const std::size_t bodyOpen = MatchNamespaceHead(src, p, nsName); bodyOpen != kNoMatch)
        {
            std::size_t bodyClose = MatchBrace(src, bodyOpen, end);
            if (bodyClose == kNoMatch)
                bodyClose = end;

            if (depth == kMaxNamespaceDepth)
            {
                const std::string limit = std::to_string(kMaxNamespaceDepth);
                warnings.push_back(SourceWarning{lines.LineAt(p),
                                                 "namespaces nest deeper than " + limit +
                                                     "; the declarations inside this one are not scanned. Move the "
                                                     "component to a namespace nested " + limit + " deep or less"});
                i = bodyClose + 1;
                continue;
            }

            // A namespace head can itself stack names: "namespace A::B { ... }"
            std::size_t pushed = 0;
            std::size_t pos = 0;
            while (pos <= nsName.size())
            {
                std::size_t next = nsName.find("::", pos);
                if (next == std::string::npos)
                    next = nsName.size();
                if (next > pos)
                {
                    nsStack.push_back(nsName.substr(pos, next - pos));
                    ++pushed;
                }
                pos = next + 2;
            }

            ParseScope(src, bodyOpen + 1, bodyClose, depth + 1, lines, nsStack, results, warnings);

            nsStack.resize(nsStack.size() - pushed);
            i = bodyClose + 1;
            continue;
        }

        std::string kind;
        std::string name;
        std::string bases;
        if (const std::size_t bodyOpen = MatchStructHead(src, p, kind, name, bases); bodyOpen != kNoMatch)
        {
            std::size_t bodyClose = MatchBrace(src, bodyOpen, end);
            if (bodyClose == kNoMatch)
                bodyClose = end;

            // Only a non-template "struct" declared directly in a namespace is a component
            // candidate: a `template<...> struct` is a template definition (AssetRef<T>), and
            // registering it would emit GE_REGISTER_COMPONENT on an unspecialized template.
            if (kind == "struct" && !IsTemplatePrefixed(src, p, start))
            {
                ParsedStruct ps = ParseBody(src, p, name, bases, bodyOpen, bodyClose, lines);
                for (const std::string& segment : nsStack)
                    ps.Namespace += (ps.Namespace.empty() ? "" : "::") + segment;
                results.push_back(std::move(ps));
            }

            // Skip the definition and a trailing declarator ("} foo;") up to the next ';'.
            const std::size_t after = bodyClose + 1;
            const std::size_t semi = src.find(';', after);
            i = (semi != std::string_view::npos && semi < end) ? semi + 1 : after;
            continue;
        }

        if (c == '{')
        {
            // An unrecognized brace block at namespace scope (a free function body, an
            // extern "C" group, a free initializer): skip the balanced block so its contents
            // cannot be mistaken for nested structs and its '}' cannot truncate the scope.
            const std::size_t close = MatchBrace(src, i, end);
            i = close == kNoMatch ? end : close + 1;
            continue;
        }

        ++i;
    }
}

} // namespace

std::vector<ParsedStruct> Parse(std::string_view source, std::vector<SourceWarning>& outWarnings)
{
    std::vector<ParsedStruct> results;
    std::vector<std::string> nsStack;
    // The comment stripper keeps each newline, so a line of the stripped text is the same line of the header.
    LineCounter lines(source);
    ParseScope(source, 0, source.size(), 0, lines, nsStack, results, outWarnings);
    return results;
}

std::optional<ParsedStruct> ParseType(std::string_view source, std::size_t offset)
{
    std::string kind;
    std::string name;
    std::string bases;
    const std::size_t open = MatchStructHead(source, offset, kind, name, bases);
    if (open == kNoMatch)
        return std::nullopt;
    LineCounter lines(source);
    return ParseBody(source, offset, name, bases, open, std::min(MatchBrace(source, open, source.size()), source.size()), lines);
}

std::size_t SkipToTypeName(std::string_view source, std::size_t pos, bool& outIsElaborated)
{
    outIsElaborated = false;
    while (true)
    {
        pos = SkipWhitespace(source, pos);
        if (const std::size_t next = SkipAttribute(source, pos, source.size()); next != pos)
        {
            pos = next;
            continue;
        }
        std::size_t end = pos;
        while (end < source.size() && IsStructNameChar(source[end]))
            ++end;
        const std::size_t next = SkipWhitespace(source, end);
        if (end == pos || next >= source.size())
            return pos;
        if (source[next] == '(')
        {
            const std::size_t close = MatchParen(source, next, source.size());
            if (close == kNoMatch)
                return pos;
            pos = close + 1;
            continue;
        }
        if (source[next] != '[' && (!IsStructNameChar(source[next]) || IsFinalAt(source, next)))
            return pos;
        outIsElaborated = outIsElaborated || !IsMacroLikeToken(source.substr(pos, end - pos));
        pos = end;
    }
}

std::vector<TypeHead> FindTypes(std::string_view source)
{
    std::vector<TypeHead> types;
    LineCounter lines(source);
    std::string kind;
    std::string name;
    std::string bases;
    for (std::size_t i = 0; i < source.size(); ++i)
    {
        const std::size_t open = MatchStructHead(source, i, kind, name, bases);
        if (open == kNoMatch)
            continue;
        const std::size_t close = MatchBrace(source, open, source.size());
        types.push_back(TypeHead{name, bases, i, close == kNoMatch ? source.size() : close + 1, lines.LineAt(i),
                                 IsTemplatePrefixed(source, i, 0)});
    }
    return types;
}

} // namespace GameEngine::ComponentScanner::StructParser
