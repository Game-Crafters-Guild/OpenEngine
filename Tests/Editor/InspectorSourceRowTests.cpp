#include <gtest/gtest.h>

#include "Inspectors/InspectorUIHelpers.h"

#include "Types/PathUtils.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"

#include <filesystem>
#include <string>

using GameEngine::Label;
using GameEngine::PathFromUtf8;
using GameEngine::PathToNativeUtf8;
using GameEngine::UIElement;
using GameEngine::InspectorUI::AddAssetPathRow;
using GameEngine::InspectorUI::AddSourceFileRow;

namespace
{

TEST(InspectorSourceRowTests, TheSourceRowNamesTheFileInAReadableLabel)
{
    UIElement root;
    AddSourceFileRow(&root, std::filesystem::path("/proj/assets/Rock.glsl"));

    const auto& children = root.GetChildren();
    ASSERT_EQ(children.size(), 2u);

    auto* header = dynamic_cast<Label*>(children[0].get());
    ASSERT_NE(header, nullptr);
    EXPECT_EQ(header->GetText(), "Source:");
    EXPECT_TRUE(header->HasClass("inspector-section-subheader"));

    auto* path = dynamic_cast<Label*>(children[1].get());
    ASSERT_NE(path, nullptr);
    EXPECT_EQ(path->GetText(), std::filesystem::path("/proj/assets/Rock.glsl").string());
    EXPECT_TRUE(path->HasClass("inspector-source-path"));
}

// The inspector column is far too narrow to read code in, so the row must stay a flat
// label pair. A nested host reappearing here is the inline preview coming back.
TEST(InspectorSourceRowTests, TheSourceRowEmbedsNoInlineCodePreview)
{
    UIElement root;
    AddSourceFileRow(&root, std::filesystem::path("/proj/assets/Rock.glsl"));

    for (const auto& child : root.GetChildren())
    {
        EXPECT_TRUE(child->GetChildren().empty());
        EXPECT_FALSE(child->HasClass("inspector-script-source-host"));
        EXPECT_FALSE(child->HasClass("script-editor-textarea"));
    }
}

TEST(InspectorSourceRowTests, ANullParentIsIgnored)
{
    AddSourceFileRow(nullptr, std::filesystem::path("/proj/assets/Rock.glsl"));
}

// A file whose folder holds four Hebrew letters and whose name holds a CJK letter and four Hebrew letters, which no
// single-byte Windows code page holds together. Through the code page, the conversion throws.
std::filesystem::path PathOutsideTheCodePage(const char* extension)
{
    return std::filesystem::path("proj") / PathFromUtf8("\xD7\x90\xD7\x91\xD7\x92\xD7\x93") /
           PathFromUtf8(std::string("\xE4\xB8\xAD\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D") + extension);
}

// A script, a shader or a native source in such a folder: the source row names the file in UTF-8.
TEST(InspectorSourceRowTests, TheSourceRowNamesAFileOutsideTheCodePageInUtf8)
{
    UIElement root;
    const std::filesystem::path source = PathOutsideTheCodePage(".glsl");
    AddSourceFileRow(&root, source);

    ASSERT_EQ(root.GetChildren().size(), 2u);
    auto* path = dynamic_cast<Label*>(root.GetChildren()[1].get());
    ASSERT_NE(path, nullptr);
    EXPECT_EQ(path->GetText(), PathToNativeUtf8(source));
}

// A texture, a skeleton profile or another asset in such a folder: the path row shows the extension and holds the
// full path in UTF-8 in its tooltip.
TEST(InspectorSourceRowTests, TheAssetPathRowHoldsAPathOutsideTheCodePageInUtf8)
{
    UIElement root;
    const std::filesystem::path asset = PathOutsideTheCodePage(".png");
    const Label* shown = AddAssetPathRow(&root, asset);

    ASSERT_NE(shown, nullptr);
    EXPECT_EQ(shown->GetText(), "File Extension: .png");
    ASSERT_EQ(root.GetChildren().size(), 1u);
    EXPECT_EQ(root.GetChildren()[0]->GetTooltip(), PathToNativeUtf8(asset));
}

} // namespace
