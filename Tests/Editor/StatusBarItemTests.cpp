// The status bar's registered items and the first of them, "Preparing N textures": an item
// shows its owner's text in its own label, in registration order, only while the text is
// non-empty, and the bar polls the texts a few times a second rather than every frame.

#include "Assets/TexturePreparingStatusItem.h"
#include "Editor/Registries/StatusBarItemRegistry.h"
#include "Editor/Vcs/VcsRemoteOperationRunner.h"
#include "Editor/Vcs/VcsRemoteOperationStatusItem.h"

#include "Input/KeyCodes.h"
#include "JobSystem/JobCounter.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

using GameEngine::Label;
using GameEngine::UIElement;
using GameEngine::Editor::MakeTexturePreparingStatusItem;
using GameEngine::Editor::StatusBarItem;
using GameEngine::Editor::StatusBarItemDisplay;
using GameEngine::Editor::StatusBarItemRegistry;
using GameEngine::Editor::TexturePreparingCounts;
using GameEngine::Editor::TexturePreparingStatusDisplay;

namespace
{

// The layout's bottom bar as far as the registry reads it: a root holding the item container.
std::unique_ptr<UIElement> MakeBar()
{
    auto root = std::make_unique<UIElement>();
    auto container = std::make_unique<UIElement>();
    container->SetId("StatusBarItems");
    root->AddChild(std::move(container));
    return root;
}

Label* ItemLabel(UIElement& root, const std::string& itemId)
{
    return dynamic_cast<Label*>(root.FindById(GameEngine::HashStringId("StatusBarItem." + itemId)));
}

bool Shows(const Label* label)
{
    return label && !label->HasClass("hidden") && !label->GetText().empty();
}

// An item that shows `text` and `tooltip` as they read at each poll and counts its polls; with
// `freshStrings` it hands the same text over in new string objects.
StatusBarItem HeldTextItem(std::string id, const std::string& text, const std::string& tooltip, int& polls,
                           bool freshStrings = false)
{
    return {std::move(id), [&text, &tooltip, &polls, freshStrings](StatusBarItemDisplay& display) {
                ++polls;
                if (freshStrings)
                {
                    display.Text = std::string(text.c_str());
                    display.Tooltip = std::string(tooltip.c_str());
                    return;
                }
                display.Text = text;
                display.Tooltip = tooltip;
            }};
}

// Each longer than any inline string, so that a copy of one asks the heap for memory.
constexpr const char* kLongItemId = "BackgroundImportOfTheSharedAssetLibrary";
const std::string kLongText = "Importing 1204 of 2310 assets from the shared library";
const std::string kLongTooltip = "The import runs in the background; the item clears once every asset is in";

void SendEnter(UIElement& element)
{
    GameEngine::UIEvent event{};
    event.Id = GameEngine::kEventKeyDown;
    event.Key = GameEngine::Input::kKeyCode_Enter;
    event.Target = &element;
    event.CurrentTarget = &element;
    element.DispatchEvent(event);
}

} // namespace

TEST(TexturePreparingStatus, ReadsTheLargerCountAndNothingWhenBothAreZero)
{
    EXPECT_EQ(TexturePreparingStatusDisplay({0, 0}).Text, "");
    EXPECT_EQ(TexturePreparingStatusDisplay({1, 0}).Text, "Preparing 1 texture");
    EXPECT_EQ(TexturePreparingStatusDisplay({0, 1}).Text, "Preparing 1 texture");
    EXPECT_EQ(TexturePreparingStatusDisplay({12, 67}).Text, "Preparing 67 textures");
    EXPECT_EQ(TexturePreparingStatusDisplay({9, 0}).Text, "Preparing 9 textures")
        << "a cook no material waits on yet still counts";
}

TEST(TexturePreparingStatus, TheTooltipSaysTheItemClearsWhenDone)
{
    EXPECT_EQ(TexturePreparingStatusDisplay({0, 0}).Tooltip, "");
    EXPECT_EQ(TexturePreparingStatusDisplay({0, 1}).Tooltip, "1 texture still preparing; clears when done");
    EXPECT_EQ(TexturePreparingStatusDisplay({12, 67}).Tooltip, "67 textures still preparing; clears when done");
}

TEST(TexturePreparingStatus, TheBarLabelFollowsTheCountsAtThePollInterval)
{
    TexturePreparingCounts counts{};
    StatusBarItemRegistry registry;
    registry.Register(MakeTexturePreparingStatusItem([&counts]() { return counts; }));
    auto bar = MakeBar();
    using std::chrono::milliseconds;

    registry.Update(milliseconds(0), bar.get());
    Label* label = ItemLabel(*bar, "TexturesPreparing");
    ASSERT_NE(label, nullptr) << "the first update creates the item's label";
    EXPECT_FALSE(Shows(label)) << "nothing is preparing";

    counts = {12, 67};
    registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
    EXPECT_TRUE(Shows(label));
    EXPECT_EQ(label->GetText(), "Preparing 67 textures");
    EXPECT_EQ(label->GetTooltip(), "67 textures still preparing; clears when done");

    counts = {0, 1};
    registry.Update(milliseconds(100), bar.get());
    EXPECT_EQ(label->GetText(), "Preparing 67 textures") << "polled before the interval passed";
    registry.Update(StatusBarItemRegistry::kPollInterval - milliseconds(100), bar.get());
    EXPECT_EQ(label->GetText(), "Preparing 1 texture");

    counts = {0, 0};
    registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
    EXPECT_FALSE(Shows(label)) << "the item clears once no texture cooks and no material waits";
}

// While textures prepare, most polls find the same counts.
TEST(TexturePreparingStatus, APollAtUnchangedCountsAsksForNoMemory)
{
    TexturePreparingCounts counts{12, 67};
    StatusBarItemRegistry registry;
    registry.Register(MakeTexturePreparingStatusItem([&counts]() { return counts; }));
    auto bar = MakeBar();
    registry.Update(std::chrono::milliseconds(0), bar.get());

    std::uint64_t requests = 0;
    {
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
        requests = scope.Count();
    }
    ASSERT_NE(ItemLabel(*bar, "TexturesPreparing"), nullptr);
    EXPECT_EQ(ItemLabel(*bar, "TexturesPreparing")->GetTooltip(), "67 textures still preparing; clears when done");
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u) << "the second poll at the same counts";
}

TEST(StatusBarItemRegistry, ItemsShowInRegistrationOrderOnlyWhileTheyHaveText)
{
    std::string first = "first";
    std::string second;
    StatusBarItemRegistry registry;
    registry.Register({"First", [&first](StatusBarItemDisplay& display) { display.Text = first; }});
    registry.Register({"Second", [&second](StatusBarItemDisplay& display) { display.Text = second; }});
    auto bar = MakeBar();

    registry.Update(std::chrono::milliseconds(0), bar.get());
    const auto& labels = bar->FindById(GameEngine::HashStringId("StatusBarItems"))->GetChildren();
    ASSERT_EQ(labels.size(), 2u);
    EXPECT_EQ(labels[0].get(), ItemLabel(*bar, "First"));
    EXPECT_EQ(labels[1].get(), ItemLabel(*bar, "Second"));
    EXPECT_TRUE(Shows(ItemLabel(*bar, "First")));
    EXPECT_FALSE(Shows(ItemLabel(*bar, "Second")));

    first.clear();
    second = "second";
    registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
    EXPECT_FALSE(Shows(ItemLabel(*bar, "First")));
    EXPECT_TRUE(Shows(ItemLabel(*bar, "Second")));
    EXPECT_EQ(labels.size(), 2u) << "a poll reuses the labels it created";

    // A layout rebuild replaces the container; the next poll fills the new one.
    auto rebuilt = MakeBar();
    registry.Update(StatusBarItemRegistry::kPollInterval, rebuilt.get());
    EXPECT_TRUE(Shows(ItemLabel(*rebuilt, "Second")));
}

// The display is kept from poll to poll, so an item clears a field it no longer shows.
TEST(StatusBarItemRegistry, AFieldTheItemLeavesAloneShowsWhatItWroteBefore)
{
    bool writesTooltip = true;
    StatusBarItemRegistry registry;
    registry.Register({"Item", [&writesTooltip](StatusBarItemDisplay& display) {
                           display.Text = "text";
                           if (writesTooltip)
                               display.Tooltip = "tooltip";
                       }});
    auto bar = MakeBar();
    registry.Update(std::chrono::milliseconds(0), bar.get());

    writesTooltip = false;
    registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
    ASSERT_NE(ItemLabel(*bar, "Item"), nullptr);
    EXPECT_EQ(ItemLabel(*bar, "Item")->GetTooltip(), "tooltip");
}

// The bar polls four times a second for the whole session, and most polls find nothing changed.
TEST(StatusBarItemRegistry, APollInWhichNothingChangedAsksForNoMemory)
{
    int polls = 0;
    StatusBarItemRegistry registry;
    registry.Register(HeldTextItem(kLongItemId, kLongText, kLongTooltip, polls));
    auto bar = MakeBar();
    registry.Update(std::chrono::milliseconds(0), bar.get());

    std::uint64_t requests = 0;
    {
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
        requests = scope.Count();
    }
    EXPECT_EQ(polls, 2) << "both updates polled the item";
    EXPECT_EQ(ItemLabel(*bar, kLongItemId)->GetText(), kLongText);
    EXPECT_EQ(ItemLabel(*bar, kLongItemId)->GetTooltip(), kLongTooltip);
    // The registry lives in EditorSDK, which carries the allocation hook where Engine does.
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u) << "the second poll of an unchanged item";
}

TEST(StatusBarItemRegistry, ATextOrTooltipThatChangesShowsAtTheNextPoll)
{
    int polls = 0;
    std::string text = kLongText;
    std::string tooltip = kLongTooltip;
    StatusBarItemRegistry registry;
    registry.Register(HeldTextItem(kLongItemId, text, tooltip, polls));
    auto bar = MakeBar();
    registry.Update(std::chrono::milliseconds(0), bar.get());
    Label* const label = ItemLabel(*bar, kLongItemId);
    ASSERT_NE(label, nullptr);

    text[10] = '9'; // the same length, one character apart
    registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
    EXPECT_EQ(label->GetText(), text);

    tooltip.back() = '!';
    registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
    EXPECT_EQ(label->GetText(), text);
    EXPECT_EQ(label->GetTooltip(), tooltip) << "a tooltip that changes alone";

    text = "Done";
    tooltip.clear();
    registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
    EXPECT_EQ(label->GetText(), "Done");
    EXPECT_EQ(label->GetTooltip(), "");
}

TEST(StatusBarItemRegistry, TheSameTextInNewStringObjectsLeavesTheLabelAlone)
{
    int polls = 0;
    std::string text = kLongText;
    StatusBarItemRegistry registry;
    registry.Register(HeldTextItem(kLongItemId, text, kLongTooltip, polls, /*freshStrings=*/true));
    auto bar = MakeBar();
    registry.Update(std::chrono::milliseconds(0), bar.get());
    Label* const label = ItemLabel(*bar, kLongItemId);
    ASSERT_NE(label, nullptr);

    label->ClearDirty(~0u);
    registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
    EXPECT_EQ(polls, 2);
    EXPECT_FALSE(label->IsDirty(~0u)) << "equal text and tooltip are unchanged";

    text[10] = '9';
    registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
    EXPECT_TRUE(label->IsDirty(~0u)) << "control: a changed text marks the label";
}

TEST(StatusBarItemRegistry, AnItemAddedOrALayoutRebuiltShowsAtTheNextPoll)
{
    int firstPolls = 0;
    int laterPolls = 0;
    StatusBarItemRegistry registry;
    registry.Register(HeldTextItem("First", kLongText, kLongTooltip, firstPolls));
    auto bar = MakeBar();
    registry.Update(std::chrono::milliseconds(0), bar.get());

    registry.Register(HeldTextItem(kLongItemId, kLongText, kLongTooltip, laterPolls));
    registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
    EXPECT_TRUE(Shows(ItemLabel(*bar, kLongItemId)));
    EXPECT_EQ(ItemLabel(*bar, kLongItemId)->GetTooltip(), kLongTooltip);

    // Nothing changed, but the rebuilt layout's labels are new and empty.
    auto rebuilt = MakeBar();
    registry.Update(StatusBarItemRegistry::kPollInterval, rebuilt.get());
    for (const char* id : {"First", kLongItemId})
    {
        EXPECT_TRUE(Shows(ItemLabel(*rebuilt, id))) << id;
        EXPECT_EQ(ItemLabel(*rebuilt, id)->GetTooltip(), kLongTooltip) << id;
    }
}

// Two items under one id would share one label and one item's text would never show, so a
// second registration of an id asserts.
#if !defined(NDEBUG)
TEST(StatusBarItemRegistryDeathTest, ASecondItemUnderOneIdAsserts)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_DEATH(
        {
            StatusBarItemRegistry registry;
            registry.Register({"Same", [](StatusBarItemDisplay& display) { display.Text = "first"; }});
            registry.Register({"Same", [](StatusBarItemDisplay& display) { display.Text = "second"; }});
        },
        "registered once");
}
#endif

TEST(StatusBarItemRegistry, ClickableItemActivatesAndReattachesAfterLayoutRebuild)
{
    int clicks = 0;
    StatusBarItemRegistry registry;
    registry.Register({"ActionItem",
                       [](StatusBarItemDisplay& display) {
                           display.Text = "Git: Pushing... (Cancel)";
                           display.Tooltip = "Click to cancel Git Push.";
                       },
                       [&clicks]() { ++clicks; }});

    auto bar = MakeBar();
    registry.Update(std::chrono::milliseconds(0), bar.get());
    Label* const label = ItemLabel(*bar, "ActionItem");
    ASSERT_NE(label, nullptr);
    EXPECT_TRUE(label->HasClass("bottom-toolbar-status-item-action"));
    SendEnter(*label);
    EXPECT_EQ(clicks, 1);

    auto rebuilt = MakeBar();
    registry.Update(StatusBarItemRegistry::kPollInterval, rebuilt.get());
    Label* const rebuiltLabel = ItemLabel(*rebuilt, "ActionItem");
    ASSERT_NE(rebuiltLabel, nullptr);
    EXPECT_TRUE(rebuiltLabel->HasClass("bottom-toolbar-status-item-action"));
    SendEnter(*rebuiltLabel);
    EXPECT_EQ(clicks, 2);
}

TEST(VcsRemoteOperationStatus, ShowsProgressCancelsOnClickAndAllocatesNothingWhenUnchanged)
{
    using GameEngine::Editor::MakeVcsRemoteOperationStatusItem;
    using GameEngine::Editor::VcsRemoteOperationRequest;
    using GameEngine::Editor::VcsRemoteOperationRunner;

    JobSystem::WorkStealingThreadPool pool{2};
    VcsRemoteOperationRunner runner{pool};
    StatusBarItemRegistry registry;
    registry.Register(MakeVcsRemoteOperationStatusItem([&runner]() { return &runner; }));
    auto bar = MakeBar();

    registry.Update(std::chrono::milliseconds(0), bar.get());
    Label* const label = ItemLabel(*bar, "VcsRemoteOperation");
    ASSERT_NE(label, nullptr);
    EXPECT_FALSE(Shows(label));

    JobSystem::JobCounter started;
    started.Add(1);
    JobSystem::JobCounter release;
    release.Add(1);

    VcsRemoteOperationRequest request;
    request.ProviderName = "Git";
    request.ActionLabel = "Push";
    request.ProgressLabel = "Pushing";
    request.Execute = [&started, &release, &pool](const std::atomic<bool>& cancelFlag) {
        started.Decrement();
        pool.Wait(release);
        GameEngine::VCSOperationResult result;
        result.Outcome = cancelFlag.load(std::memory_order_acquire) ? GameEngine::VCSOperationOutcome::Canceled
                                                                    : GameEngine::VCSOperationOutcome::Succeeded;
        return result;
    };
    ASSERT_TRUE(runner.TryStart(std::move(request)));
    pool.Wait(started);

    registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
    EXPECT_TRUE(Shows(label));
    EXPECT_EQ(label->GetText(), "Git: Pushing... (Cancel)");
    EXPECT_EQ(label->GetTooltip(), "Click to cancel Git Push.");

    // A repeat poll while the status revision is unchanged must ask for zero heap memory.
    std::uint64_t requests = 0;
    {
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
        requests = scope.Count();
    }
    if (GameEngine::Memory::Testing::kEngineAllocationsCounted)
        EXPECT_EQ(requests, 0u);

    SendEnter(*label);

    registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
    EXPECT_TRUE(Shows(label));
    EXPECT_EQ(label->GetText(), "Git: Canceling Push...");

    release.Decrement();
    runner.CancelAndWait();

    registry.Update(StatusBarItemRegistry::kPollInterval, bar.get());
    EXPECT_FALSE(Shows(label));
}
