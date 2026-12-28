#include "UI/Assets/CssFontFamilies.h"

#include "Platform/SystemFonts.h"
#include "Types/FlatSet.h"
#include "Types/StringUtils.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/StyleDeclaration.h"
#include "UI/StyleProperties.h"
#include "UI/UIStyle.h"

namespace GameEngine::UI {

namespace {

// Appends each family of one parsed `font-family` list that is no generic and whose lower-case key is not
// in `seen` yet.
void AppendNamedFamilies(const std::vector<std::string>& familyList, FlatSet<std::string>& seen,
                         std::vector<std::string>& families)
{
    for (const std::string& family : familyList)
    {
        if (!Platform::FindGenericFontKind(family) && seen.Insert(ToLowerAscii(family)))
            families.push_back(family);
    }
}

} // namespace

std::vector<std::string> FindNamedFontFamilies(const std::string& cssText)
{
    std::vector<std::string> families;
    FlatSet<std::string> seen;
    Stylesheet sheet;
    if (!UIParsing::CSSParser::ParseStylesFromString(cssText, sheet))
        return families;
    for (const CSSRule& rule : sheet.Rules)
    {
        for (const StyleProperty& property : rule.Properties)
        {
            if (property.PropertyId != StylePropertyId::FontFamily)
                continue;
            if (const auto* familyList = std::get_if<std::vector<std::string>>(&property.Value))
                AppendNamedFamilies(*familyList, seen, families);
        }
    }
    return families;
}

std::vector<std::string> FindNamedFontFamiliesInInlineStyle(std::string_view inlineStyle)
{
    std::vector<std::string> families;
    FlatSet<std::string> seen;
    StyleDeclaration declaration;
    UIParsing::CSSParser::ParseInlineStyleToOverrides(inlineStyle, declaration);
    if (const std::optional<std::vector<std::string>> familyList = declaration.Get(Style::FontFamily))
        AppendNamedFamilies(*familyList, seen, families);
    return families;
}

} // namespace GameEngine::UI
