// The script menu registry keeps a fingerprint of the last menu snapshot from the managed
// bridge: an identical snapshot leaves the toolbar clean, and a snapshot whose only change
// is in the bytes of one item's path marks it dirty. A command id resolves to its item's method.

#include <gtest/gtest.h>

#include "Scripting/EditorScriptMenuRegistry.h"

#include <cstdint>
#include <string>
#include <string_view>

using GameEngine::Editor::EditorMenuItemNative;
using GameEngine::Editor::ScriptMenuKind;
using GameEngine::Editor::ScriptMenuRegistry;

namespace
{

EditorMenuItemNative ToolbarItem(std::string_view path, std::string_view method)
{
    EditorMenuItemNative item{};
    item.domainId = 7;
    item.kind = static_cast<uint32_t>(ScriptMenuKind::Toolbar);
    item.pathUtf8 = reinterpret_cast<const uint8_t*>(path.data());
    item.pathLen = static_cast<uint32_t>(path.size());
    item.methodUtf8 = reinterpret_cast<const uint8_t*>(method.data());
    item.methodLen = static_cast<uint32_t>(method.size());
    return item;
}

} // namespace

TEST(ScriptMenuRegistry, OnlyAChangedSnapshotMarksTheToolbarDirty)
{
    ScriptMenuRegistry& registry = ScriptMenuRegistry::Get();
    const EditorMenuItemNative bake = ToolbarItem("Tools/Bake", "Game.Menu.Bake");
    registry.ReplaceFromSnapshot(&bake, 1);
    (void)registry.ConsumeToolbarDirty();

    registry.ReplaceFromSnapshot(&bake, 1);
    EXPECT_FALSE(registry.ConsumeToolbarDirty()) << "an identical snapshot rebuilt the toolbar";

    const EditorMenuItemNative bale = ToolbarItem("Tools/Bale", "Game.Menu.Bake");
    registry.ReplaceFromSnapshot(&bale, 1);
    EXPECT_TRUE(registry.ConsumeToolbarDirty()) << "a changed path did not rebuild the toolbar";
    const auto items = registry.GetToolbarItems();
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items[0].path, "Tools/Bale");

    uint64_t domainId = 0;
    std::string method;
    ASSERT_TRUE(registry.TryResolveCommand(items[0].commandId, domainId, method));
    EXPECT_EQ(domainId, 7u);
    EXPECT_EQ(method, "Game.Menu.Bake");
    EXPECT_FALSE(registry.TryResolveCommand(items[0].commandId + 1, domainId, method));
}
