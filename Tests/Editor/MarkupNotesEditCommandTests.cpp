// A notes edit made in the inspector (Markups/MarkupNotesEditCommand.h) is one undo step:
// undo restores the notes and the component, and the tags the edit added to the
// vocabulary; redo applies them again.

#include "Markups/MarkupNotesEditCommand.h"

#include "Components/Markup/Markup.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "EditorChangeNotifications.h"
#include "MarkupECS/MarkupService.h"
#include "Scene/SceneDocumentManager.h"
#include "UndoRedo/History/HistoryComponentTargets.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

using namespace GameEngine;
using Components::Markup;
using Components::MarkupAuthor;
using MarkupECS::MarkupService;

namespace
{

class MarkupNotesEditCommandTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_OwnsMarkups = !MarkupService::IsInitialized();
        if (m_OwnsMarkups)
            MarkupService::Initialize();
    }

    void TearDown() override
    {
        if (m_OwnsMarkups)
            MarkupService::Shutdown();
    }

  private:
    bool m_OwnsMarkups = false;
};

} // namespace

TEST_F(MarkupNotesEditCommandTest, ACommentAndAStatusChangeUndoAndRedoAsOneStepEach)
{
    ECS::World world;
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
    const ECS::EntityHandle lake = world.CreateEntity();
    world.AddComponentImmediate(lake, Markup{});
    MarkupService& service = MarkupService::Get();
    ASSERT_TRUE(service.BeginMarkup(world, lake, MarkupAuthor::User, 10));

    ASSERT_TRUE(Editor::CommitMarkupNotesEdit(world, lake, &undo, &notifications, "Add Mark-up Comment", [&]() {
        return service.AddComment(world, lake, MarkupAuthor::User, 20, "Keep the shore");
    }, {}));
    ASSERT_TRUE(Editor::CommitMarkupNotesEdit(world, lake, &undo, &notifications, "Set Mark-up Status", [&]() {
        return service.SetStatus(world, lake, Components::kMarkupStatusComplete, MarkupAuthor::User, 30);
    }, {}));
    EXPECT_EQ(service.FindNotes(world, lake)->Entries.size(), 3u);
    EXPECT_EQ(world.GetComponent<Markup>(lake)->Status, Components::kMarkupStatusComplete);

    undo.Undo();
    EXPECT_EQ(service.FindNotes(world, lake)->Entries.size(), 2u);
    EXPECT_EQ(world.GetComponent<Markup>(lake)->Status, Components::kMarkupStatusRequested);
    undo.Undo();
    EXPECT_EQ(service.FindNotes(world, lake)->Entries.size(), 1u);
    undo.Redo();
    ASSERT_EQ(service.FindNotes(world, lake)->Entries.size(), 2u);
    EXPECT_EQ(service.FindNotes(world, lake)->Entries.back().Text, "Keep the shore");

    // A refused edit records no step.
    EXPECT_FALSE(Editor::CommitMarkupNotesEdit(world, lake, &undo, &notifications, "Set Mark-up Status", [&]() {
        return service.SetStatus(world, lake, MarkupService::kInvalidTag, MarkupAuthor::User, 40);
    }, {}));
    undo.Undo();
    EXPECT_EQ(service.FindNotes(world, lake)->Entries.size(), 1u);
}

// The edit announces its Markup commit inside its own step, so a record the commit writes joins that step.
TEST_F(MarkupNotesEditCommandTest, TheCommitIsAnnouncedInsideTheEditStep)
{
    ECS::World world;
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
    const ECS::EntityHandle lake = world.CreateEntity();
    world.AddComponentImmediate(lake, Markup{});
    ASSERT_TRUE(MarkupService::Get().BeginMarkup(world, lake, MarkupAuthor::User, 10));
    bool announcedInStep = false;
    (void)notifications.SubscribeComponentChanged([&undo, &announcedInStep](const auto&) {
        announcedInStep = undo.HasOpenCompound();
    });

    ASSERT_TRUE(Editor::CommitMarkupNotesEdit(world, lake, &undo, &notifications, "Add Mark-up Comment", [&]() {
        return MarkupService::Get().AddComment(world, lake, MarkupAuthor::User, 20, "Keep the shore");
    }, {}));
    EXPECT_TRUE(announcedInStep);
    EXPECT_EQ(undo.GetUndoCount(), 1u);
}

// A new tag name the edit added leaves the vocabulary on undo and returns on redo, and the
// vocabulary is saved each time.
TEST_F(MarkupNotesEditCommandTest, ATagNameTheEditAddedLeavesTheVocabularyOnUndo)
{
    ECS::World world;
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
    const ECS::EntityHandle lake = world.CreateEntity();
    world.AddComponentImmediate(lake, Markup{});
    MarkupService& service = MarkupService::Get();
    ASSERT_TRUE(service.BeginMarkup(world, lake, MarkupAuthor::User, 10));
    const uint32 vocabulary = service.GetTagCount();
    int saves = 0;

    ASSERT_TRUE(Editor::CommitMarkupNotesEdit(world, lake, &undo, &notifications, "Set Mark-up Tags", [&]() {
        constexpr float32 kColor[4] = {0.6f, 0.6f, 0.6f, 1.0f};
        const uint32 tags[] = {service.AddTag("Brigde", {}, kColor)};
        return service.SetTags(world, lake, tags, MarkupAuthor::User, 20);
    }, [&saves]() { ++saves; }));
    EXPECT_EQ(service.GetTagCount(), vocabulary + 1);
    EXPECT_EQ(saves, 1);

    undo.Undo();
    EXPECT_EQ(service.GetTagCount(), vocabulary);
    EXPECT_EQ(service.FindTag("Brigde"), MarkupService::kInvalidTag);
    EXPECT_TRUE(service.FindNotes(world, lake)->Tags.empty());
    EXPECT_EQ(saves, 2);

    undo.Redo();
    ASSERT_NE(service.FindTag("Brigde"), MarkupService::kInvalidTag);
    EXPECT_EQ(service.FindNotes(world, lake)->Tags, std::vector<uint32>{service.FindTag("Brigde")});
    EXPECT_EQ(saves, 3);
}

TEST_F(MarkupNotesEditCommandTest, TheRecordedCommentOwnsItsSceneRevision)
{
    ECS::World world;
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
    Editor::SceneDocumentManager document;
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Markup{});
    auto& service = MarkupService::Get();
    ASSERT_TRUE(service.BeginMarkup(world, entity, MarkupAuthor::User, 10));
    document.SetWorld(&world);
    document.SetUndoRedoService(&undo);
    document.SetChangeNotifications(&notifications);
    document.MarkClean();

    ASSERT_TRUE(Editor::CommitMarkupNotesEdit(world, entity, &undo, &notifications, "Add Mark-up Comment",
        [&]() { return service.AddComment(world, entity, MarkupAuthor::User, 20, "Keep the shore"); }, {}));
    EXPECT_TRUE(document.IsDirty());
    undo.Undo();
    EXPECT_FALSE(document.IsDirty());
    undo.Redo();
    document.MarkClean();
    undo.Undo();
    EXPECT_TRUE(document.IsDirty());
    undo.Redo();
    EXPECT_FALSE(document.IsDirty());
    EXPECT_EQ(service.FindNotes(world, entity)->Entries.back().Text, "Keep the shore");
}

TEST_F(MarkupNotesEditCommandTest, AStatusEditSettlesAnOpenComponentPreviewBeforeWriting)
{
    ECS::World world;
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Markup{});
    auto& service = MarkupService::Get();
    ASSERT_TRUE(service.BeginMarkup(world, entity, MarkupAuthor::User, 10));
    auto target = Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
        &world, {entity}, ECS::GetComponentTypeId<Markup>(), &notifications);
    auto preview = undo.BeginInteractiveEdit("Edit Mark-up Color", std::move(target));
    preview.Preview([&world, entity]() { world.GetComponentForWrite<Markup>(entity)->Color[0] = 0.25f; });
    ASSERT_TRUE(Editor::CommitMarkupNotesEdit(world, entity, &undo, &notifications, "Set Mark-up Status",
        [&service, &world, entity]() {
            return service.SetStatus(world, entity, Components::kMarkupStatusComplete, MarkupAuthor::User, 20);
        }, {}));
    undo.Undo();
    undo.Undo();
    undo.Redo();
    EXPECT_FLOAT_EQ(world.GetComponent<Markup>(entity)->Color[0], 0.25f);
    EXPECT_EQ(world.GetComponent<Markup>(entity)->Status, Components::kMarkupStatusRequested);
    undo.Redo();
    EXPECT_EQ(world.GetComponent<Markup>(entity)->Status, Components::kMarkupStatusComplete);
}
