// The font families a style sheet or an inline style names, read by the runtime's own sheet
// parser. An export ships the faces of each such family, so a name this reader misses is a
// face the exported game does not have.

#include "UI/Assets/CssFontFamilies.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

using Families = std::vector<std::string>;

TEST(CssFontFamilies, SheetFamiliesAreReadInOrderOnceWithoutQuotesOrGenerics)
{
    const std::string css = "@import \"Theme.css\";\n"
                            ".title { font-family: \"Game Sans\", sans-serif; }\n"
                            ".score { font-family: 'Score Mono', GameSans, monospace; color: #fff; }\n"
                            ".label { font-family: game sans; }\n";
    EXPECT_EQ(UI::FindNamedFontFamilies(css), (Families{"Game Sans", "Score Mono", "GameSans"}));
}

TEST(CssFontFamilies, VarKeywordAndGenericValuesNameNoFamily)
{
    const std::string css = ".a { font-family: var(--ui_font_mono, monospace); }\n"
                            ".b { font-family: inherit; }\n"
                            ".c { font-family: SYSTEM-UI, Serif; }\n";
    EXPECT_TRUE(UI::FindNamedFontFamilies(css).empty());
}

TEST(CssFontFamilies, InlineStyleFamiliesAreReadByTheSameRules)
{
    EXPECT_EQ(UI::FindNamedFontFamiliesInInlineStyle("width: 10px; font-family: \"Game Sans\", serif"),
              (Families{"Game Sans"}));
    EXPECT_TRUE(UI::FindNamedFontFamiliesInInlineStyle("font-family: var(--display)").empty());
}

} // namespace
