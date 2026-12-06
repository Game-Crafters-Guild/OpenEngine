// The default inspector's rows: labels, ranged floats, and read-only and editable entity fields.
// Built in process over a live World, as in RenderLayersRowTests.

#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Inspectors/DefaultComponentInspector.h"

#include "Components/ComponentRegistration.h"
#include "Components/Rendering/DDGIVolume.h"
#include "Components/Rendering/ReflectionProbe.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityDecode.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/EntityField.h"
#include "UI/UIElement.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <limits>
#include <string>

namespace InspectorLabelRowTestTypes
{
// A ranged float whose default is at the float limit, so its row offers the default as None.
struct RangedReach
{
    float Reach = std::numeric_limits<float>::max();
};

// An entity field that the inspector shows as a read-only line of text.
struct ReadOnlyTarget
{
    GameEngine::ECS::EntityHandle Target;
};

// An entity field that the inspector shows as an entity picker.
struct EditableTarget
{
    GameEngine::ECS::EntityHandle Target;
};
} // namespace InspectorLabelRowTestTypes

GE_REGISTER_COMPONENT_NO_ADD(InspectorLabelRowTestTypes::RangedReach, Reach);
GE_REFLECT_COMPONENT_DONOTSERIALIZE(InspectorLabelRowTestTypes::RangedReach);
GE_REFLECT_FIELD_RANGE(InspectorLabelRowTestTypes::RangedReach, Reach, 0.0f, 100.0f);

GE_REGISTER_COMPONENT_NO_ADD(InspectorLabelRowTestTypes::ReadOnlyTarget, Target);
GE_REFLECT_COMPONENT_DONOTSERIALIZE(InspectorLabelRowTestTypes::ReadOnlyTarget);
GE_REFLECT_FIELD_FLAGS(InspectorLabelRowTestTypes::ReadOnlyTarget, Target, ::GameEngine::ECS::FieldFlags::ReadOnly);

GE_REGISTER_COMPONENT_NO_ADD(InspectorLabelRowTestTypes::EditableTarget, Target);
GE_REFLECT_COMPONENT_DONOTSERIALIZE(InspectorLabelRowTestTypes::EditableTarget);

using namespace GameEngine;

namespace
{

// The inspector row whose label reads `labelText`, or nullptr.
UIElement* FindRow(UIElement& element, const std::string& labelText)
{
    for (const auto& child : element.GetChildren())
    {
        if (child->HasClass("inspector-row"))
            for (const auto& cell : child->GetChildren())
                for (const auto& part : cell->GetChildren())
                    if (auto* label = dynamic_cast<Label*>(part.get()); label && label->GetText() == labelText)
                        return child.get();
        if (UIElement* found = FindRow(*child, labelText))
            return found;
    }
    return nullptr;
}

using EditorTesting::FindFirst;
using EditorTesting::FindLabel;

class InspectorLabelRowTest : public ::testing::Test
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

    template <class T>
    void Render(const T& component)
    {
        const ECS::EntityHandle entity = world.Create(component).GetHandle();
        InspectorContext context;
        context.Parent = &parent;
        context.World = &world;
        context.Entity = entity;
        context.Undo = &undo;
        ASSERT_TRUE(RenderDefaultComponentInspector(context, ECS::GetComponentTypeId<T>()));
    }

    ECS::World world{nullptr};
    Editor::UndoRedoService undo;
    UIElement parent{"div"};
};

} // namespace

TEST_F(InspectorLabelRowTest, ALabeledFieldShowsItsLabelAndAnUnlabeledOneItsWords)
{
    ASSERT_NO_FATAL_FAILURE(Render(Components::DDGIVolume{}));
    EXPECT_NE(FindRow(parent, "Rays / Probe"), nullptr);
    EXPECT_EQ(FindRow(parent, "Rays Per Probe"), nullptr);
    EXPECT_NE(FindRow(parent, "Bounce Intensity"), nullptr);
}

TEST_F(InspectorLabelRowTest, ALabeledEnumeratorShowsItsLabel)
{
    Components::ReflectionProbe probe{};
    probe.UpdateMode = Components::ReflectionProbeUpdateMode::Realtime;
    ASSERT_NO_FATAL_FAILURE(Render(probe));
    UIElement* row = FindRow(parent, "Update Mode");
    ASSERT_NE(row, nullptr);
    Dropdown* modes = FindFirst<Dropdown>(*row);
    ASSERT_NE(modes, nullptr);
    EXPECT_EQ(modes->GetSelectedLabel(), "Realtime (on change)");
}

TEST_F(InspectorLabelRowTest, ARangedFloatStoresTheNoneThatItsFieldShows)
{
    InspectorLabelRowTestTypes::RangedReach reach{};
    reach.Reach = 40.0f;
    const ECS::EntityHandle entity = world.Create(reach).GetHandle();
    InspectorContext context;
    context.Parent = &parent;
    context.World = &world;
    context.Entity = entity;
    context.Undo = &undo;
    ASSERT_TRUE(RenderDefaultComponentInspector(context, ECS::GetComponentTypeId<InspectorLabelRowTestTypes::RangedReach>()));
    UIElement* row = FindRow(parent, "Reach");
    ASSERT_NE(row, nullptr);
    FloatField* field = FindFirst<FloatField>(*row);
    ASSERT_NE(field, nullptr);

    field->SetValue(std::numeric_limits<float>::max());
    field->NotifyValueChanged();

    EXPECT_TRUE(field->IsNoneValue(field->GetValue()));
    EXPECT_EQ(world.GetComponent<InspectorLabelRowTestTypes::RangedReach>(entity)->Reach, field->GetValue());
}

TEST_F(InspectorLabelRowTest, AReadOnlyEntityFieldWithNoEntityShowsNone)
{
    ASSERT_NO_FATAL_FAILURE(Render(InspectorLabelRowTestTypes::ReadOnlyTarget{}));
    EXPECT_NE(FindLabel(parent, "Target: (none)"), nullptr);
}

TEST_F(InspectorLabelRowTest, AReadOnlyEntityFieldShowsTheEntitysText)
{
    InspectorLabelRowTestTypes::ReadOnlyTarget target{};
    target.Target = world.CreateEntity();
    ASSERT_NO_FATAL_FAILURE(Render(target));
    EXPECT_NE(FindLabel(parent, "Target: Entity " + target.Target.ToString()), nullptr);
}

TEST_F(InspectorLabelRowTest, AnEntityDroppedOnAnEditableEntityFieldIsWrittenToTheComponent)
{
    const ECS::EntityHandle dropped = world.CreateEntity();
    const ECS::EntityHandle holder = world.Create(InspectorLabelRowTestTypes::EditableTarget{}).GetHandle();
    InspectorContext context;
    context.Parent = &parent;
    context.World = &world;
    context.Entity = holder;
    context.Undo = &undo;
    ASSERT_TRUE(RenderDefaultComponentInspector(context, ECS::GetComponentTypeId<InspectorLabelRowTestTypes::EditableTarget>()));
    EntityField* field = FindFirst<EntityField>(parent);
    ASSERT_NE(field, nullptr);

    UI::Interaction::DropRequest request;
    request.payload = UI::Interaction::DragPayload::Create(
        Editor::HierarchyEntityDragPayload{{Editor::EncodeHierarchyTreeId(dropped)}, {}});
    field->PerformDrop(request);

    EXPECT_EQ(world.GetComponent<InspectorLabelRowTestTypes::EditableTarget>(holder)->Target.ToString(), dropped.ToString());
}
