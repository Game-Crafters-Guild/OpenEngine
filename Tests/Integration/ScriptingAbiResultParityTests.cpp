// Pins GE_Result against the managed NativeResult and ScriptingOpResult enums, and fails on a
// private copy of a result code in the scanned managed folders.

#include "Scripting/ScriptingABI.h"
#include "Types/FlatMap.h"
#include "Types/ParseNumber.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace GameEngine
{
namespace
{

static_assert(sizeof(GE_Result) == sizeof(int32_t));

struct ResultEntry
{
    std::string_view Name;
    int Value;
};

constexpr std::array<ResultEntry, 8> kCompiledGeResults = {{
    {"Ok", static_cast<int>(GE_Result_Ok)},
    {"Fail", static_cast<int>(GE_Result_Fail)},
    {"InvalidArg", static_cast<int>(GE_Result_InvalidArg)},
    {"NotFound", static_cast<int>(GE_Result_NotFound)},
    {"NotInitialized", static_cast<int>(GE_Result_NotInitialized)},
    {"AlreadyInitialized", static_cast<int>(GE_Result_AlreadyInitialized)},
    {"BufferFull", static_cast<int>(GE_Result_BufferFull)},
    {"Busy", static_cast<int>(GE_Result_Busy)},
}};

std::string ReadFileText(const std::filesystem::path& filePath)
{
    std::ifstream input(filePath, std::ios::binary);
    EXPECT_TRUE(input.is_open()) << "Could not open " << filePath.string();
    std::ostringstream stream;
    stream << input.rdbuf();
    return stream.str();
}

std::string_view StripLineComment(std::string_view line)
{
    const std::size_t commentPosition = line.find("//");
    return commentPosition == std::string_view::npos ? line : line.substr(0, commentPosition);
}

FlatMap<std::string, int> ParseEnumBody(std::string_view sourceText,
                                        std::string_view marker,
                                        std::string_view prefixToStrip,
                                        const std::filesystem::path& sourcePath)
{
    FlatMap<std::string, int> parsed;
    const std::size_t markerPosition = sourceText.find(marker);
    EXPECT_NE(markerPosition, std::string_view::npos) << "Could not find '" << marker << "' in " << sourcePath.string();
    if (markerPosition == std::string_view::npos)
        return parsed;

    const std::size_t openBrace = sourceText.find('{', markerPosition);
    const std::size_t closeBrace = openBrace == std::string_view::npos ? std::string_view::npos
                                                                       : sourceText.find('}', openBrace);
    EXPECT_NE(openBrace, std::string_view::npos) << "Missing '{' for " << marker << " in " << sourcePath.string();
    EXPECT_NE(closeBrace, std::string_view::npos) << "Missing '}' for " << marker << " in " << sourcePath.string();
    if (openBrace == std::string_view::npos || closeBrace == std::string_view::npos)
        return parsed;

    const std::string_view body = sourceText.substr(openBrace + 1, closeBrace - openBrace - 1);
    for (const std::string_view rawLine : Split(body, '\n'))
    {
        std::string_view line = TrimWhitespaceView(StripLineComment(rawLine));
        if (line.empty())
            continue;
        if (!line.empty() && line.back() == ',')
            line = TrimWhitespaceView(line.substr(0, line.size() - 1));
        if (line.empty())
            continue;

        const std::size_t equalsPosition = line.find('=');
        EXPECT_NE(equalsPosition, std::string_view::npos)
            << "Expected explicit integer value in " << sourcePath.string() << ": '" << line << "'";
        if (equalsPosition == std::string_view::npos)
            continue;

        std::string_view name = TrimWhitespaceView(line.substr(0, equalsPosition));
        const std::string_view valueText = TrimWhitespaceView(line.substr(equalsPosition + 1));
        if (!prefixToStrip.empty())
        {
            EXPECT_TRUE(name.starts_with(prefixToStrip))
                << "Expected prefix '" << prefixToStrip << "' in " << sourcePath.string() << ": '" << name << "'";
            if (name.starts_with(prefixToStrip))
                name.remove_prefix(prefixToStrip.size());
        }

        const std::optional<int64_t> parsedValue = ParseInt(valueText);
        EXPECT_TRUE(parsedValue.has_value())
            << "Could not parse integer value '" << valueText << "' for " << name << " in " << sourcePath.string();
        if (parsedValue.has_value())
            parsed.InsertOrAssign(std::string(name), static_cast<int>(*parsedValue));
    }

    return parsed;
}

void ExpectMatchesCompiledGeResults(const FlatMap<std::string, int>& entries, std::string_view label)
{
    EXPECT_EQ(entries.Size(), kCompiledGeResults.size()) << label << " enumerator count differs from GE_Result";
    for (const ResultEntry& expected : kCompiledGeResults)
    {
        const int* actual = entries.Find(std::string(expected.Name));
        ASSERT_NE(actual, nullptr) << label << " is missing GE_Result_" << expected.Name;
        EXPECT_EQ(*actual, expected.Value) << label << "." << expected.Name << " value differs from GE_Result_" << expected.Name;
    }
}

struct AllowedDuplicateException
{
    std::string_view RelativePath;
    std::string_view EnclosingEnum;
    std::string_view SymbolName;
    int Value;
};

// Copies kept in assemblies that do not reference GameEngine.ECS.ABI:
// GameEngine.HotReload has no project references; Common compiles into GameEngine.CoreBridge.
constexpr std::array<AllowedDuplicateException, 3> kAllowedDuplicateExceptions = {{
    {"Managed/HotReload/HotReloadHelper.cs", "", "kInvalidArg", static_cast<int>(GE_Result_InvalidArg)},
    {"Managed/Common/EngineNativeBinding.cs", "GeResult", "Ok", static_cast<int>(GE_Result_Ok)},
    {"Managed/Common/EngineNativeBinding.cs", "GeResult", "Fail", static_cast<int>(GE_Result_Fail)},
}};

enum class TokenKind
{
    Word,
    Number,
    Symbol,
};

struct SourceToken
{
    std::string_view Text;
    std::size_t Line;
    TokenKind Kind;
};

bool IsGeResultValue(int64_t value)
{
    int minimumValue = kCompiledGeResults.front().Value;
    int maximumValue = kCompiledGeResults.front().Value;
    for (const ResultEntry& entry : kCompiledGeResults)
    {
        if (entry.Value < minimumValue)
            minimumValue = entry.Value;
        if (entry.Value > maximumValue)
            maximumValue = entry.Value;
    }
    return value >= minimumValue && value <= maximumValue;
}

bool MatchesGeResultName(std::string_view candidate)
{
    std::string_view stem = candidate;
    if (stem.starts_with("kResult"))
        stem.remove_prefix(7);
    else if (stem.size() > 1 && stem.front() == 'k' && std::isupper(static_cast<unsigned char>(stem[1])) != 0)
        stem.remove_prefix(1);

    for (const ResultEntry& entry : kCompiledGeResults)
    {
        if (stem == entry.Name)
            return true;
    }
    return false;
}

bool IsIntegerTypeKeyword(std::string_view typeName)
{
    static constexpr std::array<std::string_view, 18> kIntegerTypes = {{
        "int", "uint", "short", "ushort", "sbyte", "byte", "long", "ulong", "nint", "nuint",
        "Int32", "UInt32", "Int16", "UInt16", "SByte", "Byte", "Int64", "UInt64",
    }};
    for (const std::string_view keyword : kIntegerTypes)
    {
        if (typeName == keyword)
            return true;
    }
    return false;
}

bool IsAllowedDuplicate(std::string_view relativePath,
                        std::string_view enclosingEnum,
                        std::string_view symbolName,
                        int value,
                        std::array<bool, kAllowedDuplicateExceptions.size()>& seenExceptions)
{
    for (std::size_t index = 0; index < kAllowedDuplicateExceptions.size(); ++index)
    {
        const AllowedDuplicateException& exception = kAllowedDuplicateExceptions[index];
        if (exception.RelativePath == relativePath && exception.EnclosingEnum == enclosingEnum &&
            exception.SymbolName == symbolName && exception.Value == value)
        {
            seenExceptions[index] = true;
            return true;
        }
    }
    return false;
}

std::vector<SourceToken> TokenizeCSharp(std::string_view source)
{
    std::vector<SourceToken> tokens;
    std::size_t position = 0;
    std::size_t line = 1;
    bool atLineStart = true;

    while (position < source.size())
    {
        const char character = source[position];
        if (character == '\n')
        {
            ++line;
            ++position;
            atLineStart = true;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(character)) != 0)
        {
            ++position;
            continue;
        }
        if (atLineStart && character == '#')
        {
            while (position < source.size() && source[position] != '\n')
                ++position;
            continue;
        }
        atLineStart = false;

        if (character == '/' && position + 1 < source.size() && source[position + 1] == '/')
        {
            position += 2;
            while (position < source.size() && source[position] != '\n')
                ++position;
            continue;
        }
        if (character == '/' && position + 1 < source.size() && source[position + 1] == '*')
        {
            position += 2;
            while (position + 1 < source.size() && !(source[position] == '*' && source[position + 1] == '/'))
            {
                if (source[position] == '\n')
                    ++line;
                ++position;
            }
            position = std::min(position + 2, source.size());
            continue;
        }
        if ((character == '@' && position + 1 < source.size() && source[position + 1] == '"') ||
            (character == '$' && position + 2 < source.size() && source[position + 1] == '@' && source[position + 2] == '"') ||
            (character == '@' && position + 2 < source.size() && source[position + 1] == '$' && source[position + 2] == '"'))
        {
            while (position < source.size() && source[position] != '"')
                ++position;
            ++position;
            while (position < source.size())
            {
                if (source[position] == '\n')
                    ++line;
                if (source[position] == '"')
                {
                    if (position + 1 < source.size() && source[position + 1] == '"')
                    {
                        position += 2;
                        continue;
                    }
                    ++position;
                    break;
                }
                ++position;
            }
            continue;
        }
        if (character == '"' || (character == '$' && position + 1 < source.size() && source[position + 1] == '"'))
        {
            if (character == '$')
                ++position;
            ++position;
            while (position < source.size() && source[position] != '\n')
            {
                if (source[position] == '\\' && position + 1 < source.size())
                {
                    position += 2;
                    continue;
                }
                if (source[position] == '"')
                {
                    ++position;
                    break;
                }
                ++position;
            }
            continue;
        }
        if (character == '\'')
        {
            ++position;
            while (position < source.size() && source[position] != '\n')
            {
                if (source[position] == '\\' && position + 1 < source.size())
                {
                    position += 2;
                    continue;
                }
                if (source[position] == '\'')
                {
                    ++position;
                    break;
                }
                ++position;
            }
            continue;
        }

        if (std::isalpha(static_cast<unsigned char>(character)) != 0 || character == '_')
        {
            const std::size_t start = position;
            while (position < source.size() &&
                   (std::isalnum(static_cast<unsigned char>(source[position])) != 0 || source[position] == '_'))
            {
                ++position;
            }
            tokens.push_back({source.substr(start, position - start), line, TokenKind::Word});
            continue;
        }

        if (std::isdigit(static_cast<unsigned char>(character)) != 0)
        {
            const std::size_t start = position;
            while (position < source.size() &&
                   (std::isalnum(static_cast<unsigned char>(source[position])) != 0 || source[position] == '_'))
            {
                ++position;
            }
            tokens.push_back({source.substr(start, position - start), line, TokenKind::Number});
            continue;
        }

        tokens.push_back({source.substr(position, 1), line, TokenKind::Symbol});
        ++position;
    }

    return tokens;
}

std::optional<int64_t> TryParseSignedIntegerTokens(const std::vector<SourceToken>& tokens,
                                                   std::size_t begin,
                                                   std::size_t end)
{
    while (begin < end && tokens[begin].Text == "(" && tokens[end - 1].Text == ")")
    {
        ++begin;
        --end;
    }
    if (begin >= end)
        return std::nullopt;

    bool negative = false;
    if (tokens[begin].Text == "-")
    {
        negative = true;
        ++begin;
    }
    else if (tokens[begin].Text == "+")
    {
        ++begin;
    }

    if (begin + 1 != end || tokens[begin].Kind != TokenKind::Number)
        return std::nullopt;

    std::string literal;
    if (negative)
        literal.push_back('-');
    for (const char character : tokens[begin].Text)
    {
        if (character != '_')
            literal.push_back(character);
    }
    return ParseInt(literal);
}

std::string FormatLineFinding(const std::string& relativePath,
                              const std::vector<std::string_view>& lines,
                              std::size_t lineNumber)
{
    const std::string_view snippet =
        (lineNumber >= 1 && lineNumber <= lines.size()) ? TrimWhitespaceView(lines[lineNumber - 1]) : "";
    return relativePath + ":" + std::to_string(lineNumber) + ": " + std::string(snippet);
}

std::size_t FindExpressionEnd(const std::vector<SourceToken>& tokens,
                              std::size_t expressionBegin,
                              std::string_view closingDelimiter)
{
    std::size_t expressionEnd = expressionBegin;
    int parenthesisDepth = 0;
    while (expressionEnd < tokens.size())
    {
        if (tokens[expressionEnd].Text == "(")
            ++parenthesisDepth;
        else if (tokens[expressionEnd].Text == ")")
            --parenthesisDepth;
        else if (parenthesisDepth == 0 &&
                 (tokens[expressionEnd].Text == "," || tokens[expressionEnd].Text == closingDelimiter))
        {
            break;
        }
        ++expressionEnd;
    }
    return expressionEnd;
}

std::size_t ScanEnumDeclaration(const std::vector<SourceToken>& tokens,
                                std::size_t enumKeywordIndex,
                                const std::string& relativePath,
                                const std::vector<std::string_view>& lines,
                                std::array<bool, kAllowedDuplicateExceptions.size()>& seenExceptions,
                                std::vector<std::string>& findings)
{
    const SourceToken& enumNameToken = tokens[enumKeywordIndex + 1];
    const std::string_view enumName = enumNameToken.Text;
    if (enumName == "NativeResult")
    {
        findings.push_back(FormatLineFinding(relativePath, lines, enumNameToken.Line));
    }

    std::size_t scanIndex = enumKeywordIndex + 2;
    while (scanIndex < tokens.size() && tokens[scanIndex].Text != "{" && tokens[scanIndex].Text != ";")
        ++scanIndex;
    if (scanIndex >= tokens.size() || tokens[scanIndex].Text != "{")
        return enumKeywordIndex;

    ++scanIndex; // Step past '{'.
    int64_t nextValue = 0;
    bool nextValueKnown = true;

    while (scanIndex < tokens.size() && tokens[scanIndex].Text != "}")
    {
        // Skip optional member attributes: [...].
        if (tokens[scanIndex].Text == "[")
        {
            int bracketDepth = 1;
            ++scanIndex;
            while (scanIndex < tokens.size() && bracketDepth > 0)
            {
                if (tokens[scanIndex].Text == "[")
                    ++bracketDepth;
                else if (tokens[scanIndex].Text == "]")
                    --bracketDepth;
                ++scanIndex;
            }
            continue;
        }
        if (tokens[scanIndex].Text == ",")
        {
            ++scanIndex;
            continue;
        }
        if (tokens[scanIndex].Kind != TokenKind::Word)
        {
            ++scanIndex;
            continue;
        }

        const SourceToken& memberToken = tokens[scanIndex];
        ++scanIndex;

        std::optional<int64_t> memberValue;
        if (scanIndex < tokens.size() && tokens[scanIndex].Text == "=")
        {
            const std::size_t expressionBegin = scanIndex + 1;
            const std::size_t expressionEnd = FindExpressionEnd(tokens, expressionBegin, "}");
            memberValue = TryParseSignedIntegerTokens(tokens, expressionBegin, expressionEnd);
            if (memberValue.has_value())
            {
                nextValue = *memberValue + 1;
                nextValueKnown = true;
            }
            else
            {
                nextValueKnown = false;
            }
            scanIndex = expressionEnd;
        }
        else if (nextValueKnown)
        {
            memberValue = nextValue;
            ++nextValue;
        }

        if (memberValue.has_value() && MatchesGeResultName(memberToken.Text) &&
            IsGeResultValue(*memberValue) &&
            !IsAllowedDuplicate(relativePath, enumName, memberToken.Text,
                                static_cast<int>(*memberValue), seenExceptions))
        {
            findings.push_back(FormatLineFinding(relativePath, lines, memberToken.Line));
        }
    }

    return scanIndex;
}

void ScanConstantDeclaration(const std::vector<SourceToken>& tokens,
                             std::size_t keywordIndex,
                             const std::string& relativePath,
                             const std::vector<std::string_view>& lines,
                             std::array<bool, kAllowedDuplicateExceptions.size()>& seenExceptions,
                             std::vector<std::string>& findings)
{
    std::size_t typeIndex = keywordIndex + 1;
    if (typeIndex < tokens.size() && tokens[typeIndex].Kind == TokenKind::Word &&
        tokens[typeIndex].Text == "static")
    {
        ++typeIndex;
    }
    if (typeIndex >= tokens.size() || tokens[typeIndex].Kind != TokenKind::Word ||
        !IsIntegerTypeKeyword(tokens[typeIndex].Text))
    {
        return;
    }

    std::size_t declarationIndex = typeIndex + 1;
    while (declarationIndex < tokens.size() && tokens[declarationIndex].Text != ";")
    {
        if (tokens[declarationIndex].Text == ",")
        {
            ++declarationIndex;
            continue;
        }
        if (tokens[declarationIndex].Kind != TokenKind::Word)
            break;

        const SourceToken& nameToken = tokens[declarationIndex];
        ++declarationIndex;
        if (declarationIndex >= tokens.size() || tokens[declarationIndex].Text != "=")
            break;

        const std::size_t expressionBegin = declarationIndex + 1;
        const std::size_t expressionEnd = FindExpressionEnd(tokens, expressionBegin, ";");
        const std::optional<int64_t> constantValue =
            TryParseSignedIntegerTokens(tokens, expressionBegin, expressionEnd);
        if (constantValue.has_value() && MatchesGeResultName(nameToken.Text) && IsGeResultValue(*constantValue) &&
            !IsAllowedDuplicate(relativePath, "", nameToken.Text, static_cast<int>(*constantValue), seenExceptions))
        {
            findings.push_back(FormatLineFinding(relativePath, lines, nameToken.Line));
        }
        declarationIndex = expressionEnd;
    }
}

void ScanFileForDuplicateResultCodes(const std::string& relativePath,
                                     std::string_view content,
                                     std::array<bool, kAllowedDuplicateExceptions.size()>& seenExceptions,
                                     std::vector<std::string>& findings)
{
    const std::vector<std::string_view> lines = Split(content, '\n');
    const std::vector<SourceToken> tokens = TokenizeCSharp(content);

    for (std::size_t index = 0; index < tokens.size(); ++index)
    {
        const SourceToken& token = tokens[index];

        if (token.Kind == TokenKind::Word && token.Text == "enum" && index + 1 < tokens.size() &&
            tokens[index + 1].Kind == TokenKind::Word)
        {
            index = ScanEnumDeclaration(tokens, index, relativePath, lines, seenExceptions, findings);
            continue;
        }

        // Match `const <integerType> <Name> = <value>` or `static readonly <integerType> <Name> = <value>`.
        const bool isConstant = token.Kind == TokenKind::Word && token.Text == "const";
        const bool isStaticReadonly =
            token.Kind == TokenKind::Word && token.Text == "readonly" &&
            ((index > 0 && tokens[index - 1].Kind == TokenKind::Word && tokens[index - 1].Text == "static") ||
             (index + 1 < tokens.size() && tokens[index + 1].Kind == TokenKind::Word &&
              tokens[index + 1].Text == "static"));

        if (isConstant || isStaticReadonly)
        {
            ScanConstantDeclaration(tokens, index, relativePath, lines, seenExceptions, findings);
        }
    }
}

} // namespace

TEST(ScriptingAbi_ResultParity, ManagedEnumsMatchCompiledGeResult)
{
    const std::filesystem::path repositoryRoot(GE_REPO_SOURCE_DIR);
    const std::filesystem::path headerPath = repositoryRoot / "Engine" / "Include" / "Scripting" / "ScriptingABI.h";
    const std::filesystem::path nativeResultPath = repositoryRoot / "Managed" / "ECS.ABI" / "Internal" / "NativeResult.cs";
    const std::filesystem::path scriptingOpResultPath = repositoryRoot / "Managed" / "CoreBridge" / "ScriptingOpResult.cs";

    const std::string headerText = ReadFileText(headerPath);
    const FlatMap<std::string, int> headerEntries =
        ParseEnumBody(headerText, "typedef enum GE_Result", "GE_Result_", headerPath);
    ExpectMatchesCompiledGeResults(headerEntries, "ScriptingABI.h GE_Result");

    const std::string nativeResultText = ReadFileText(nativeResultPath);
    const FlatMap<std::string, int> nativeResultEntries =
        ParseEnumBody(nativeResultText, "enum NativeResult", "", nativeResultPath);
    ExpectMatchesCompiledGeResults(nativeResultEntries, "Managed NativeResult");

    const std::string scriptingOpResultText = ReadFileText(scriptingOpResultPath);
    const FlatMap<std::string, int> scriptingOpResultEntries =
        ParseEnumBody(scriptingOpResultText, "enum ScriptingOpResult", "", scriptingOpResultPath);
    ExpectMatchesCompiledGeResults(scriptingOpResultEntries, "Managed ScriptingOpResult");
}

TEST(ScriptingAbi_ResultParity, ManagedAbiAssembliesHaveNoDuplicateResultCodes)
{
    const std::filesystem::path repositoryRoot(GE_REPO_SOURCE_DIR);
    const std::filesystem::path canonicalNativeResultPath =
        std::filesystem::weakly_canonical(repositoryRoot / "Managed" / "ECS.ABI" / "Internal" / "NativeResult.cs");
    const std::filesystem::path canonicalScriptingOpResultPath =
        std::filesystem::weakly_canonical(repositoryRoot / "Managed" / "CoreBridge" / "ScriptingOpResult.cs");
    const std::array<std::filesystem::path, 6> managedRoots = {{
        repositoryRoot / "Managed" / "ECS.ABI",
        repositoryRoot / "Managed" / "Scripting.ABI",
        repositoryRoot / "Managed" / "Scripting.Bindings",
        repositoryRoot / "Managed" / "CoreBridge",
        repositoryRoot / "Managed" / "HotReload",
        repositoryRoot / "Managed" / "Common",
    }};

    std::array<bool, kAllowedDuplicateExceptions.size()> seenExceptions{};
    std::vector<std::string> findings;
    for (const std::filesystem::path& root : managedRoots)
    {
        ASSERT_TRUE(std::filesystem::is_directory(root)) << "Missing managed directory: " << root.string();
        for (const std::filesystem::directory_entry& entry : std::filesystem::recursive_directory_iterator(root))
        {
            if (!entry.is_regular_file() || entry.path().extension() != ".cs")
                continue;
            const std::filesystem::path canonicalEntry = std::filesystem::weakly_canonical(entry.path());
            if (canonicalEntry == canonicalNativeResultPath || canonicalEntry == canonicalScriptingOpResultPath)
                continue;

            const std::string relativePath = entry.path().lexically_relative(repositoryRoot).generic_string();
            if (relativePath.find("/bin/") != std::string::npos ||
                relativePath.find("/obj/") != std::string::npos ||
                relativePath.find("/Generated/") != std::string::npos)
            {
                continue;
            }

            const std::string content = ReadFileText(entry.path());
            ScanFileForDuplicateResultCodes(relativePath, content, seenExceptions, findings);
        }
    }

    for (std::size_t index = 0; index < kAllowedDuplicateExceptions.size(); ++index)
    {
        const AllowedDuplicateException& exception = kAllowedDuplicateExceptions[index];
        EXPECT_TRUE(seenExceptions[index])
            << "Expected explicit exception was not observed (remove if no longer needed): "
            << exception.RelativePath << " (" << exception.SymbolName << " = " << exception.Value << ")";
    }

    EXPECT_TRUE(findings.empty()) << "Duplicate native result code definitions found:\n" << Join(findings, "\n");
}

} // namespace GameEngine
