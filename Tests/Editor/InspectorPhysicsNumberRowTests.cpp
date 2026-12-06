// The number rows of the Physics Body, Physics Collider and Character Controller sections over a multi-selection:
// Escape after typing keeps each entity's value and adds no undo step; Enter writes the typed value to each entity.

#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Inspectors/CharacterControllerInspector.h"
#include "Inspectors/Physics/PhysicsBodyInspector.h"
#include "Inspectors/Physics/PhysicsColliderInspector.h"

#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Input/KeyCodes.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <cstddef>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

// A number row of a section, by its label. `Create` adds two entities whose values differ in the row; `Read` gives
// the row's value of one entity.
struct SectionNumberRow
{
    const char* TestName = "";
    const char* Label = "";
    const char* Typed = "";
    double TypedValue = 0.0;
    ECS::ComponentTypeId TypeId{};
    void (*Create)(ECS::World& world, std::vector<ECS::EntityHandle>& entities) = nullptr;
    double (*Read)(const ECS::World& world, ECS::EntityHandle entity) = nullptr;
};

void CreateBodies(ECS::World& world, std::vector<ECS::EntityHandle>& entities)
{
    Components::PhysicsBody first{};
    first.mass = 1.0f;
    first.motionType = Physics::MotionType::Static;
    Components::PhysicsBody second{};
    second.mass = 2.0f;
    second.motionType = Physics::MotionType::Kinematic;
    entities.push_back(world.Create(first).GetHandle());
    entities.push_back(world.Create(second).GetHandle());
}

void CreateColliders(ECS::World& world, std::vector<ECS::EntityHandle>& entities)
{
    Components::PhysicsCollider first{};
    first.material.friction = 0.25f;
    first.layer = 1;
    Components::PhysicsCollider second{};
    second.material.friction = 0.75f;
    second.layer = 2;
    entities.push_back(world.Create(first).GetHandle());
    entities.push_back(world.Create(second).GetHandle());
}

void CreateCharacters(ECS::World& world, std::vector<ECS::EntityHandle>& entities)
{
    Components::CharacterController first{};
    first.radius = 1.0f;
    first.motor = Physics::CharacterMotor::Dynamic;
    Components::CharacterController second{};
    second.radius = 2.0f;
    second.motor = Physics::CharacterMotor::Kinematic;
    entities.push_back(world.Create(first).GetHandle());
    entities.push_back(world.Create(second).GetHandle());
}

double BodyMass(const ECS::World& world, ECS::EntityHandle entity)
{
    return world.GetComponent<Components::PhysicsBody>(entity)->mass;
}

double BodyMotionType(const ECS::World& world, ECS::EntityHandle entity)
{
    return static_cast<double>(world.GetComponent<Components::PhysicsBody>(entity)->motionType);
}

double ColliderFriction(const ECS::World& world, ECS::EntityHandle entity)
{
    return world.GetComponent<Components::PhysicsCollider>(entity)->material.friction;
}

double ColliderLayer(const ECS::World& world, ECS::EntityHandle entity)
{
    return world.GetComponent<Components::PhysicsCollider>(entity)->layer;
}

double CharacterRadius(const ECS::World& world, ECS::EntityHandle entity)
{
    return world.GetComponent<Components::CharacterController>(entity)->radius;
}

double CharacterMotor(const ECS::World& world, ECS::EntityHandle entity)
{
    return static_cast<double>(world.GetComponent<Components::CharacterController>(entity)->motor);
}

const SectionNumberRow kRows[] = {
    {"BodyMass", "Mass", "5", 5.0, ECS::GetComponentTypeId<Components::PhysicsBody>(), &CreateBodies, &BodyMass},
    {"BodyMotionType", "Motion Type", "2", 2.0, ECS::GetComponentTypeId<Components::PhysicsBody>(), &CreateBodies,
     &BodyMotionType},
    {"ColliderFriction", "Friction", "5", 5.0, ECS::GetComponentTypeId<Components::PhysicsCollider>(),
     &CreateColliders, &ColliderFriction},
    {"ColliderLayer", "Layer", "5", 5.0, ECS::GetComponentTypeId<Components::PhysicsCollider>(), &CreateColliders,
     &ColliderLayer},
    {"CharacterRadius", "Radius", "5", 5.0, ECS::GetComponentTypeId<Components::CharacterController>(),
     &CreateCharacters, &CharacterRadius},
    {"CharacterMotor", "Motor", "0", 0.0, ECS::GetComponentTypeId<Components::CharacterController>(),
     &CreateCharacters, &CharacterMotor},
};

std::string RowTestName(const ::testing::TestParamInfo<SectionNumberRow>& info)
{
    return info.param.TestName;
}

using EditorTesting::FindFirst;

// The inspector row whose label reads `labelText`, or nullptr.
UIElement* FindRow(UIElement& element, const std::string& labelText)
{
    for (const auto& child : element.GetChildren())
    {
        if (child->HasClass("inspector-row"))
        {
            const Label* label = FindFirst<Label>(*child);
            if (label && label->GetText() == labelText)
                return child.get();
        }
        if (UIElement* found = FindRow(*child, labelText))
            return found;
    }
    return nullptr;
}

void Dispatch(UIElement& element, EventId id)
{
    UIEvent event{};
    event.Id = id;
    element.DispatchEvent(event);
}

class InspectorPhysicsNumberRowTest : public ::testing::TestWithParam<SectionNumberRow>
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
        RegisterPhysicsBodyInspector();
        RegisterPhysicsColliderInspectors();
        RegisterCharacterControllerInspector();
    }

    // Renders the row's section over two entities whose values differ; the first entity is the primary one.
    void Render()
    {
        GetParam().Create(world, entities);
        for (const ECS::EntityHandle entity : entities)
            startValues.push_back(GetParam().Read(world, entity));
        ASSERT_NE(startValues[0], startValues[1]);
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector(GetParam().TypeId);
        ASSERT_NE(inspector, nullptr);
        InspectorContext context;
        context.Parent = &parent;
        context.World = &world;
        context.Entity = entities.front();
        context.Entities = entities;
        context.Undo = &undo;
        (*inspector)(context);
        UIElement* row = FindRow(parent, GetParam().Label);
        ASSERT_NE(row, nullptr) << "no row " << GetParam().Label;
        editor = FindFirst<TextInput>(*row);
        ASSERT_NE(editor, nullptr);
        field = editor->GetParent();
        shownAtStart = editor->GetValue();
    }

    // Focus as the user gives it: the field selects its whole text, so typed characters replace it.
    void FocusAndType()
    {
        Dispatch(*field, kEventFocusIn);
        for (const char letter : std::string(GetParam().Typed))
            editor->OnChar(static_cast<unsigned int>(letter));
    }

    void Key(int key) { editor->OnKey(key, 0, nullptr); }

    void ExpectEachRowValue(double value)
    {
        for (std::size_t index = 0; index < entities.size(); ++index)
            EXPECT_EQ(GetParam().Read(world, entities[index]), value) << "entity " << index;
    }

    ECS::World world{nullptr};
    Editor::UndoRedoService undo;
    UIElement parent{"div"};
    std::vector<ECS::EntityHandle> entities;
    std::vector<double> startValues;
    std::string shownAtStart;
    UIElement* field = nullptr;
    TextInput* editor = nullptr;
};

} // namespace

TEST_P(InspectorPhysicsNumberRowTest, EscapeAfterTypingKeepsEachValue)
{
    ASSERT_NO_FATAL_FAILURE(Render());
    FocusAndType();
    // Typing previews into every entity.
    ExpectEachRowValue(GetParam().TypedValue);

    Key(Input::kKeyCode_Escape);
    Dispatch(*field, kEventFocusOut);

    for (std::size_t index = 0; index < entities.size(); ++index)
        EXPECT_EQ(GetParam().Read(world, entities[index]), startValues[index]) << "entity " << index;
    EXPECT_EQ(editor->GetValue(), shownAtStart);
    EXPECT_EQ(undo.GetUndoCount(), 0u);
}

TEST_P(InspectorPhysicsNumberRowTest, EnterAfterTypingWritesTheValueToEachEntityAsOneStep)
{
    ASSERT_NO_FATAL_FAILURE(Render());
    FocusAndType();

    Key(Input::kKeyCode_Enter);
    Dispatch(*field, kEventFocusOut);

    ExpectEachRowValue(GetParam().TypedValue);
    EXPECT_EQ(undo.GetUndoCount(), 1u);
}

INSTANTIATE_TEST_SUITE_P(EachSectionNumberRow, InspectorPhysicsNumberRowTest, ::testing::ValuesIn(kRows), RowTestName);
