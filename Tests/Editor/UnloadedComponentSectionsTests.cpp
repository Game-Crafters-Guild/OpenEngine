// The Inspector shows the kept values of a component that no loaded code registers. An edit of one goes into the next
// save, so it marks the scene as changed; a visit of the field with no edit does not.
#include <gtest/gtest.h>

#include "ECS/ECSTemplates.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "EditorContext.h"
#include "Input/KeyCodes.h"
#include "Inspectors/UnloadedComponentSections.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"

#include <string>
#include <vector>

namespace
{
using namespace GameEngine;

void CollectTextFields(UIElement& root, std::vector<TextField*>& out)
{
    for (const auto& child : root.GetChildren())
    {
        if (auto* field = dynamic_cast<TextField*>(child.get()))
            out.push_back(field);
        else
            CollectTextFields(*child, out);
    }
}

class UnloadedComponentSectionsTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Entity = m_World.CreateEntity();
        ECS::PreservedComponent walker;
        walker.Name = "Walker";
        walker.Props = {{"Speed", "4"}, {"Steps", "12"}};
        m_World.GetUnresolvedComponents().Map()[m_Entity] = {walker};
        m_Context.OnSceneDirty = [this] { ++m_SceneChanges; };
        ASSERT_EQ(Editor::AddUnloadedComponentSections(m_Root, m_World, m_Entity, &m_Context), 1);
        CollectTextFields(m_Root, m_Fields);
        ASSERT_EQ(m_Fields.size(), 2u);
        ASSERT_EQ(m_Fields[0]->GetValue(), "4");
    }

    // The user goes into the field of `Speed`, types `typed` after its text, presses `lastKey` if it is one, and
    // leaves.
    void EditSpeed(const std::string& typed, int lastKey = 0)
    {
        TextField& field = *m_Fields[0];
        field.OnFocusChanged(true);
        field.OnKey(Input::kKeyCode_End, 0, nullptr);
        for (const char character : typed)
            field.OnChar(static_cast<unsigned int>(character));
        if (lastKey != 0)
            field.OnKey(lastKey, 0, nullptr);
        field.OnFocusChanged(false);
    }

    const std::string& KeptSpeed() { return m_World.GetUnresolvedComponents().Map()[m_Entity][0].Props[0].second; }

    ECS::World m_World;
    ECS::EntityHandle m_Entity;
    EditorContext m_Context;
    UIElement m_Root;
    std::vector<TextField*> m_Fields;
    int m_SceneChanges = 0;
};

} // namespace

TEST_F(UnloadedComponentSectionsTests, AnEditOfAKeptValueMarksTheSceneAsChanged)
{
    EditSpeed("5");
    EXPECT_EQ(KeptSpeed(), "45");
    EXPECT_EQ(m_SceneChanges, 1);
}

TEST_F(UnloadedComponentSectionsTests, AnEditOfAKeptValueThatEscapeTakesBackLeavesTheSceneAsItWas)
{
    EditSpeed("5", Input::kKeyCode_Escape);
    EXPECT_EQ(KeptSpeed(), "4");
    EXPECT_EQ(m_SceneChanges, 0);
}
