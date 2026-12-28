// A drag of files from another program drives the window's drag session step by step: the drop
// target under the pointer shows its frame from the Enter on, loses it when the pointer leaves the
// target or the window, and takes the files once in the UI update after the Drop. The steps come from
// a test, not from a real system drag.

#include <gtest/gtest.h>

#include "../TestTempDir.h"
#include "Assets/SystemFileDrag.h"
#include "Editor/DragDropPayloads.h"
#include "Platform/FileDragEvent.h"
#include "Types/PathUtils.h"
#include "UI/Interaction/DragDrop/DragDropManager.h"
#include "UI/Interaction/DropTarget.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UIRgTestHarness.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>

using GameEngine::UIElement;
using GameEngine::UIManager;
using GameEngine::Editor::RouteSystemFileDrag;
using GameEngine::Platform::FileDragEvent;
using GameEngine::Platform::FileDragPhase;
using GameEngine::TestUtils::MakeUniqueTempDirectory;
using GameEngine::TestUtils::ScopedTempDir;
namespace Interaction = GameEngine::UI::Interaction;

namespace
{

// A target that takes files anywhere in its box, shows a frame while its preview allows the drop,
// and records each drop.
class FramedDropTarget final : public UIElement, public Interaction::IDropTarget
{
  public:
    bool AcceptsPayload(Interaction::PayloadTypeId typeId) const override
    {
        return typeId == Interaction::GetPayloadTypeId<GameEngine::Editor::AssetPathsDragPayload>();
    }
    bool HitTestDropTarget(float x, float y, Interaction::DropHit& out) const override
    {
        out = Interaction::DropHit{};
        return ContainsPoint(x, y);
    }
    Interaction::DropFeedback CanDrop(const Interaction::DropRequest&) const override
    {
        Interaction::DropFeedback feedback;
        feedback.Allowed = true;
        return feedback;
    }
    void PerformDrop(const Interaction::DropRequest& request) override
    {
        if (const auto* files = request.payload.TryGet<GameEngine::Editor::AssetPathsDragPayload>())
        {
            Dropped.push_back(files->paths);
            DroppedCopyOnly.push_back(files->copyOnly);
            if (DropCountOutsideTheWindow)
                ++*DropCountOutsideTheWindow;
        }
    }
    void SetDropPreview(const Interaction::DropPreviewState& state) override
    {
        FrameShown = state.Visible && state.Allowed;
    }

    bool FrameShown = false;
    std::vector<std::vector<std::filesystem::path>> Dropped;
    // A drop that is not copy-only lets the Assets panel move the user's file out of its folder.
    std::vector<bool> DroppedCopyOnly;
    // Counts drops where the count outlives the window and this target.
    int* DropCountOutsideTheWindow = nullptr;
};

// A 400x300 window whose top-left 200x100 is the target.
FramedDropTarget* MountTarget(UIManager& ui)
{
    ui.SetLayoutSizeOverride(400, 300);
    auto root = std::make_unique<UIElement>();
    root->Style()
        .Set(GameEngine::Style::Width, GameEngine::StyleLength::Px(400.0f))
        .Set(GameEngine::Style::Height, GameEngine::StyleLength::Px(300.0f));
    auto targetOwned = std::make_unique<FramedDropTarget>();
    FramedDropTarget* target = targetOwned.get();
    target->Style()
        .Set(GameEngine::Style::Width, GameEngine::StyleLength::Px(200.0f))
        .Set(GameEngine::Style::Height, GameEngine::StyleLength::Px(100.0f));
    root->AddChild(std::move(targetOwned));
    ui.SetRoot(std::move(root));
    ui.Update(0.0f, /*interactive=*/false);
    return target;
}

std::filesystem::path WriteFile(const std::filesystem::path& path)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path) << "probe";
    return path.lexically_normal();
}

FileDragEvent Step(FileDragPhase phase, float x, float y, std::vector<std::filesystem::path> paths = {})
{
    FileDragEvent event;
    event.Phase = phase;
    event.Position = {x, y};
    event.Paths = std::move(paths);
    return event;
}

class SystemFileDragTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        GameEngine::Rendering::IDevice* device = SharedHeadlessDevice();
        if (!device)
            GTEST_SKIP() << "no Vulkan device";
        m_Ui = std::make_unique<UIManager>(device);
        m_Target = MountTarget(*m_Ui);
        m_Dir = std::make_unique<ScopedTempDir>(MakeUniqueTempDirectory("ge_system_file_drag"));
        m_FileA = WriteFile(m_Dir->Path() / "rock.png");
        m_FileB = WriteFile(m_Dir->Path() / "notes.txt");
    }

    bool Route(const FileDragEvent& event) { return RouteSystemFileDrag(nullptr, *m_Ui, event); }
    Interaction::DragDropManager& DragDrop() { return *m_Ui->GetDragDropManager(); }

    std::unique_ptr<UIManager> m_Ui;
    FramedDropTarget* m_Target = nullptr;
    std::unique_ptr<ScopedTempDir> m_Dir;
    std::filesystem::path m_FileA;
    std::filesystem::path m_FileB;
};

} // namespace

TEST_F(SystemFileDragTest, TheFrameShowsFromTheEnterAndFollowsThePointerOnAndOffTheTarget)
{
    EXPECT_TRUE(Route(Step(FileDragPhase::Enter, 50.0f, 50.0f, {m_FileA})));
    EXPECT_TRUE(m_Target->FrameShown) << "the drop target showed no frame while the drag is over it";
    ASSERT_TRUE(DragDrop().IsDragging());
    EXPECT_TRUE(DragDrop().GetContext().DrivenBySystemDrag)
        << "the session is not marked as driven by the system drag, so the window's pointer router would take it";

    // An Over step only moves the pointer and answers for the target of the last update; the frame's own
    // update then resolves the new point.
    EXPECT_TRUE(Route(Step(FileDragPhase::Over, 350.0f, 250.0f)));
    EXPECT_TRUE(m_Target->FrameShown) << "the Over step ran a UI update of its own";
    m_Ui->Update(0.0f, /*interactive=*/true);
    EXPECT_FALSE(m_Target->FrameShown) << "the frame stayed after the pointer left the target";
    EXPECT_FALSE(Route(Step(FileDragPhase::Over, 360.0f, 250.0f)));

    Route(Step(FileDragPhase::Over, 60.0f, 70.0f));
    m_Ui->Update(0.0f, /*interactive=*/true);
    EXPECT_TRUE(m_Target->FrameShown);
    EXPECT_TRUE(Route(Step(FileDragPhase::Over, 61.0f, 70.0f)));
    EXPECT_TRUE(m_Target->Dropped.empty());
}

TEST_F(SystemFileDragTest, ALeaveClearsTheFrameEndsTheSessionAndDropsNothing)
{
    Route(Step(FileDragPhase::Enter, 50.0f, 50.0f, {m_FileA}));
    ASSERT_TRUE(m_Target->FrameShown);

    EXPECT_FALSE(Route(Step(FileDragPhase::Leave, 0.0f, 0.0f)));
    EXPECT_FALSE(m_Target->FrameShown) << "the frame stayed after the drag left the window";
    EXPECT_FALSE(DragDrop().IsDragging());
    EXPECT_TRUE(m_Target->Dropped.empty());
    EXPECT_FALSE(Route(Step(FileDragPhase::Over, 50.0f, 50.0f))) << "a move after the leave reached a target";
}

TEST_F(SystemFileDragTest, ADropAfterTheDragDeliversEveryFileOnce)
{
    Route(Step(FileDragPhase::Enter, 50.0f, 50.0f, {m_FileA, m_FileB}));
    Route(Step(FileDragPhase::Over, 55.0f, 52.0f));

    EXPECT_TRUE(Route(Step(FileDragPhase::Drop, 55.0f, 52.0f, {m_FileA, m_FileB})));
    EXPECT_TRUE(m_Target->Dropped.empty())
        << "the target took the files inside the drop step, while the other program waits for it to return";

    m_Ui->Update(0.0f, /*interactive=*/true);
    ASSERT_EQ(m_Target->Dropped.size(), 1u) << "the next update did not drop the files exactly once";
    EXPECT_EQ(m_Target->Dropped.front(), (std::vector<std::filesystem::path>{m_FileA, m_FileB}));
    EXPECT_TRUE(m_Target->DroppedCopyOnly.front()) << "the drop may move the user's files";
    EXPECT_FALSE(m_Target->FrameShown);
    EXPECT_FALSE(DragDrop().IsDragging());
    m_Ui->Update(0.0f, /*interactive=*/true);
    EXPECT_EQ(m_Target->Dropped.size(), 1u) << "a frame after the drop dropped the files again";
}

TEST_F(SystemFileDragTest, ALeaveBeforeTheNextUpdateDropsNothing)
{
    Route(Step(FileDragPhase::Enter, 50.0f, 50.0f, {m_FileA}));
    Route(Step(FileDragPhase::Drop, 50.0f, 50.0f, {m_FileA}));
    Route(Step(FileDragPhase::Leave, 0.0f, 0.0f));

    m_Ui->Update(0.0f, /*interactive=*/true);
    EXPECT_TRUE(m_Target->Dropped.empty()) << "a drop that the session left before the update reached the target";
    EXPECT_FALSE(DragDrop().IsDragging());
}

TEST_F(SystemFileDragTest, TheUpdateThatCommitsARequestedDropEndsTheSessionOnce)
{
    // The end callback frees the files that a platform staged for the drop.
    int ended = 0;
    Interaction::DragSessionContext context;
    context.OnDragEnded = [&ended] { ++ended; };
    DragDrop().BeginDrag(Interaction::DragPayload::Create(GameEngine::Editor::AssetPathsDragPayload{{m_FileA}}),
                         std::move(context));
    DragDrop().UpdateHover(m_Target, 50.0f, 50.0f, /*mods=*/0);
    DragDrop().RequestCommit();

    m_Ui->Update(0.0f, /*interactive=*/true);
    m_Ui->Update(0.0f, /*interactive=*/true);
    EXPECT_EQ(m_Target->Dropped.size(), 1u);
    EXPECT_EQ(ended, 1) << "the commit of a requested drop did not end its session exactly once";
}

TEST_F(SystemFileDragTest, AWindowClosedBeforeTheNextUpdateDropsNothing)
{
    int drops = 0;
    m_Target->DropCountOutsideTheWindow = &drops;
    Route(Step(FileDragPhase::Enter, 50.0f, 50.0f, {m_FileA}));
    Route(Step(FileDragPhase::Drop, 50.0f, 50.0f, {m_FileA}));

    m_Target = nullptr;
    m_Ui.reset();
    EXPECT_EQ(drops, 0) << "the window's teardown committed the drop";
}

TEST_F(SystemFileDragTest, ADropWithNoStepBeforeItDeliversTheFilesOnce)
{
    // macOS, Linux and the web report only the release.
    EXPECT_TRUE(Route(Step(FileDragPhase::Drop, 40.0f, 30.0f, {m_FileA})));
    m_Ui->Update(0.0f, /*interactive=*/true);
    ASSERT_EQ(m_Target->Dropped.size(), 1u);
    EXPECT_EQ(m_Target->Dropped.front().front(), m_FileA);
    EXPECT_TRUE(m_Target->DroppedCopyOnly.front()) << "the drop may move the user's files";
    EXPECT_FALSE(DragDrop().IsDragging());
}

TEST_F(SystemFileDragTest, ADropBesideTheTargetDeliversNothing)
{
    Route(Step(FileDragPhase::Enter, 50.0f, 50.0f, {m_FileA}));

    EXPECT_FALSE(Route(Step(FileDragPhase::Drop, 350.0f, 250.0f, {m_FileA})));
    m_Ui->Update(0.0f, /*interactive=*/true);
    EXPECT_TRUE(m_Target->Dropped.empty());
    EXPECT_FALSE(m_Target->FrameShown);
    EXPECT_FALSE(DragDrop().IsDragging());
}

TEST_F(SystemFileDragTest, AListWithNoExistingFileBeginsNoSessionAndTakesNoDrop)
{
    const std::filesystem::path missing = m_Dir->Path() / "missing.png";

    EXPECT_FALSE(Route(Step(FileDragPhase::Enter, 50.0f, 50.0f, {missing})));
    EXPECT_FALSE(DragDrop().IsDragging());
    EXPECT_FALSE(m_Target->FrameShown);
    EXPECT_FALSE(Route(Step(FileDragPhase::Drop, 50.0f, 50.0f, {missing})));
    EXPECT_TRUE(m_Target->Dropped.empty());
}

TEST_F(SystemFileDragTest, TheWindowPointerRouterTakesADragFromTheEditorButNotTheSystemDrag)
{
    // WindowDockingController latches only a session that follows the window's pointer: it commits at the
    // left button's release, which would drop the files of a system drag a second time.
    EXPECT_FALSE(DragDrop().FollowsWindowPointer()) << "no session follows the pointer before a drag";
    Route(Step(FileDragPhase::Enter, 50.0f, 50.0f, {m_FileA}));
    ASSERT_TRUE(DragDrop().IsDragging());
    EXPECT_FALSE(DragDrop().FollowsWindowPointer()) << "the router would latch the system drag";

    Route(Step(FileDragPhase::Leave, 0.0f, 0.0f));
    DragDrop().BeginDrag(Interaction::DragPayload::Create(GameEngine::Editor::AssetPathsDragPayload{{m_FileA}}));
    EXPECT_TRUE(DragDrop().FollowsWindowPointer()) << "the router would not latch a drag from the editor";
}

TEST_F(SystemFileDragTest, AMoveOrALeaveOfTheSystemDragLeavesADragFromTheEditorAlone)
{
    DragDrop().BeginDrag(Interaction::DragPayload::Create(GameEngine::Editor::AssetPathsDragPayload{{m_FileA}}));

    EXPECT_FALSE(Route(Step(FileDragPhase::Over, 50.0f, 50.0f)));
    Route(Step(FileDragPhase::Leave, 0.0f, 0.0f));
    EXPECT_TRUE(DragDrop().IsDragging()) << "a step of the system drag ended a drag that the editor began";
    EXPECT_FALSE(DragDrop().GetContext().DrivenBySystemDrag);
}

// A file from another program named with a CJK letter and four Hebrew letters, in a folder of four Hebrew letters,
// which no single-byte Windows code page holds together: the drag begins and the drop delivers the file. Through the
// code page, the drag's label throws.
TEST_F(SystemFileDragTest, AFileNamedOutsideTheCodePageIsDropped)
{
    const std::filesystem::path file =
        WriteFile(m_Dir->Path() / GameEngine::PathFromUtf8("\xD7\x90\xD7\x91\xD7\x92\xD7\x93") /
                  GameEngine::PathFromUtf8("\xE4\xB8\xAD\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D.png"));
    Route(Step(FileDragPhase::Enter, 50.0f, 50.0f, {file}));
    Route(Step(FileDragPhase::Over, 55.0f, 52.0f));

    EXPECT_TRUE(Route(Step(FileDragPhase::Drop, 55.0f, 52.0f, {file})));
    m_Ui->Update(0.0f, /*interactive=*/true);
    ASSERT_EQ(m_Target->Dropped.size(), 1u);
    EXPECT_EQ(m_Target->Dropped.front(), std::vector<std::filesystem::path>{file});
}
