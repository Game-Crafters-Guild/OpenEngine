#include "ReflectedModel.h"

#include "Lexical.h"

namespace GameEngine::ComponentScanner
{

const EnumDecl* EnumTable::Of(const ReflectedField& field) const
{
    return field.IncludedEnum ? Included.Find(*field.IncludedEnum) : Match(field.Type);
}

const EnumDecl* EnumTable::Match(std::string_view fieldType) const
{
    if (TrimAnyOfView(fieldType, Lexical::kWhiteSpace).empty())
        return nullptr;
    const std::vector<std::string> tokens = Lexical::SplitWhitespace(fieldType);
    const std::string last = tokens.empty() ? std::string(TrimAnyOfView(fieldType, Lexical::kWhiteSpace)) : tokens.back();
    const std::string simple(Lexical::LastScopeSegment(last));
    if (Ambiguous.Contains(simple))
        return nullptr;
    return ByName.Find(simple);
}

} // namespace GameEngine::ComponentScanner
