// EditorMenuRegistry semantics — the contracts native menu-contributing
// Editor-kind package modules rely on:
//   * RegisterMenuItem REPLACES a same-Path registration (replace-forward
//     module hot-reload) and the command id stays STABLE across the replace
//     (an un-rebuilt toolbar and a rebuilt one dispatch the same item),
//   * command ids live in the native range, disjoint from built-in and
//     script commands, and are 16-bit (Win32 WM_COMMAND carries LOWORD),
//   * TryInvoke dispatches the registered action and rejects unknown ids,
//   * an item goes when its handle goes, keeps its id for the next
//     registration, and a replaced item's old handle removes nothing,
//   * registration flips the dirty flag exactly once per consume (the editor
//     polls it to rebuild the toolbar after packages load at project open),
//   * items without an Action, without a Path, or without at least
//     "Menu/Item" are rejected loudly,
//   * snapshot ordering is (Priority, Path), and a row keeps its separator,
//   * module-stamped registrations pin the module (C12 unload refusal),
//   * folder context-menu items dispatch with their folder, in a range of
//     their own, and asset menu items with their files, in another.
//
// Links EditorSDK.dll — the same registry Editor.exe and module DLLs share.
// The registry is process-wide: every test uses its own paths.

#include "ECS/ModuleRegistration.h"
#include "Editor/Registries/EditorMenuRegistry.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ed = GameEngine::Editor;
namespace ecs = GameEngine::ECS;

namespace
{

const ed::EditorMenuItemSnapshot* FindByPath(const std::vector<ed::EditorMenuItemSnapshot>& items,
                                             std::string_view path)
{
    const auto it = std::find_if(items.begin(), items.end(),
                                 [&](const ed::EditorMenuItemSnapshot& i) { return i.Path == path; });
    return it == items.end() ? nullptr : &*it;
}

} // namespace

TEST(EditorMenuRegistry, ScopedItemGoesWithItsHandleAndAStaleHandleRemovesNothing)
{
    auto& registry = ed::EditorMenuRegistry::Get();
    int calls = 0;
    auto handle = registry.RegisterMenuItem({"Tools/SdkTest Scoped", 0, [&] { ++calls; }});
    const auto registered = registry.Snapshot();
    const auto* item = FindByPath(registered, "Tools/SdkTest Scoped");
    ASSERT_NE(item, nullptr);
    const uint32_t id = item->CommandId;

    handle.Reset();
    EXPECT_EQ(FindByPath(registry.Snapshot(), "Tools/SdkTest Scoped"), nullptr);
    EXPECT_FALSE(registry.TryInvoke(id));
    EXPECT_EQ(calls, 0);

    auto stale = registry.RegisterMenuItem({"Tools/SdkTest Scoped", 0, [&] { ++calls; }});
    auto current = registry.RegisterMenuItem({"Tools/SdkTest Scoped", 0, [&] { calls += 10; }});
    stale.Reset();
    const auto afterReplace = registry.Snapshot();
    const auto* replaced = FindByPath(afterReplace, "Tools/SdkTest Scoped");
    ASSERT_NE(replaced, nullptr);
    EXPECT_EQ(replaced->CommandId, id) << "the command id must survive removal";
    EXPECT_TRUE(registry.TryInvoke(id));
    EXPECT_EQ(calls, 10);
}

TEST(EditorMenuRegistry, SamePathRegistrationReplacesAndKeepsCommandIdStable)
{
    auto& registry = ed::EditorMenuRegistry::Get();

    int firstCalls = 0;
    int secondCalls = 0;
    const auto firstItem = registry.RegisterMenuItem({"Tools/SdkTest Replace", 0, [&] { ++firstCalls; }});
    const auto beforeReplace = registry.Snapshot();
    const auto* first = FindByPath(beforeReplace, "Tools/SdkTest Replace");
    ASSERT_NE(first, nullptr);
    const uint32_t id = first->CommandId;

    const auto secondItem = registry.RegisterMenuItem({"Tools/SdkTest Replace", 0, [&] { ++secondCalls; }});
    const auto snapshot = registry.Snapshot();
    EXPECT_EQ(std::count_if(snapshot.begin(), snapshot.end(),
                            [](const ed::EditorMenuItemSnapshot& i) {
                                return i.Path == "Tools/SdkTest Replace";
                            }),
              1)
        << "same-path re-registration must not grow the registry";
    const auto* second = FindByPath(snapshot, "Tools/SdkTest Replace");
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->CommandId, id) << "the command id must survive replace-forward";

    EXPECT_TRUE(registry.TryInvoke(id));
    EXPECT_EQ(firstCalls, 0) << "the stale action must stop being dispatched";
    EXPECT_EQ(secondCalls, 1) << "the replacement action must win";
}

TEST(EditorMenuRegistry, CommandIdsAreSixteenBitAndInTheNativeRange)
{
    auto& registry = ed::EditorMenuRegistry::Get();
    const auto registration = registry.RegisterMenuItem({"Tools/SdkTest Range", 0, [] {}});
    const auto snapshot = registry.Snapshot();
    const auto* item = FindByPath(snapshot, "Tools/SdkTest Range");
    ASSERT_NE(item, nullptr);
    // 0x6000-0x6FFF: clear of built-in editor commands (0x1000/0x2000
    // utilities, 0x3000 panel openers), context-menu/UI-replay ids (0x4000-0x5Bxx), and
    // script items (0xA000-0xEFFF).
    EXPECT_GE(item->CommandId, 0x6000u);
    EXPECT_LE(item->CommandId, 0x6FFFu);
}

TEST(EditorMenuRegistry, TryInvokeRejectsUnknownIds)
{
    auto& registry = ed::EditorMenuRegistry::Get();
    EXPECT_FALSE(registry.TryInvoke(0x0001u));
    EXPECT_FALSE(registry.TryInvoke(0xA000u)) << "script-range ids are not native items";
}

TEST(EditorMenuRegistry, RegistrationMarksDirtyOncePerConsume)
{
    auto& registry = ed::EditorMenuRegistry::Get();
    (void)registry.ConsumeDirty(); // drain other tests' registrations

    const auto registration = registry.RegisterMenuItem({"Tools/SdkTest Dirty", 0, [] {}});
    EXPECT_TRUE(registry.ConsumeDirty());
    EXPECT_FALSE(registry.ConsumeDirty()) << "consume must clear the flag";
}

TEST(EditorMenuRegistry, RejectsInvalidDescriptors)
{
    auto& registry = ed::EditorMenuRegistry::Get();
    const size_t before = registry.Snapshot().size();

    const auto noPath = registry.RegisterMenuItem({"", 0, [] {}});
    const auto noAction = registry.RegisterMenuItem({"Tools/SdkTest NoAction", 0, nullptr});
    const auto noSeparator = registry.RegisterMenuItem({"NoMenuSeparator", 0, [] {}});

    EXPECT_EQ(registry.Snapshot().size(), before)
        << "invalid descriptors must not enter the registry";
}

TEST(EditorMenuRegistry, SnapshotOrdersByPriorityThenPath)
{
    auto& registry = ed::EditorMenuRegistry::Get();
    const auto itemB = registry.RegisterMenuItem({"Tools/SdkTest Order B", 5, [] {}});
    const auto itemA = registry.RegisterMenuItem({"Tools/SdkTest Order A", 5, [] {}});
    const auto itemC = registry.RegisterMenuItem({"Tools/SdkTest Order C", -5, [] {}});

    const auto snapshot = registry.Snapshot();
    const auto index = [&](std::string_view path) {
        const auto it = std::find_if(snapshot.begin(), snapshot.end(),
                                     [&](const ed::EditorMenuItemSnapshot& i) { return i.Path == path; });
        return static_cast<size_t>(it - snapshot.begin());
    };
    EXPECT_LT(index("Tools/SdkTest Order C"), index("Tools/SdkTest Order A"));
    EXPECT_LT(index("Tools/SdkTest Order A"), index("Tools/SdkTest Order B"));
}

TEST(EditorMenuRegistry, SnapshotKeepsTheSeparatorAboveAnItem)
{
    auto& registry = ed::EditorMenuRegistry::Get();
    const auto item = registry.RegisterMenuItem(
        {.Path = "Tools/SdkTest Separator", .Action = [] {}, .SeparatorBefore = true});
    const auto snapshot = registry.Snapshot();
    const auto* row = FindByPath(snapshot, "Tools/SdkTest Separator");
    ASSERT_NE(row, nullptr);
    EXPECT_TRUE(row->SeparatorBefore);
}

TEST(EditorMenuRegistry, ModuleStampedItemsPinTheModule)
{
    auto& registry = ed::EditorMenuRegistry::Get();

    ecs::SetActiveRegistrationModule("sdkTest.menu.module", 7);
    const auto registration = registry.RegisterMenuItem({"Tools/SdkTest Pin", 0, [] {}});
    registry.RegisterAssetMenuItem({"SdkTest Pin File", 0, {},
                                    [](std::span<const std::filesystem::path>) { return true; },
                                    [](std::span<const std::filesystem::path>, ed::UndoRedoService*)
                                    { return ed::EditorMenuItemOutcome::NoFile(); }});
    ecs::ClearActiveRegistrationModule();

    std::vector<std::string> pins;
    registry.AppendModulePins("sdkTest.menu.module", pins);
    ASSERT_EQ(pins.size(), 2u);
    EXPECT_NE(pins[0].find("Tools/SdkTest Pin"), std::string::npos);
    EXPECT_NE(pins[1].find("asset menu item 'SdkTest Pin File'"), std::string::npos) << pins[1];

    pins.clear();
    registry.AppendModulePins("sdkTest.menu.otherModule", pins);
    EXPECT_TRUE(pins.empty());
}

TEST(EditorMenuRegistry, FixedIdCommandsDispatchAndReportFailure)
{
    auto& registry = ed::EditorMenuRegistry::Get();
    constexpr uint32_t kSucceeds = 0xF0FE0001u;
    constexpr uint32_t kFails = 0xF0FE0002u;

    int calls = 0;
    registry.RegisterCommand({kSucceeds, [&](std::string*) { ++calls; return true; }});
    registry.RegisterCommand({kFails, [](std::string* outError) {
                                  if (outError)
                                      *outError = "sdkTest failure";
                                  return false;
                              }});

    std::string error;
    EXPECT_EQ(registry.InvokeCommand(kSucceeds, &error), ed::EditorCommandResult::Succeeded);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(registry.InvokeCommand(kFails, &error), ed::EditorCommandResult::Failed);
    EXPECT_EQ(error, "sdkTest failure");

    error = "untouched";
    EXPECT_EQ(registry.InvokeCommand(0xF0FE00FFu, &error), ed::EditorCommandResult::NotFound);
    EXPECT_EQ(error, "untouched") << "an unknown id must leave the caller's error alone";
    EXPECT_FALSE(registry.TryInvoke(kSucceeds)) << "fixed-id commands are not menu items";
}

TEST(EditorMenuRegistry, FixedIdCommandReRegistrationReplacesForward)
{
    auto& registry = ed::EditorMenuRegistry::Get();
    constexpr uint32_t kId = 0xF0FE0003u;

    int firstCalls = 0;
    int secondCalls = 0;
    registry.RegisterCommand({kId, [&](std::string*) { ++firstCalls; return true; }});
    registry.RegisterCommand({kId, [&](std::string*) { ++secondCalls; return true; }});

    EXPECT_EQ(registry.InvokeCommand(kId, nullptr), ed::EditorCommandResult::Succeeded);
    EXPECT_EQ(firstCalls, 0);
    EXPECT_EQ(secondCalls, 1);
}

TEST(EditorMenuRegistry, RejectsFixedIdCommandsInTheNativeMenuRange)
{
    auto& registry = ed::EditorMenuRegistry::Get();
    registry.RegisterCommand({0x6001u, [](std::string*) { return true; }});
    registry.RegisterCommand({0xF0FE0004u, nullptr});

    EXPECT_EQ(registry.InvokeCommand(0x6001u, nullptr), ed::EditorCommandResult::NotFound)
        << "the native menu range belongs to registry-assigned menu items";
    EXPECT_EQ(registry.InvokeCommand(0xF0FE0004u, nullptr), ed::EditorCommandResult::NotFound);
}

// A folder context-menu item dispatches with the folder the menu was opened on,
// keeps its command id across a same-Path re-registration, and takes ids no
// toolbar item or fixed-id command can.
TEST(EditorMenuRegistry, FolderMenuItemsDispatchTheFolderAndKeepTheirId)
{
    auto& registry = ed::EditorMenuRegistry::Get();
    // The registry outlives the test, so the actions own what they write.
    const auto received = std::make_shared<std::filesystem::path>();
    registry.RegisterDirectoryMenuItem({"SdkTest Folder Item", 0, {}, [received](const std::filesystem::path& folder) {
                                            *received = folder;
                                            return ed::EditorMenuItemOutcome::NoFile();
                                        }});
    const auto findItem = [&] {
        const auto items = registry.DirectoryMenuSnapshot();
        const auto it = std::find_if(items.begin(), items.end(), [](const ed::EditorDirectoryMenuItemSnapshot& item) {
            return item.Path == "SdkTest Folder Item";
        });
        return it == items.end() ? 0u : it->CommandId;
    };
    const uint32_t id = findItem();
    ASSERT_NE(id, 0u);
    for (const auto& toolbarItem : registry.Snapshot())
        EXPECT_NE(toolbarItem.CommandId, id);

    int reveals = 0;
    int failures = 0;
    const auto countReveal = [&reveals](const std::filesystem::path&) { ++reveals; };
    const auto countFailure = [&failures](std::string_view, const std::filesystem::path&) { ++failures; };
    EXPECT_TRUE(registry.TryInvokeDirectoryItem(id, "Assets/Props", countReveal, countFailure));
    EXPECT_EQ(*received, std::filesystem::path("Assets/Props"));
    EXPECT_EQ(reveals, 0) << "an item that creates nothing must not ask for a reveal";
    EXPECT_EQ(failures, 0) << "an item that creates no file must not report a failed create";
    EXPECT_FALSE(registry.TryInvokeDirectoryItem(id + 0x100u, "Assets/Props", countReveal, countFailure));

    const auto replaced = std::make_shared<bool>(false);
    registry.RegisterDirectoryMenuItem({"SdkTest Folder Item", 0, {}, [replaced](const std::filesystem::path&) {
                                            *replaced = true;
                                            return ed::EditorMenuItemOutcome::NoFile();
                                        }});
    EXPECT_EQ(findItem(), id);
    EXPECT_TRUE(registry.TryInvokeDirectoryItem(id, "Assets", countReveal, countFailure));
    EXPECT_TRUE(*replaced);

    std::string error;
    registry.RegisterCommand({id, [](std::string*) { return true; }});
    EXPECT_EQ(registry.InvokeCommand(id, &error), ed::EditorCommandResult::NotFound)
        << "a fixed-id command may not take a folder item's id";
}

// The folder menu's dispatch passes the file that an item returns to the reveal,
// which selects the file and starts its rename.
TEST(EditorMenuRegistry, FolderMenuItemThatCreatesAFileAsksTheRevealForIt)
{
    auto& registry = ed::EditorMenuRegistry::Get();
    registry.RegisterDirectoryMenuItem({"SdkTest Folder Create", 0, {}, [](const std::filesystem::path& folder) {
                                            return ed::EditorMenuItemOutcome::Created(folder / "NewThing.asset");
                                        }});
    const auto items = registry.DirectoryMenuSnapshot();
    const auto it = std::find_if(items.begin(), items.end(), [](const ed::EditorDirectoryMenuItemSnapshot& item) {
        return item.Path == "SdkTest Folder Create";
    });
    ASSERT_NE(it, items.end());

    std::vector<std::filesystem::path> revealed;
    EXPECT_TRUE(registry.TryInvokeDirectoryItem(
        it->CommandId, "Assets/Props", [&revealed](const std::filesystem::path& created) { revealed.push_back(created); },
        {}));
    ASSERT_EQ(revealed.size(), 1u);
    EXPECT_EQ(revealed[0], std::filesystem::path("Assets/Props") / "NewThing.asset");
    EXPECT_TRUE(registry.TryInvokeDirectoryItem(it->CommandId, "Assets/Props", {}, {}));
}

// A failed create reaches the failure report with the item's path and the folder, and asks for no reveal: both when
// the item says CreateFailed and when it passes on the empty path of a create that wrote nothing.
TEST(EditorMenuRegistry, FolderMenuItemThatWroteNoFileReportsTheFailedCreate)
{
    auto& registry = ed::EditorMenuRegistry::Get();
    registry.RegisterDirectoryMenuItem({"SdkTest/Create Fails", 0, {}, [](const std::filesystem::path&) {
                                            return ed::EditorMenuItemOutcome::CreateFailed();
                                        }});
    registry.RegisterDirectoryMenuItem({"SdkTest/Create Writes Nothing", 0, {}, [](const std::filesystem::path&) {
                                            return ed::EditorMenuItemOutcome::Created({});
                                        }});
    const auto items = registry.DirectoryMenuSnapshot();
    for (const char* path : {"SdkTest/Create Fails", "SdkTest/Create Writes Nothing"})
    {
        const auto it = std::find_if(items.begin(), items.end(), [path](const ed::EditorDirectoryMenuItemSnapshot& item) {
            return item.Path == path;
        });
        ASSERT_NE(it, items.end()) << path;

        int reveals = 0;
        std::vector<std::pair<std::string, std::filesystem::path>> failures;
        EXPECT_TRUE(registry.TryInvokeDirectoryItem(
            it->CommandId, "Assets/Props", [&reveals](const std::filesystem::path&) { ++reveals; },
            [&failures](std::string_view item, const std::filesystem::path& folder) {
                failures.emplace_back(std::string(item), folder);
            }));
        EXPECT_EQ(reveals, 0) << path;
        ASSERT_EQ(failures.size(), 1u) << path << ": a failed create reached no failure report";
        EXPECT_EQ(failures[0].first, path);
        EXPECT_EQ(failures[0].second, std::filesystem::path("Assets/Props"));
    }
}

// An asset menu item shows only for the selections its AppliesTo accepts, runs on those files with the undo service of
// the panel, reports a created file to the reveal and a failed create with the folder of the first file, and takes ids
// no folder item, toolbar item or fixed-id command can.
TEST(EditorMenuRegistry, AssetMenuItemsShowForTheFilesTheyApplyToAndRunOnThem)
{
    auto& registry = ed::EditorMenuRegistry::Get();
    const auto received = std::make_shared<std::vector<std::filesystem::path>>();
    const auto undoReceived = std::make_shared<ed::UndoRedoService*>(nullptr);
    // A stand-in the registry only forwards; nothing dereferences it.
    int undoMarker = 0;
    auto* const undo = reinterpret_cast<ed::UndoRedoService*>(&undoMarker);
    registry.RegisterAssetMenuItem(
        {"SdkTest File Pair", 0, {}, [](std::span<const std::filesystem::path> files) { return files.size() == 2; },
         [received, undoReceived](std::span<const std::filesystem::path> files, ed::UndoRedoService* undo) {
             received->assign(files.begin(), files.end());
             *undoReceived = undo;
             return files.front().stem() == "Fails" ? ed::EditorMenuItemOutcome::CreateFailed()
                                                    : ed::EditorMenuItemOutcome::Created("Assets/Props/Pair.asset");
         }});
    const std::vector<std::filesystem::path> one = {"Assets/Props/A.png"};
    const std::vector<std::filesystem::path> two = {"Assets/Props/A.png", "Assets/Props/B.png"};
    const auto findItem = [&registry](std::span<const std::filesystem::path> files) {
        const auto items = registry.AssetMenuSnapshot(files);
        const auto it = std::find_if(items.begin(), items.end(), [](const ed::EditorAssetMenuItemSnapshot& item) {
            return item.Path == "SdkTest File Pair";
        });
        return it == items.end() ? 0u : it->CommandId;
    };
    EXPECT_EQ(findItem(one), 0u) << "the item does not apply to one file";
    const uint32_t id = findItem(two);
    ASSERT_NE(id, 0u);
    for (const auto& folderItem : registry.DirectoryMenuSnapshot())
        EXPECT_NE(folderItem.CommandId, id);

    std::vector<std::filesystem::path> revealed;
    std::vector<std::filesystem::path> failedIn;
    const auto reveal = [&revealed](const std::filesystem::path& created) { revealed.push_back(created); };
    const auto fail = [&failedIn](std::string_view, const std::filesystem::path& folder) { failedIn.push_back(folder); };
    EXPECT_TRUE(registry.TryInvokeAssetItem(id, two, undo, reveal, fail));
    EXPECT_EQ(*received, two);
    EXPECT_EQ(*undoReceived, undo);
    ASSERT_EQ(revealed.size(), 1u);
    EXPECT_EQ(revealed[0], std::filesystem::path("Assets/Props/Pair.asset"));
    EXPECT_TRUE(failedIn.empty());

    const std::vector<std::filesystem::path> failing = {"Assets/Props/Fails.png", "Assets/Props/B.png"};
    EXPECT_TRUE(registry.TryInvokeAssetItem(id, failing, undo, reveal, fail));
    ASSERT_EQ(failedIn.size(), 1u);
    EXPECT_EQ(failedIn[0], std::filesystem::path("Assets/Props"));
    EXPECT_EQ(revealed.size(), 1u);
    EXPECT_FALSE(registry.TryInvokeDirectoryItem(id, "Assets/Props", {}, {}));

    registry.RegisterCommand({id, [](std::string*) { return true; }});
    EXPECT_EQ(registry.InvokeCommand(id, nullptr), ed::EditorCommandResult::NotFound)
        << "a fixed-id command may not take an asset menu item's id";
}
