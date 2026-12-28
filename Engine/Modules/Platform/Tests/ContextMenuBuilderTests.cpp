#include "Platform/ContextMenu.h"
#include "Platform/Shell.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>
#include <filesystem>

using namespace GameEngine;

namespace {

class FakeContextMenu final : public INativeContextMenu {
public:
    struct SubMenuRecord {
        uint32_t    parentId;
        std::string title;
        uint32_t    id;
    };

    struct ItemRecord {
        uint32_t    parentId;
        std::string title;
        uint32_t    commandId;
        uint32_t    flags;
    };

    struct SeparatorRecord {
        uint32_t parentId;
    };

    void Clear() override
    {
        m_SubMenus.clear();
        m_Items.clear();
        m_Separators.clear();
        m_NextId = 1;
    }

    uint32_t AddSubMenu(uint32_t parentId, const std::string& title) override
    {
        const uint32_t id = m_NextId++;
        m_SubMenus.push_back({ parentId, title, id });
        return id;
    }

    void AddItem(uint32_t parentId, const std::string& title, uint32_t commandId, uint32_t ItemFlags) override
    {
        m_Items.push_back({ parentId, title, commandId, ItemFlags });
    }

    void AddSeparator(uint32_t parentId) override
    {
        m_Separators.push_back({ parentId });
    }

    void SetCommandHandler(CommandCallback) override {}
    void SetStateProvider(StateProviderCallback) override {}
    void SetItemEnabled(uint32_t, bool) override {}
    void SetItemChecked(uint32_t, bool) override {}
    void SetSubMenuIcon(uint32_t submenuId, const std::string& imagePath) override
    {
        m_SubMenuIcons.emplace_back(submenuId, imagePath);
    }
    void SetItemShortcut(uint32_t commandId, const std::string& keyText) override
    {
        m_Shortcuts.emplace_back(commandId, keyText);
    }
    void SetItemIcon(uint32_t commandId, const std::string& imagePath) override
    {
        m_ItemIcons.emplace_back(commandId, imagePath);
    }
    void SetItemTooltip(uint32_t commandId, const std::string& text) override
    {
        m_Tooltips.emplace_back(commandId, text);
    }
    void Show(Platform::Window*, int, int) override {}

    std::vector<SubMenuRecord>    m_SubMenus;
    std::vector<ItemRecord>       m_Items;
    std::vector<SeparatorRecord>  m_Separators;
    std::vector<std::pair<uint32_t, std::string>> m_SubMenuIcons;
    std::vector<std::pair<uint32_t, std::string>> m_Shortcuts;
    std::vector<std::pair<uint32_t, std::string>> m_ItemIcons;
    std::vector<std::pair<uint32_t, std::string>> m_Tooltips;

private:
    uint32_t m_NextId = 1;
};

} // namespace


TEST(ContextMenuBuilderTests, BuildsHierarchicalMenuFromPaths)
{
    FakeContextMenu menu;

    std::vector<ContextMenuItemDesc> items;
    items.push_back({ "File/Open", 1u, MenuItemFlag_None, 10 });
    items.push_back({ "File/Save", 2u, MenuItemFlag_None, 5 });
    items.push_back({ "Edit/Undo", 3u, MenuItemFlag_Disabled, 0 });

    BuildContextMenuFromPaths(&menu, items, /*SortByPriorityThenPath=*/true);

    ASSERT_EQ(menu.m_SubMenus.size(), 2u);
    EXPECT_EQ(menu.m_SubMenus[0].title, "Edit");
    EXPECT_EQ(menu.m_SubMenus[0].parentId, 0u);
    EXPECT_EQ(menu.m_SubMenus[1].title, "File");
    EXPECT_EQ(menu.m_SubMenus[1].parentId, 0u);

    const uint32_t editId = menu.m_SubMenus[0].id;
    const uint32_t fileId = menu.m_SubMenus[1].id;

    ASSERT_EQ(menu.m_Items.size(), 3u);

    EXPECT_EQ(menu.m_Items[0].title, "Undo");
    EXPECT_EQ(menu.m_Items[0].parentId, editId);
    EXPECT_EQ(menu.m_Items[0].commandId, 3u);
    EXPECT_EQ(menu.m_Items[0].flags, MenuItemFlag_Disabled);

    EXPECT_EQ(menu.m_Items[1].title, "Save");
    EXPECT_EQ(menu.m_Items[1].parentId, fileId);
    EXPECT_EQ(menu.m_Items[1].commandId, 2u);

    EXPECT_EQ(menu.m_Items[2].title, "Open");
    EXPECT_EQ(menu.m_Items[2].parentId, fileId);
    EXPECT_EQ(menu.m_Items[2].commandId, 1u);
}


TEST(ContextMenuBuilderTests, ReusesSubmenusForSharedPrefixes)
{
    FakeContextMenu menu;

    std::vector<ContextMenuItemDesc> items;
    items.push_back({ "File/Open", 1u, MenuItemFlag_None, 0 });
    items.push_back({ "File/Save", 2u, MenuItemFlag_None, 0 });
    items.push_back({ "File/Recent/Project1", 3u, MenuItemFlag_None, 0 });
    items.push_back({ "File/Recent/Project2", 4u, MenuItemFlag_None, 0 });

    BuildContextMenuFromPaths(&menu, items, /*SortByPriorityThenPath=*/false);

    // Expect one "File" submenu and one "Recent" submenu beneath it.
    ASSERT_EQ(menu.m_SubMenus.size(), 2u);
    EXPECT_EQ(menu.m_SubMenus[0].title, "File");
    const uint32_t fileId = menu.m_SubMenus[0].id;
    EXPECT_EQ(menu.m_SubMenus[0].parentId, 0u);

    EXPECT_EQ(menu.m_SubMenus[1].title, "Recent");
    EXPECT_EQ(menu.m_SubMenus[1].parentId, fileId);

    // All items should either be under File or Recent.
    for (const auto& item : menu.m_Items) {
        EXPECT_TRUE(item.parentId == fileId || item.parentId == menu.m_SubMenus[1].id);
    }
}


// Such a row was a submenu with nothing in it: it looked like a choice and lost its tooltip. "View" and "Viewer" share
// their first letters only, so "View" has nothing below it.
TEST(ContextMenuBuilderTests, ARowWithNoCommandAndNothingBelowItIsDisabledAndKeepsItsIconAndTooltip)
{
    FakeContextMenu menu;
    ContextMenuBuilder builder;
    builder.AddItem("Viewer/Open", 1)
        .AddItem("View", 0, MenuItemFlag_Checked, 0, "editor:Icons/eye.svg", {}, "Open a scene first.")
        .AddItem("Viewer/Missing: Rock.fbx", 0, MenuItemFlag_None, 0, "editor:Icons/info.svg");
    builder.Build(&menu, /*SortByPriorityThenPath=*/false);

    ASSERT_EQ(menu.m_SubMenus.size(), 1u);
    EXPECT_EQ(menu.m_SubMenus[0].title, "Viewer");
    ASSERT_EQ(menu.m_Items.size(), 3u);
    const FakeContextMenu::ItemRecord& view = menu.m_Items[1];
    const FakeContextMenu::ItemRecord& missing = menu.m_Items[2];
    EXPECT_EQ(view.title, "View");
    EXPECT_EQ(view.flags, MenuItemFlag_Checked | MenuItemFlag_Disabled);
    EXPECT_EQ(missing.title, "Missing: Rock.fbx");
    EXPECT_EQ(missing.parentId, menu.m_SubMenus[0].id);
    EXPECT_EQ(missing.flags, MenuItemFlag_Disabled);

    EXPECT_NE(view.commandId, 0u) << "no menu gives an icon or a tooltip to id 0";
    EXPECT_NE(missing.commandId, 0u);
    EXPECT_NE(view.commandId, missing.commandId);
    const std::vector<std::pair<uint32_t, std::string>> icons{{view.commandId, "editor:Icons/eye.svg"},
                                                              {missing.commandId, "editor:Icons/info.svg"}};
    EXPECT_EQ(menu.m_ItemIcons, icons);
    const std::vector<std::pair<uint32_t, std::string>> tooltips{{view.commandId, "Open a scene first."}};
    EXPECT_EQ(menu.m_Tooltips, tooltips);
}

TEST(ContextMenuBuilderTests, AppliesIconToCommandlessSubmenu)
{
    FakeContextMenu menu;

    BuildContextMenuFromPaths(&menu,
                              {{ "Create/Terrain", 0u, MenuItemFlag_None, 0, "editor:Icons/terrain.svg" },
                               { "Create/Terrain/Planet", 1u, MenuItemFlag_None, 0 }},
                              /*SortByPriorityThenPath=*/true);

    ASSERT_EQ(menu.m_SubMenuIcons.size(), 1u);
    ASSERT_EQ(menu.m_SubMenus.size(), 2u);
    EXPECT_EQ(menu.m_SubMenuIcons[0].first, menu.m_SubMenus[1].id);
    EXPECT_EQ(menu.m_SubMenuIcons[0].second, "editor:Icons/terrain.svg");
}


TEST(ContextMenuBuilderTests, GivesAnItemItsShortcutText)
{
    FakeContextMenu menu;
    ContextMenuBuilder builder;
    builder.AddItem("Rename", 7, MenuItemFlag_None, 0, {}, "F2")
        .AddItem("Refresh", 8);
    builder.Build(&menu);

    const std::vector<std::pair<uint32_t, std::string>> expected{{7u, "F2"}};
    EXPECT_EQ(menu.m_Shortcuts, expected) << "only the item that names a key shows one";
}

TEST(PlatformShellTests, OpenPath_ReturnsFalseForEmptyAndNonExisting)
{
    using namespace GameEngine::Platform;

    EXPECT_FALSE(OpenPath(std::filesystem::path()));

    const std::filesystem::path bogus = std::filesystem::path("this/path/should/not/exist/hopefully_123456789");
    EXPECT_FALSE(OpenPath(bogus));
}


TEST(PlatformShellTests, ShowInFileManager_ReturnsFalseForEmptyAndNonExisting)
{
    using namespace GameEngine::Platform;

    EXPECT_FALSE(ShowInFileManager(std::filesystem::path()));

    const std::filesystem::path bogus = std::filesystem::path("this/path/should/not/exist/hopefully_987654321");
    EXPECT_FALSE(ShowInFileManager(bogus));
}
