#include <gtest/gtest.h>

#include "Core/WindowInputRouter.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityCommands.h"
#include "EditorContextMenu/DirectoryMenuEditItems.h"
#include "Editor/Shortcuts/EditorShortcuts.h"
#include "EditorInputActions.h"
#include "SceneView/SceneViewport/SceneViewCameraGesture.h"
#include "Terrain/TerrainBrush/TerrainBrushSettings.h"
#include "UI/Controls/ItemSizeSlider.h"
#include "UI/Interaction/ItemResizeGesture.h"
#include "UI/UIEvents.h"

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Platform/Capabilities.h"
#include "Platform/ContextMenu.h"
#include "RecordingContextMenu.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using namespace GameEngine;
using Editor::DefaultShortcutBindings;
using Editor::LoadShortcutBindings;
using Editor::SaveShortcutBindings;
using Editor::SettingsStore;
using Editor::ShortcutBinding;
using Editor::ShortcutCatalogEntry;
using Editor::GetShortcutCatalog;

// The store never touches disk in these tests: Load()/Save() are not called,
// so LoadShortcutBindings/SaveShortcutBindings operate on the in-memory JSON.
SettingsStore MakeStore()
{
    return SettingsStore(std::filesystem::path("EditorShortcutsTests_never_written.json"));
}

ShortcutCatalogEntry ActionEntry()
{
    ShortcutCatalogEntry e;
    e.groupLabel = "Test";
    e.displayName = "Action Entry";
    e.context = 0x1234;
    e.action = 0x5678;
    e.defaultKey = Input::kKeyCode_S;
    e.defaultMods = Input::kModControl;
    return e;
}

ShortcutCatalogEntry ManualEntry()
{
    ShortcutCatalogEntry e;
    e.groupLabel = "Test";
    e.displayName = "Manual Entry";
    e.defaultKey = Input::kKeyCode_D;
    e.defaultMods = 0;
    return e;
}

ShortcutCatalogEntry DualDefaultEntry()
{
    ShortcutCatalogEntry e = ActionEntry();
    e.defaultKey2 = Input::kKeyCode_S;
    e.defaultMods2 = Input::kModSuper;
    return e;
}

const ShortcutCatalogEntry* FindCatalogEntry(std::string_view group, std::string_view name)
{
    for (const ShortcutCatalogEntry& entry : GetShortcutCatalog())
    {
        if (std::string_view(entry.groupLabel) == group && std::string_view(entry.displayName) == name)
            return &entry;
    }
    return nullptr;
}

void SetUserDataRoot(const std::string& root)
{
#ifdef _WIN32
    _putenv_s("GE_EDITOR_USER_DATA_ROOT", root.c_str());
#else
    if (root.empty())
        unsetenv("GE_EDITOR_USER_DATA_ROOT");
    else
        setenv("GE_EDITOR_USER_DATA_ROOT", root.c_str(), 1);
#endif
}

// The process-wide binding cache loads the editor preferences file. For one test, point the
// preferences at an empty user-data directory so lookups see the catalog defaults and not this
// machine's rebinds; afterwards put the previous root back. Saving any binding drops what is
// cached, on the way in and on the way out.
struct ScopedCatalogDefaultBindings
{
    std::string Previous;

    ScopedCatalogDefaultBindings()
    {
        if (const char* previous = std::getenv("GE_EDITOR_USER_DATA_ROOT"))
            Previous = previous;
        const std::filesystem::path root =
            std::filesystem::temp_directory_path() / "EditorShortcutsTests_default_bindings";
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);
        SetUserDataRoot(root.string());
        DropCachedBindings();
    }

    ~ScopedCatalogDefaultBindings()
    {
        SetUserDataRoot(Previous);
        DropCachedBindings();
    }

    static void DropCachedBindings()
    {
        auto store = MakeStore();
        SaveShortcutBindings(store, ManualEntry(), {});
    }
};

std::string StoreKeyOf(const SettingsStore& store)
{
    // The single key the entry serialized under.
    for (auto it = store.Json().begin(); it != store.Json().end(); ++it)
    {
        if (it.key().rfind("shortcuts.", 0) == 0)
            return it.key();
    }
    return {};
}
} // namespace

TEST(EditorShortcutsBindings, MissingKeyFallsBackToTheDefaultChord)
{
    const auto store = MakeStore();
    const auto bindings = LoadShortcutBindings(store, ActionEntry());
    ASSERT_EQ(bindings.size(), 1u);
    EXPECT_EQ(bindings[0].key, Input::kKeyCode_S);
    EXPECT_EQ(bindings[0].mods, Input::kModControl);
}

TEST(EditorShortcutsBindings, MissingKeyFallsBackToBothDefaultChords)
{
    const auto store = MakeStore();
    const auto bindings = LoadShortcutBindings(store, DualDefaultEntry());
    ASSERT_EQ(bindings.size(), 2u);
    EXPECT_EQ(bindings[0].mods, Input::kModControl);
    EXPECT_EQ(bindings[1].mods, Input::kModSuper);
    EXPECT_EQ(bindings[1].key, Input::kKeyCode_S);
}

TEST(EditorShortcutsBindings, SaveThenLoadRoundTripsACustomChordList)
{
    auto store = MakeStore();
    const auto entry = ActionEntry();
    const std::vector<ShortcutBinding> custom = {
        {Input::kKeyCode_K, Input::kModAlt},
        {Input::kKeyCode_L, Input::kModControl | Input::kModShift},
    };
    SaveShortcutBindings(store, entry, custom);
    EXPECT_EQ(LoadShortcutBindings(store, entry), custom);
}

TEST(EditorShortcutsBindings, SavingTheDefaultSetRemovesTheOverrideKey)
{
    auto store = MakeStore();
    const auto entry = DualDefaultEntry();
    SaveShortcutBindings(store, entry, {{Input::kKeyCode_K, 0}});
    ASSERT_FALSE(StoreKeyOf(store).empty());
    // Restoring exactly the two-default set counts as default: no override row.
    SaveShortcutBindings(store, entry, DefaultShortcutBindings(entry));
    EXPECT_TRUE(StoreKeyOf(store).empty());
}

TEST(EditorShortcutsBindings, SavingAnEmptyListRemovesTheOverrideKey)
{
    auto store = MakeStore();
    const auto entry = ActionEntry();
    SaveShortcutBindings(store, entry, {{Input::kKeyCode_K, 0}});
    SaveShortcutBindings(store, entry, {});
    EXPECT_TRUE(StoreKeyOf(store).empty());
}

TEST(EditorShortcutsBindings, LegacyObjectFormStillLoads)
{
    auto store = MakeStore();
    const auto entry = ActionEntry();
    // Write an override in array form, then rewrite it as the legacy single
    // object {"key":K,"mods":M} under the same store key.
    SaveShortcutBindings(store, entry, {{Input::kKeyCode_K, 0}});
    const std::string key = StoreKeyOf(store);
    ASSERT_FALSE(key.empty());
    store.Json()[key] = nlohmann::json{{"key", Input::kKeyCode_Q}, {"mods", Input::kModShift}};
    const auto bindings = LoadShortcutBindings(store, entry);
    ASSERT_EQ(bindings.size(), 1u);
    EXPECT_EQ(bindings[0].key, Input::kKeyCode_Q);
    EXPECT_EQ(bindings[0].mods, Input::kModShift);
}

TEST(EditorShortcutsBindings, MalformedEntriesAreSkippedAndFallBackToDefaults)
{
    auto store = MakeStore();
    const auto entry = ActionEntry();
    SaveShortcutBindings(store, entry, {{Input::kKeyCode_K, 0}});
    const std::string key = StoreKeyOf(store);
    ASSERT_FALSE(key.empty());
    // No parseable element: string, object without "key", non-integer key.
    store.Json()[key] = nlohmann::json::array(
        {"Ctrl+S", nlohmann::json{{"mods", 2}}, nlohmann::json{{"key", "S"}}});
    const auto bindings = LoadShortcutBindings(store, entry);
    EXPECT_EQ(bindings, DefaultShortcutBindings(entry));
}

TEST(EditorShortcutsBindings, ManualEntriesKeyByGroupAndName)
{
    auto store = MakeStore();
    SaveShortcutBindings(store, ManualEntry(), {{Input::kKeyCode_K, 0}});
    const std::string key = StoreKeyOf(store);
    EXPECT_EQ(key, "shortcuts.manual.Test.Manual Entry");
}

TEST(EditorShortcutsFormat, FormatsModifierOrderAndSentinels)
{
    EXPECT_EQ(Editor::FormatShortcutBinding(0, Input::kModControl), "Unbound");
    EXPECT_EQ(Editor::FormatShortcutBinding(Input::kKeyCode_S,
                                            Input::kModControl | Input::kModShift | Input::kModAlt),
              "Ctrl+Alt+Shift+S");
    const std::string scroll =
        Editor::FormatShortcutBinding(Editor::kShortcutKeyMouseScroll, Input::kModControl);
    EXPECT_EQ(scroll, "Ctrl+Scroll");
}

TEST(EditorShortcutsFormat, CountsModifiersAndClassifiesModifierKeys)
{
    EXPECT_EQ(Editor::CountShortcutModifiers(0), 0);
    EXPECT_EQ(Editor::CountShortcutModifiers(Input::kModControl | Input::kModShift), 2);
    EXPECT_EQ(Editor::CountShortcutModifiers(Input::kModControl | Input::kModShift |
                                             Input::kModAlt | Input::kModSuper),
              4);
    EXPECT_TRUE(Editor::IsModifierKey(Input::kKeyCode_LeftShift));
    EXPECT_TRUE(Editor::IsModifierKey(Input::kKeyCode_RightSuper));
    EXPECT_FALSE(Editor::IsModifierKey(Input::kKeyCode_S));
}

TEST(EditorShortcutsCapture, SuppressionFollowsTheArmedCountAndConsumedLatch)
{
    ASSERT_FALSE(Editor::ShouldSuppressEditorShortcutActions());

    Editor::SetShortcutCaptureActive(true);
    EXPECT_TRUE(Editor::ShouldSuppressEditorShortcutActions());
    Editor::SetShortcutCaptureActive(true);
    Editor::SetShortcutCaptureActive(false);
    EXPECT_TRUE(Editor::ShouldSuppressEditorShortcutActions()) << "count is 2-1=1, still armed";
    Editor::SetShortcutCaptureActive(false);
    EXPECT_FALSE(Editor::ShouldSuppressEditorShortcutActions());

    // Extra disarms must not go negative and re-suppress on the next arm pair.
    Editor::SetShortcutCaptureActive(false);
    Editor::SetShortcutCaptureActive(true);
    EXPECT_TRUE(Editor::ShouldSuppressEditorShortcutActions());
    Editor::SetShortcutCaptureActive(false);
    EXPECT_FALSE(Editor::ShouldSuppressEditorShortcutActions());

    // The consumed-key latch suppresses exactly one frame.
    Editor::NoteShortcutCaptureConsumedKey();
    EXPECT_FALSE(Editor::AllowShortcutActionsThisFrame()) << "latched frame is suppressed";
    EXPECT_TRUE(Editor::AllowShortcutActionsThisFrame()) << "latch clears after one sample";
}


// The catalog's one platform-conditional default. Finder renames on Return, so
// macOS binds Return alongside F2; every other platform leaves Return to the
// Assets panel's open behaviour, as Explorer and the Linux file managers do.
// F2 is the binding both platforms share.
TEST(EditorShortcutsBindings, AssetsRenameBindsReturnOnMacOsOnly)
{
    const ShortcutCatalogEntry* rename = nullptr;
    for (const ShortcutCatalogEntry& entry : GetShortcutCatalog())
    {
        if (std::string_view(entry.groupLabel) == "Assets" &&
            std::string_view(entry.displayName) == "Rename")
        {
            rename = &entry;
            break;
        }
    }
    ASSERT_NE(rename, nullptr);

    const std::vector<ShortcutBinding> defaults = DefaultShortcutBindings(*rename);
    ASSERT_FALSE(defaults.empty());
    EXPECT_EQ(defaults[0].key, Input::kKeyCode_F2);
    EXPECT_EQ(defaults[0].mods, 0);

#ifdef __APPLE__
    ASSERT_EQ(defaults.size(), 2u);
    EXPECT_EQ(defaults[1].key, Input::kKeyCode_Enter);
    EXPECT_EQ(defaults[1].mods, 0) << "an unmodified Return, so it reads as the Finder gesture";
#else
    EXPECT_EQ(defaults.size(), 1u) << "Return keeps its open behaviour off macOS";
#endif
}

// A menu row shows the key its panel's key map binds now, so a rebinding shows in the menu too.
TEST(EditorShortcutsBindings, EditMenuRowsShowTheKeysTheKeyMapBinds)
{
    ScopedCatalogDefaultBindings defaults;
    const int primary = Platform::PrimaryShortcutModifierIsCommand() ? Input::kModSuper : Input::kModControl;
    auto buildEntityMenu = []
    {
        ContextMenuBuilder builder;
        Editor::AddHierarchyEntityEditItems(builder);
        EditorTesting::RecordingContextMenu menu;
        builder.Build(&menu);
        return menu;
    };

    const EditorTesting::RecordingContextMenu entityMenu = buildEntityMenu();
    EXPECT_EQ(entityMenu.ShortcutOf("Rename"), "F2");
    EXPECT_EQ(entityMenu.ShortcutOf("Duplicate"), Editor::FormatShortcutBinding(Input::kKeyCode_D, primary));
    EXPECT_EQ(entityMenu.ShortcutOf("Delete"), "Del") << "the desktop form of the key, not the row's own word again";

    ContextMenuBuilder folderBuilder;
    AddDirectoryEditItems(folderBuilder);
    EditorTesting::RecordingContextMenu folderMenu;
    folderBuilder.Build(&folderMenu);
    EXPECT_EQ(folderMenu.ShortcutOf("Rename"), "F2");
    EXPECT_EQ(folderMenu.ShortcutOf("Delete"), "") << "the Assets panel binds no key to Delete";

    const ShortcutCatalogEntry* rename = nullptr;
    for (const ShortcutCatalogEntry& entry : GetShortcutCatalog())
    {
        if (std::string_view(entry.groupLabel) == "Hierarchy" && std::string_view(entry.displayName) == "Rename")
            rename = &entry;
    }
    ASSERT_NE(rename, nullptr);
    auto store = Editor::OpenEditorPreferences();
    SaveShortcutBindings(store, *rename, {{Input::kKeyCode_F3, 0}});
    ASSERT_TRUE(store.Save());
    EXPECT_EQ(buildEntityMenu().ShortcutOf("Rename"), "F3") << "the menu shows a key the key map no longer binds";
}

// Design 4.2.1: the primary modifier with Shift and P creates a prefab in the Hierarchy, and no other
// entry of the catalog binds that chord.
TEST(EditorShortcutsBindings, TheCreatePrefabKeyIsPrimaryShiftPAndBindsNothingElse)
{
    ScopedCatalogDefaultBindings defaults;
    const int primary = Platform::PrimaryShortcutModifierIsCommand() ? Input::kModSuper : Input::kModControl;
    const int chord = primary | Input::kModShift;

    EXPECT_TRUE(Editor::MatchesCatalogShortcut("Hierarchy", "Create Prefab", Input::kKeyCode_P, chord));
    EXPECT_FALSE(Editor::MatchesCatalogShortcut("Hierarchy", "Create Prefab", Input::kKeyCode_P, primary))
        << "the primary modifier with P toggles play mode";
    const auto& catalog = Editor::GetShortcutCatalog();
    const auto entry = std::find_if(catalog.begin(), catalog.end(),
                                    [](const Editor::ShortcutCatalogEntry& candidate)
                                    {
                                        return std::string_view(candidate.groupLabel) == "Hierarchy" &&
                                               std::string_view(candidate.displayName) == "Create Prefab";
                                    });
    ASSERT_NE(entry, catalog.end());
    EXPECT_EQ(Editor::FindShortcutConflict(*entry, Input::kKeyCode_P, chord), nullptr);
    EXPECT_EQ(Editor::CatalogShortcutLabel("Hierarchy", "Create Prefab"),
              Editor::FormatShortcutBinding(Input::kKeyCode_P, chord));
}

// The File menu's Save Scene and Save Scene As... items show these catalog entries' bindings.
TEST(EditorShortcutsBindings, FileMenuSaveEntriesShowTheirDefaultBindings)
{
    ScopedCatalogDefaultBindings defaults;
    const int primary = Platform::PrimaryShortcutModifierIsCommand() ? Input::kModSuper : Input::kModControl;
    EXPECT_EQ(Editor::CatalogShortcutLabel("Global", "Save Scene"), Editor::FormatShortcutBinding(Input::kKeyCode_S, primary));
    EXPECT_EQ(Editor::CatalogShortcutLabel("Global", "Save Scene As"),
              Editor::FormatShortcutBinding(Input::kKeyCode_S, primary | Input::kModShift));
}

// The Hierarchy's key map, through the catalog's defaults: F2 renames the selected entity,
// Delete deletes it and the primary modifier with D duplicates it, each as the command id its
// context menu entry carries. macOS also renames on Return, as the Assets panel does.
TEST(EditorShortcutsBindings, HierarchyKeysNameTheEntityEditCommands)
{
    ScopedCatalogDefaultBindings defaults;
    const int primary = Platform::PrimaryShortcutModifierIsCommand() ? Input::kModSuper : Input::kModControl;

    EXPECT_EQ(Editor::HierarchyEntityCommandForKey(Input::kKeyCode_F2, 0), Editor::kHierarchyCmdRename)
        << "F2 does not rename in the Hierarchy";
    EXPECT_EQ(Editor::HierarchyEntityCommandForKey(Input::kKeyCode_Delete, 0), Editor::kHierarchyCmdDelete);
    EXPECT_EQ(Editor::HierarchyEntityCommandForKey(Input::kKeyCode_D, primary), Editor::kHierarchyCmdDuplicate);
    EXPECT_EQ(Editor::HierarchyEntityCommandForKey(Input::kKeyCode_F2, Input::kModShift), 0u)
        << "Shift+F2 belongs to the CPU profiler, not to rename";
#ifdef __APPLE__
    EXPECT_EQ(Editor::HierarchyEntityCommandForKey(Input::kKeyCode_Enter, 0), Editor::kHierarchyCmdRename);
#else
    EXPECT_EQ(Editor::HierarchyEntityCommandForKey(Input::kKeyCode_Enter, 0), 0u);
#endif
}

// The Scribe outline's key map, through the catalog's defaults: Delete removes the selected state, as Delete deletes
// the selected entity in the Hierarchy. Shift+Delete does not.
TEST(EditorShortcutsBindings, DeleteRemovesTheSelectedStateInTheScribeOutline)
{
    ScopedCatalogDefaultBindings defaults;
    EXPECT_TRUE(Editor::MatchesCatalogShortcut("Scribe", "Remove State", Input::kKeyCode_Delete, 0));
    EXPECT_FALSE(Editor::MatchesCatalogShortcut("Scribe", "Remove State", Input::kKeyCode_Delete, Input::kModShift));
}

TEST(EditorShortcutsBindings, TheTerrainBrushRowsNameTheKeysTheBrushTakesAndTheCameraRowsTheKeysTheViewSteps)
{
    using Settings = Editor::SceneTools::TerrainBrushSettings;
    struct Row
    {
        const char* Name;
        char Key;
    };
    const Row rows[] = {
        {"Raise", Settings::kRaiseKey},          {"Lower", Settings::kLowerKey},
        {"Paint", Settings::kPaintKey},          {"Smaller Radius", Settings::kSmallerKey},
        {"Larger Radius", Settings::kLargerKey}, {"Weaker", Settings::kWeakerKey},
        {"Stronger", Settings::kStrongerKey},
    };
    for (const Row& row : rows)
    {
        SCOPED_TRACE(row.Name);
        const ShortcutCatalogEntry* entry = FindCatalogEntry("Terrain Brush", row.Name);
        ASSERT_NE(entry, nullptr);
        EXPECT_EQ(entry->defaultKey, static_cast<int>(row.Key));
        EXPECT_EQ(entry->defaultMods, 0);
        EXPECT_TRUE(entry->readOnly) << "the brush reads its keys from TerrainBrushSettings, not from the catalog";
    }
    const ShortcutCatalogEntry* back = FindCatalogEntry("Scene View", "Previous Camera View");
    const ShortcutCatalogEntry* forward = FindCatalogEntry("Scene View", "Next Camera View");
    ASSERT_NE(back, nullptr);
    ASSERT_NE(forward, nullptr);
    EXPECT_EQ(back->defaultKey, SceneViewCameraGesture::kPreviousViewKey);
    EXPECT_EQ(forward->defaultKey, SceneViewCameraGesture::kNextViewKey);}

TEST(EditorShortcutsBindings, StoredBareWheelCannotReplaceItemResizeDefaults)
{
    auto store = MakeStore();
    for (const auto& entry : GetShortcutCatalog())
    {
        if (std::string_view(entry.groupLabel) != "View Navigation" ||
            std::string_view(entry.displayName) != "Resize Items")
            continue;
        SaveShortcutBindings(store, entry, {{Editor::kShortcutKeyMouseScroll, 0}});
        EXPECT_EQ(LoadShortcutBindings(store, entry), DefaultShortcutBindings(entry));
        for (const auto& binding : LoadShortcutBindings(store, entry))
            EXPECT_NE(binding.mods & Input::kModShortcutMask, 0);
        return;
    }
    FAIL() << "Resize Items shortcut missing from catalog";
}

TEST(EditorShortcutsBindings, OrdinaryScrollActionsStillAllowBareWheel)
{
    auto store = MakeStore();
    auto entry = ManualEntry();
    SaveShortcutBindings(store, entry, {{Editor::kShortcutKeyMouseScroll, 0}});
    const auto loaded = LoadShortcutBindings(store, entry);
    ASSERT_EQ(loaded.size(), 1u);
    EXPECT_EQ(loaded[0].key, Editor::kShortcutKeyMouseScroll);
    EXPECT_EQ(loaded[0].mods, 0);
}

// Resize Items and Asset Preview's Cycle Animation both default to Ctrl+Scroll, but they act on
// different panels, so re-recording either default must not raise the conflict prompt whose
// "reassign" strips the other action's binding.
TEST(EditorShortcutsConflicts, WheelBindingsInDifferentPanelsDoNotConflict)
{
    ScopedCatalogDefaultBindings defaults;
    const ShortcutCatalogEntry* resize = FindCatalogEntry("View Navigation", "Resize Items");
    const ShortcutCatalogEntry* cycle = FindCatalogEntry("Asset Preview", "Cycle Animation");
    ASSERT_NE(resize, nullptr);
    ASSERT_NE(cycle, nullptr);

    for (const ShortcutBinding& binding : DefaultShortcutBindings(*resize))
        EXPECT_EQ(Editor::FindShortcutConflict(*resize, binding.key, binding.mods), nullptr)
            << Editor::FormatShortcutBinding(binding.key, binding.mods);
    for (const ShortcutBinding& binding : DefaultShortcutBindings(*cycle))
        EXPECT_EQ(Editor::FindShortcutConflict(*cycle, binding.key, binding.mods), nullptr)
            << Editor::FormatShortcutBinding(binding.key, binding.mods);
}

// The positive control for the test above: inside one panel a wheel binding still collides, so
// Cycle Animation cannot take the bare wheel that Dolly In/Out already owns.
TEST(EditorShortcutsConflicts, WheelBindingsInOnePanelStillConflict)
{
    ScopedCatalogDefaultBindings defaults;
    const ShortcutCatalogEntry* cycle = FindCatalogEntry("Asset Preview", "Cycle Animation");
    const ShortcutCatalogEntry* dolly = FindCatalogEntry("Asset Preview", "Dolly In/Out");
    ASSERT_NE(cycle, nullptr);
    ASSERT_NE(dolly, nullptr);
    EXPECT_EQ(Editor::FindShortcutConflict(*cycle, Editor::kShortcutKeyMouseScroll, 0), dolly);
}

// Keys stay global: only the wheel is scoped to a panel.
TEST(EditorShortcutsConflicts, KeyBindingsStillConflictAcrossGroups)
{
    ScopedCatalogDefaultBindings defaults;
    const ShortcutCatalogEntry* resize = FindCatalogEntry("View Navigation", "Resize Items");
    const ShortcutCatalogEntry* saveScene = FindCatalogEntry("Global", "Save Scene");
    ASSERT_NE(resize, nullptr);
    ASSERT_NE(saveScene, nullptr);
    const ShortcutBinding saveDefault = DefaultShortcutBindings(*saveScene).front();
    EXPECT_EQ(Editor::FindShortcutConflict(*resize, saveDefault.key, saveDefault.mods), saveScene);
}

// The size slider's tooltip names the Resize Items chord the gesture really uses, and follows a
// rebind made in Keyboard Shortcuts. The Settings page saves the bindings before it writes the
// preferences file, so the tooltip must take them from the save, not from disk.
TEST(ItemSizeSliderTooltip, NamesTheLiveBindingAndFollowsARebind)
{
    ScopedCatalogDefaultBindings defaults;
    const ShortcutCatalogEntry& resizeItems = Editor::ItemResizeGestureCatalogEntry();
    ASSERT_STREQ(resizeItems.displayName, "Resize Items");
    const std::string defaultChord = Editor::FormatShortcutBinding(resizeItems.defaultKey, resizeItems.defaultMods);
    const std::string reboundChord = Editor::FormatShortcutBinding(Editor::kShortcutKeyMouseScroll, Input::kModAlt);
    ASSERT_NE(defaultChord, reboundChord);

    EditorUI::ItemSizeSlider slider;
    EXPECT_NE(slider.GetTooltip().find(defaultChord), std::string::npos) << slider.GetTooltip();

    auto store = MakeStore();
    SaveShortcutBindings(store, ManualEntry(), {{Input::kKeyCode_E, 0}});
    EXPECT_NE(slider.GetTooltip().find(defaultChord), std::string::npos)
        << "another entry's save changed the tooltip: " << slider.GetTooltip();

    SaveShortcutBindings(store, resizeItems, {{Editor::kShortcutKeyMouseScroll, Input::kModAlt}});
    EXPECT_NE(slider.GetTooltip().find(reboundChord), std::string::npos) << slider.GetTooltip();
    EXPECT_EQ(slider.GetTooltip().find(defaultChord), std::string::npos) << slider.GetTooltip();

    SaveShortcutBindings(store, resizeItems, {});
    EXPECT_NE(slider.GetTooltip().find(defaultChord), std::string::npos)
        << "clearing the rebind did not bring back the default chord: " << slider.GetTooltip();
}

namespace
{
// One wheel step up over the slider, as the UI manager delivers it.
void WheelOver(EditorUI::ItemSizeSlider& slider)
{
    UIEvent e{};
    e.Id = kEventScroll;
    e.ScrollY = -30.0f;
    slider.DispatchEvent(e);
}
} // namespace

// The wheel still reaches a disabled element, so the size slider refuses the resize gesture
// itself while it, or a container around it, is disabled.
TEST(ItemSizeSliderGesture, ADisabledSliderOrContainerIgnoresTheResizeGesture)
{
    struct RestoreMatcher { ~RestoreMatcher() { UI::SetItemResizeGestureMatcher(nullptr); } } restore;
    UI::SetItemResizeGestureMatcher([](int) { return true; });
    UIElement container;
    auto ownedSlider = std::make_unique<EditorUI::ItemSizeSlider>();
    EditorUI::ItemSizeSlider& slider = *ownedSlider;
    container.AddChild(std::move(ownedSlider));
    int resizes = 0;
    slider.SetOnResizeGesture([&resizes](float) { ++resizes; });

    WheelOver(slider);
    EXPECT_EQ(resizes, 1) << "the enabled slider ignored the gesture";
    slider.SetEnabled(false);
    WheelOver(slider);
    EXPECT_EQ(resizes, 1) << "a disabled slider resized the items";
    slider.SetEnabled(true);
    container.SetEnabled(false);
    WheelOver(slider);
    EXPECT_EQ(resizes, 1) << "a slider inside a disabled container resized the items";
}

// ---------------------------------------------------------------------------
// Which editor shortcuts a game in Play cannot take. The editor's registration
// (RegisterEditorInputActions) flags its modifier chords hostReserved, and the
// window router gives those to the editor ahead of the game; a bare key stays
// the game's first.
// ---------------------------------------------------------------------------
namespace
{
struct EditorAndGame
{
    Input::InputSystem Editor;
    Input::InputSystem Game{Input::SinkRole::Gameplay};
    WindowInputRouterConfig Config;
    // The editor hands the window's play surface to the router only while play
    // runs with the Game View as that window's active tab.
    bool GameViewActiveInPlay = true;

    EditorAndGame()
    {
        EditorInput::RegisterEditorInputActions(Editor);
        Config.getInput = [this] { return &Editor; };
        Config.getPlaySurface = [this]
        {
            WindowInputRouterConfig::PlaySurface surface;
            if (GameViewActiveInPlay)
                surface.gameplaySink = &Game;
            return surface;
        };
    }

    // One keystroke, as the game polling this key code on its frame sees it.
    void Tap(int key, int mods)
    {
        Editor.ResetState();
        Game.ResetState();
        Game.IsKeyDown(key);
        WindowInputRouter::RouteKey(Config, key, Input::kKeyActionPress, mods);
        WindowInputRouter::RouteKey(Config, key, Input::kKeyActionRelease, mods);
        Editor.Update(0.016f);
        Game.Update(0.016f);
    }
};

const ShortcutCatalogEntry& CatalogEntry(std::string_view displayName)
{
    for (const auto& entry : GetShortcutCatalog())
        if (entry.groupLabel == std::string_view("Global") && entry.displayName == displayName)
            return entry;
    ADD_FAILURE() << "no Global catalog entry named " << displayName;
    return GetShortcutCatalog().front();
}
} // namespace

TEST(EditorReservedShortcuts, EditorChordsReachTheEditorAndBareKeysReachTheGame)
{
    ScopedCatalogDefaultBindings defaults;
    EditorAndGame input;
    struct Chord
    {
        Input::ActionId Action;
        int Key;
        int Mods;
    };
    const Chord reserved[] = {
        {EditorInput::kEditorSaveScene, Input::kKeyCode_S, Input::kModControl},
        {EditorInput::kEditorSaveSceneAs, Input::kKeyCode_S, Input::kModControl | Input::kModShift},
        {EditorInput::kEditorTogglePlayMode, Input::kKeyCode_P, Input::kModControl},
        {EditorInput::kEditorToggleWindowFullscreen, Input::kKeyCode_F, Input::kModControl},
        {EditorInput::kEditorFrameAll, Input::kKeyCode_F, Input::kModAlt},
        {EditorInput::kEditorUniversalSearch, Input::kKeyCode_K, EditorInput::kUniversalSearchDefaultMods},
    };
    for (const Chord& chord : reserved)
    {
        SCOPED_TRACE(testing::Message() << "key=" << chord.Key << " mods=" << chord.Mods);
        input.Tap(chord.Key, chord.Mods);
        EXPECT_TRUE(input.Editor.WasActionTriggered(chord.Action));
        EXPECT_FALSE(input.Game.WasKeyPressed(chord.Key)) << "the game took an editor chord";
    }
    for (const int key : {Input::kKeyCode_G, Input::kKeyCode_F, Input::kKeyCode_Escape})
    {
        SCOPED_TRACE(testing::Message() << "bare key=" << key);
        input.Tap(key, 0);
        EXPECT_TRUE(input.Game.WasKeyPressed(key));
        EXPECT_FALSE(input.Editor.WasKeyPressed(key));
    }
    input.Tap(Input::kKeyCode_A, Input::kModControl);
    EXPECT_TRUE(input.Game.WasKeyPressed(Input::kKeyCode_A)) << "an unreserved chord is the game's";
}

TEST(EditorReservedShortcuts, RebindingOrDisablingAShortcutMovesItsKeyToTheGame)
{
    ScopedCatalogDefaultBindings defaults;
    EditorAndGame input;
    // The preferences' rebind path, which clears and rebinds the action's keys.
    Editor::ApplyShortcutBindings(input.Editor, CatalogEntry("Toggle Play Mode"), {{Input::kKeyCode_F9, 0}});
    input.Tap(Input::kKeyCode_P, Input::kModControl);
    EXPECT_TRUE(input.Game.WasKeyPressed(Input::kKeyCode_P)) << "the old chord stayed reserved";
    input.Tap(Input::kKeyCode_F9, 0);
    EXPECT_TRUE(input.Editor.WasActionTriggered(EditorInput::kEditorTogglePlayMode));
    EXPECT_FALSE(input.Game.WasKeyPressed(Input::kKeyCode_F9));

    input.Editor.SetContextEnabled(EditorInput::kEditorGlobalContext, false);
    input.Tap(Input::kKeyCode_F9, 0);
    EXPECT_TRUE(input.Game.WasKeyPressed(Input::kKeyCode_F9));
    input.Editor.SetContextEnabled(EditorInput::kEditorGlobalContext, true);
    Editor::ApplyShortcutBindings(input.Editor, CatalogEntry("Toggle Play Mode"), {});
    input.Tap(Input::kKeyCode_F9, 0);
    EXPECT_TRUE(input.Game.WasKeyPressed(Input::kKeyCode_F9)) << "an unbound shortcut reserved nothing";
}

// The diagnostic hotkeys (F2 CPU profiler, Shift+F2 off, F3 UI Demo) are bare
// Editor.Global actions: a game in a focused Game View that binds them receives
// them, modified variants included, and the editor acts on them only outside
// that, with the modifiers matched.
TEST(EditorReservedShortcuts, AFocusedGameTakesTheDiagnosticKeysAndTheEditorKeepsThemOutsidePlay)
{
    ScopedCatalogDefaultBindings defaults;
    EditorAndGame input;
    const Input::ContextId gameContext = Input::HashInput("Test.Game");
    const auto bindGame = [&](const char* name, int key, int mods)
    {
        Input::ActionBinding binding{Input::DeviceType::Keyboard, key, 1.0f};
        binding.requiredMods = static_cast<Input::ModifierFlags>(mods);
        binding.forbiddenMods = Input::kShortcutModifiers & ~binding.requiredMods;
        const Input::ActionId id = Input::HashInput(name);
        input.Game.RegisterAction(gameContext, {id, {binding}, /*isAxis=*/false});
        return id;
    };
    struct Chord
    {
        Input::ActionId GameAction;
        int Key;
        int Mods;
    };
    const Chord chords[] = {
        {bindGame("Test.Game.F2", Input::kKeyCode_F2, 0), Input::kKeyCode_F2, 0},
        {bindGame("Test.Game.ShiftF2", Input::kKeyCode_F2, Input::kModShift), Input::kKeyCode_F2, Input::kModShift},
        {bindGame("Test.Game.F3", Input::kKeyCode_F3, 0), Input::kKeyCode_F3, 0},
        {bindGame("Test.Game.ShiftF3", Input::kKeyCode_F3, Input::kModShift), Input::kKeyCode_F3, Input::kModShift},
    };
    input.Game.PushContext(gameContext);

    std::vector<Input::ActionId> diagnostics{EditorInput::kEditorShowUIDemo};
#if GE_ENABLE_CPU_PROFILING
    diagnostics.push_back(EditorInput::kEditorCpuProfiler);
    diagnostics.push_back(EditorInput::kEditorCpuProfilerOff);
#endif
    for (const Chord& chord : chords)
    {
        SCOPED_TRACE(testing::Message() << "focused game, key=" << chord.Key << " mods=" << chord.Mods);
        input.Tap(chord.Key, chord.Mods);
        EXPECT_TRUE(input.Game.WasActionTriggered(chord.GameAction)) << "the editor took the game's key";
        for (const Input::ActionId action : diagnostics)
            EXPECT_FALSE(input.Editor.WasActionTriggered(action));
    }

    input.GameViewActiveInPlay = false;
    input.Tap(Input::kKeyCode_F3, 0);
    EXPECT_TRUE(input.Editor.WasActionTriggered(EditorInput::kEditorShowUIDemo));
    input.Tap(Input::kKeyCode_F3, Input::kModShift);
    EXPECT_FALSE(input.Editor.WasActionTriggered(EditorInput::kEditorShowUIDemo)) << "Shift+F3 is not F3";
#if GE_ENABLE_CPU_PROFILING
    input.Tap(Input::kKeyCode_F2, 0);
    EXPECT_TRUE(input.Editor.WasActionTriggered(EditorInput::kEditorCpuProfiler));
    EXPECT_FALSE(input.Editor.WasActionTriggered(EditorInput::kEditorCpuProfilerOff));
    input.Tap(Input::kKeyCode_F2, Input::kModShift);
    EXPECT_TRUE(input.Editor.WasActionTriggered(EditorInput::kEditorCpuProfilerOff));
    EXPECT_FALSE(input.Editor.WasActionTriggered(EditorInput::kEditorCpuProfiler));
#endif
    input.Tap(Input::kKeyCode_F3, Input::kModControl);
    EXPECT_FALSE(input.Editor.WasActionTriggered(EditorInput::kEditorShowUIDemo)) << "Ctrl+F3 is not F3";
}
