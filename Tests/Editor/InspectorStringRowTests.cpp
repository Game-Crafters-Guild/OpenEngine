// The default inspector's string row (the Animated Sprite 2D's Animation Name): Escape after typing cancels
// the edit on one entity and on a selection whose names differ, and Enter writes the typed name to each
// selected entity as one undo step. Built in process over a live World, as in InspectorDoubleRowTests.

#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Inspectors/DefaultComponentInspector.h"

#include "Components/Animation/AnimatedSprite2D.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Input/KeyCodes.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <initializer_list>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr char kRowLabel[] = "Animation Name";
constexpr char kMixedDash[] = "\xE2\x80\x94";  // U+2014 em dash

using EditorTesting::FindFirst;

// The field of the inspector row whose label reads `labelText`.
template <class T>
T* RowField(UIElement& element, const std::string& labelText)
{
    for (const auto& child : element.GetChildren())
    {
        if (child->HasClass("inspector-row"))
        {
            for (const auto& cell : child->GetChildren())
            {
                auto* label = dynamic_cast<Label*>(cell.get());
                if (!label)
                    label = FindFirst<Label>(*cell);
                if (label && label->GetText() == labelText)
                    return FindFirst<T>(*child);
            }
        }
        if (T* found = RowField<T>(*child, labelText))
            return found;
    }
    return nullptr;
}

void TypeText(TextField& field, const std::string& text)
{
    for (const char letter : text)
        field.OnChar(static_cast<unsigned int>(letter));
}

class InspectorStringRowTest : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    // Renders the section over one entity per name; the first entity is the primary one.
    void Render(std::initializer_list<const char*> names)
    {
        for (const char* name : names)
        {
            Components::AnimatedSprite2D sprite{};
            sprite.SetAnimationName(name);
            entities.push_back(world.Create(sprite).GetHandle());
        }
        InspectorContext context;
        context.Parent = &parent;
        context.World = &world;
        context.Entity = entities.front();
        context.Entities = entities;
        context.Undo = &undo;
        ASSERT_TRUE(RenderDefaultComponentInspector(context, ECS::GetComponentTypeId<Components::AnimatedSprite2D>()));
        field = RowField<TextField>(parent, kRowLabel);
        ASSERT_NE(field, nullptr);
    }

    std::string StoredName(size_t index)
    {
        return std::string(world.GetComponent<Components::AnimatedSprite2D>(entities[index])->AnimationName());
    }

    ECS::World world{nullptr};
    Editor::UndoRedoService undo;
    UIElement parent{"div"};
    std::vector<ECS::EntityHandle> entities;
    TextField* field = nullptr;
};

} // namespace

TEST_F(InspectorStringRowTest, EscapeAfterTypingKeepsTheName)
{
    ASSERT_NO_FATAL_FAILURE(Render({"Idle"}));
    field->OnFocusChanged(true);
    field->OnKey(Input::kKeyCode_End, 0, nullptr);
    TypeText(*field, " run");

    field->OnKey(Input::kKeyCode_Escape, 0, nullptr);
    field->OnFocusChanged(false);

    EXPECT_EQ(StoredName(0), "Idle");
    EXPECT_EQ(field->GetValue(), "Idle");
    EXPECT_EQ(undo.GetUndoCount(), 0u);
}

TEST_F(InspectorStringRowTest, EscapeAfterTypingOverDifferentNamesKeepsEachName)
{
    ASSERT_NO_FATAL_FAILURE(Render({"Idle", "Walk"}));
    ASSERT_TRUE(field->IsMixed());
    field->OnFocusChanged(true);
    TypeText(*field, "Run");

    field->OnKey(Input::kKeyCode_Escape, 0, nullptr);
    field->OnFocusChanged(false);

    EXPECT_EQ(StoredName(0), "Idle");
    EXPECT_EQ(StoredName(1), "Walk");
    EXPECT_TRUE(field->IsMixed());
    EXPECT_EQ(FindFirst<TextInput>(*field)->GetValue(), kMixedDash);
    EXPECT_EQ(undo.GetUndoCount(), 0u);
}

TEST_F(InspectorStringRowTest, EnterWritesTheTypedNameToEachSelectedEntityAsOneStep)
{
    ASSERT_NO_FATAL_FAILURE(Render({"Idle", "Walk"}));
    field->OnFocusChanged(true);
    field->SelectAll();
    TypeText(*field, "Run");

    field->OnKey(Input::kKeyCode_Enter, 0, nullptr);

    EXPECT_EQ(StoredName(0), "Run");
    EXPECT_EQ(StoredName(1), "Run");
    EXPECT_FALSE(field->IsMixed());
    EXPECT_EQ(undo.GetUndoCount(), 1u);
}
