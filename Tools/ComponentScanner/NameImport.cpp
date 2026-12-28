#include "NameImport.h"

#include "FunctionParser.h"
#include "Lexical.h"

#include "Types/StringUtils.h"

#include <utility>

namespace GameEngine::ComponentScanner
{
namespace
{

constexpr std::string_view kUsing = "using";
constexpr std::string_view kNamespace = "namespace";

std::string Trimmed(std::string_view text)
{
    return std::string(TrimAnyOfView(text, Lexical::kWhiteSpace));
}

// Adds the imports of one statement, which starts with `keyword` and has no ';'.
void AddImports(std::string_view keyword, std::string_view statement, const std::string& scope, std::vector<NameImport>& imports)
{
    const std::string_view names = statement.substr(keyword.size());
    const std::size_t equals = names.find('=');
    if (keyword == kNamespace)
    {
        if (equals != std::string_view::npos)
            imports.push_back(NameImport{scope, Trimmed(names.substr(0, equals)), Trimmed(names.substr(equals + 1))});
        return;
    }
    if (equals != std::string_view::npos)
        return; // an alias of a type, which TypeAliasScanner reads
    for (const std::string_view name : Split(names, ','))
    {
        const std::vector<std::string> words = Lexical::SplitWhitespace(name);
        if (words.size() == 2 && words.front() == kNamespace)
            imports.push_back(NameImport{scope, {}, words.back()});
        else if (words.size() == 1)
            imports.push_back(NameImport{scope, std::string(Lexical::LastScopeSegment(words.front())), words.front()});
    }
}

} // namespace

std::optional<std::string> NameImport::Resolve(std::string_view written) const
{
    if (Alias.empty())
        return Target + "::" + std::string(written);
    if (written != Alias && !written.starts_with(Alias + "::"))
        return std::nullopt;
    return Target + std::string(written.substr(Alias.size()));
}

std::vector<NameImport> FindNameImports(std::string_view strippedSource)
{
    std::vector<NameImport> imports;
    for (const std::string_view keyword : {kUsing, kNamespace})
    {
        for (std::size_t at = Lexical::FindWord(strippedSource, keyword); at != std::string_view::npos;
             at = Lexical::FindWord(strippedSource, keyword, at + keyword.size()))
        {
            const std::size_t end = strippedSource.find_first_of(";{}", at);
            if (end == std::string_view::npos || strippedSource[end] != ';')
                continue;
            const DeclarationScope scope = FunctionParser::ScopeAt(strippedSource, at);
            if (!scope.InOtherBlock && scope.Class.empty())
                AddImports(keyword, strippedSource.substr(at, end - at), scope.Namespace, imports);
        }
    }
    return imports;
}

} // namespace GameEngine::ComponentScanner
