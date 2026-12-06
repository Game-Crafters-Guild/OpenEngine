#include <gtest/gtest.h>

#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "InspectorRegistry.h"
#include "Inspectors/Physics/PhysicsBodyInspector.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIElement.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <cstddef>
#include <memory>
#include <string_view>

using namespace GameEngine;

namespace
{

using EditorTesting::FindFirst;
using EditorTesting::FindLabel;

// The toggle in the inspector row whose label reads `text`. The label sits in a cell of the row.
Toggle* FindRowToggle(UIElement& root, std::string_view text)
{
    Label* label = FindLabel(root, text);
    UIElement* cell = label ? label->GetParent() : nullptr;
    UIElement* row = cell ? cell->GetParent() : nullptr;
    return row ? FindFirst<Toggle>(*row) : nullptr;
}

// The Inspector destroys a section when it rebuilds (an undo, a selection change). The steps the
// section recorded stay on the undo stack and must still apply to the entity.
TEST(PhysicsBodyInspectorUndoTests, UndoAndRedoApplyAfterTheSectionThatRecordedTheStepIsDestroyed)
{
    ECS::World world;
    Editor::UndoRedoService undo;
    Editor::EditorChangeNotifications notifications;
    Components::PhysicsBody body{};
    body.allowSleep = true;
    const ECS::EntityHandle entity = world.Create(body).GetHandle();

    RegisterPhysicsBodyInspector();
    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::PhysicsBody>();
    ASSERT_NE(inspector, nullptr);
    auto root = std::make_unique<UIElement>();
    InspectorContext context{};
    context.Parent = root.get();
    context.World = &world;
    context.Entity = entity;
    context.Undo = &undo;
    context.ChangeNotifications = &notifications;
    (*inspector)(context);

    Toggle* allowSleep = FindRowToggle(*root, "Allow Sleep");
    ASSERT_NE(allowSleep, nullptr);
    allowSleep->SetChecked(false);
    ASSERT_FALSE(world.GetComponent<Components::PhysicsBody>(entity)->allowSleep);
    const std::size_t steps = undo.GetUndoCount();
    ASSERT_GE(steps, 1u);

    root.reset();

    for (std::size_t i = 0; i < steps; ++i)
        undo.Undo();
    EXPECT_TRUE(world.GetComponent<Components::PhysicsBody>(entity)->allowSleep);
    for (std::size_t i = 0; i < steps; ++i)
        undo.Redo();
    EXPECT_FALSE(world.GetComponent<Components::PhysicsBody>(entity)->allowSleep);
}

} // namespace
