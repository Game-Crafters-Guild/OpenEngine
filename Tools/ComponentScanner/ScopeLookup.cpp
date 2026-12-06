#include "ScopeLookup.h"

#include "ApiKindResolver.h"
#include "Lexical.h"

#include <algorithm>

namespace GameEngine::ComponentScanner::ScopeLookup
{

using namespace Lexical;

namespace
{

bool IsCvWord(const std::string& word)
{
    return word == "const" || word == "volatile" || word == "mutable";
}

} // namespace

std::string BareType(std::string_view text)
{
    std::vector<std::string> words = SplitWhitespace(text);
    std::erase_if(words, IsCvWord);
    return Join(words, " ");
}

bool NamesFromScope(std::string_view written, std::string_view qualified, std::string_view scope)
{
    if (!ApiKindResolver::NamesQualified(written, qualified))
        return false;
    const std::vector<std::string_view> full = ScopeSegments(qualified);
    const std::size_t depth = full.size() - ScopeSegments(written).size();
    if (written.starts_with("::"))
        return depth == 0;
    const std::vector<std::string_view> scopeSegments = ScopeSegments(scope);
    return depth <= scopeSegments.size() &&
           std::equal(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(depth), scopeSegments.begin());
}

std::size_t LookUp(std::string_view written, std::string_view scope, const std::vector<std::string>& names)
{
    std::vector<std::size_t> matches;
    for (std::size_t i = 0; i < names.size(); ++i)
        if (ApiKindResolver::NamesQualified(written, names[i]))
            matches.push_back(i);
    if (matches.empty())
        return kNotFound;
    const std::vector<std::string_view> scopeSegments = ScopeSegments(scope);
    const std::size_t writtenCount = ScopeSegments(written).size();
    std::size_t best = kNotFound;
    std::size_t bestDepth = 0;
    bool tie = false;
    for (const std::size_t match : matches)
    {
        const std::vector<std::string_view> full = ScopeSegments(names[match]);
        const std::size_t depth = full.size() - writtenCount;
        const bool encloses = depth <= scopeSegments.size() &&
                              std::equal(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(depth), scopeSegments.begin());
        if (!encloses)
            continue;
        if (best == kNotFound || depth > bestDepth)
        {
            best = match;
            bestDepth = depth;
            tie = false;
        }
        else if (depth == bestDepth)
            tie = true;
    }
    if (best != kNotFound)
        return tie ? kAmbiguous : best;
    return matches.size() == 1 ? matches.front() : kAmbiguous;
}

std::string FollowAliases(std::string_view written, const FlatMap<std::string, std::string>& aliases,
                          const FlatSet<std::string>& ambiguous)
{
    std::string type = BareType(written);
    for (int depth = 0; depth < kMaxAliasDepth && type.find('<') == std::string::npos; ++depth)
    {
        const std::string alias(LastScopeSegment(type));
        const std::string* target = aliases.Find(alias);
        if (target == nullptr || ambiguous.Contains(alias))
            break;
        type = BareType(*target);
    }
    return type;
}

} // namespace GameEngine::ComponentScanner::ScopeLookup
