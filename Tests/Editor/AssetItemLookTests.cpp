// An asset whose file is gone looks missing in the Assets panel, as a grid tile and as a list row: it has the sign of
// the Missing Assets tab in place of an icon, and its name has the error color. The views reuse an item for another
// asset, so an item keeps nothing of the look that it had before.

#include <gtest/gtest.h>

#include "Assets/AssetItemLook.h"
#include "InspectorLayoutFixture.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UI/UIStyle.h"

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{
constexpr std::string_view kMissingSign = "alert-circle.svg";

constexpr AssetItemLook kFolder{.IsFolder = true};
constexpr AssetItemLook kScene{.IsScene = true};
constexpr AssetItemLook kScript{.IsScript = true};
constexpr AssetItemLook kVideo{.IsVideo = true};
constexpr AssetItemLook kMissing{.IsMissing = true};
constexpr AssetItemLook kOtherFile{};

// The style classes of an item that shows each of `looks` in turn.
std::vector<std::string> ClassesAfter(std::initializer_list<AssetItemLook> looks)
{
    UIElement item;
    for (const AssetItemLook& look : looks)
        ApplyAssetItemLook(item, look);
    return item.GetClasses();
}

struct ShownItem
{
    UIElement* Icon = nullptr;
    Label* Name = nullptr;

    std::string Image() const { return Icon->GetResolvedStyle().Visual.BackgroundImage.Source.Value; }
    std::uint32_t ImageTint() const { return Icon->GetResolvedStyle().Visual.BackgroundImage.Tint; }
    std::uint32_t NameColor() const { return Name->GetResolvedStyle().Visual.Color; }
};

// The classes that the grid or the list gives an item, its icon and its name.
struct ViewClasses
{
    std::string_view Item;
    std::string_view Icon;
    std::string_view Name;
};
constexpr ViewClasses kGrid{"grid-cell", "thumb", "grid-title"};
constexpr ViewClasses kList{"list-item", "list-item-icon", "list-label"};

// Adds an item of `view` that shows each of `looks` in turn.
ShownItem AddItem(UIElement& parent, const ViewClasses& view, std::initializer_list<AssetItemLook> looks)
{
    auto item = std::make_unique<UIElement>();
    item->AddClass(std::string(view.Item));
    for (const AssetItemLook& look : looks)
        ApplyAssetItemLook(*item, look);
    auto icon = std::make_unique<UIElement>();
    icon->AddClass(std::string(view.Icon));
    auto name = std::make_unique<Label>();
    name->AddClass(std::string(view.Name));
    name->SetText("Wall");
    const ShownItem shown{icon.get(), name.get()};
    item->AddChild(std::move(icon));
    item->AddChild(std::move(name));
    parent.AddChild(std::move(item));
    return shown;
}
} // namespace

TEST(AssetItemLookTests, AMissingAssetLooksMissingAndNotLikeItsType)
{
    for (const char* path : {"Rooms/Door.cs", "Rooms/Attic.scene", "Rooms/Intro.MP4", "Rooms/Wall.material"})
    {
        const AssetItemLook look = DescribeAssetItem(path, false, true);
        EXPECT_EQ(ClassesAfter({look}), std::vector<std::string>{"missing-asset"}) << path;
        EXPECT_TRUE(look.HasThemeIcon()) << path << ": a thumbnail would hide the sign";
    }
}

TEST(AssetItemLookTests, AFileLooksLikeItsTypeAndAFolderLikeAFolder)
{
    EXPECT_EQ(ClassesAfter({DescribeAssetItem("Rooms.scene", true, false)}), std::vector<std::string>{"folder"});
    EXPECT_EQ(ClassesAfter({DescribeAssetItem("Rooms/Attic.scene", false, false)}), std::vector<std::string>{"scene"});
    EXPECT_EQ(ClassesAfter({DescribeAssetItem("Rooms/Door.cs", false, false)}), std::vector<std::string>{"script"});
    EXPECT_EQ(ClassesAfter({DescribeAssetItem("Rooms/Door.cpp", false, false)}), std::vector<std::string>{"script"});
    EXPECT_EQ(ClassesAfter({DescribeAssetItem("Rooms/Intro.MP4", false, false)}), std::vector<std::string>{"video"});
    const AssetItemLook material = DescribeAssetItem("Rooms/Wall.material", false, false);
    EXPECT_EQ(ClassesAfter({material}), std::vector<std::string>{});
    EXPECT_FALSE(material.HasThemeIcon()) << "a material shows its thumbnail";
}

TEST(AssetItemLookTests, AnItemKeepsNothingOfTheLookBefore)
{
    for (const AssetItemLook& before : {kMissing, kFolder, kScene, kScript, kVideo})
    {
        for (const AssetItemLook& now : {kMissing, kFolder, kScene, kScript, kVideo, kOtherFile})
            EXPECT_EQ(ClassesAfter({before, now}), ClassesAfter({now}));
    }
}

TEST(AssetItemLookTests, TheThemeGivesAMissingAssetASignAndTheErrorColorInBothViews)
{
    for (const ViewClasses& view : {kGrid, kList})
    {
        SCOPED_TRACE(view.Item);
        auto root = std::make_unique<UIElement>();
        const ShownItem missing = AddItem(*root, view, {kMissing});
        const ShownItem file = AddItem(*root, view, {kOtherFile});
        const ShownItem folder = AddItem(*root, view, {kFolder});
        const ShownItem folderAfterMissing = AddItem(*root, view, {kMissing, kFolder});

        InspectorLayoutTesting::InspectorLayoutFixture fixture;
        fixture.UseEditorTheme = true;
        if (!fixture.Build(std::move(root)))
            GTEST_SKIP() << fixture.Diagnostic;

        EXPECT_TRUE(missing.Image().ends_with(kMissingSign)) << missing.Image();
        EXPECT_EQ(missing.ImageTint(), missing.NameColor());
        EXPECT_NE(missing.NameColor(), file.NameColor());
        EXPECT_FALSE(folder.Image().empty() || folder.Image().ends_with(kMissingSign)) << folder.Image();
        EXPECT_EQ(folderAfterMissing.Image(), folder.Image());
        EXPECT_EQ(folderAfterMissing.NameColor(), folder.NameColor());
    }
}
