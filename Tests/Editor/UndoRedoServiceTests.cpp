#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "Core/Application.h"
#include "Core/Engine.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include <nlohmann/json.hpp>

#include "EditorChangeNotifications.h"
#include "EditorContextMenu/InterceptableContextMenu.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "InspectorRegistry.h"
#include "Editor/Entities/ComponentEnabledToggle.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "Inspectors/AnimatorInspector.h"
#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "Inspectors/TransformInspector.h"
#include "Panels/ConfirmActionModal.h"
#include "Panels/UndoHistory/UndoHistoryPanel.h"
#include "RowContextMenuGesture.h"
#include "Editor/Hierarchy/EntityNameEdit.h"
#include "Editor/Hierarchy/HierarchyReparent.h"
#include "UndoRedo/DeleteEntitiesCommand.h"
#include "UndoRedo/DuplicateEntitiesCommand.h"
#include "UndoRedo/ReparentReorderEntitiesCommand.h"
#include "UndoRedo/SelectionStepCommand.h"
#include "UndoRedo/UndoRedoService.h"
#include "UndoRedo/History/HistoryComponentTargets.h"
#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/History/HistoryValueFormatter.h"
#include "Scene/SceneDocumentManager.h"
#include "Inspectors/InspectorComponent/InspectorComponentColorRow.h"

#include "Components/Animation/Animator.h"
#include "Components/Audio/AudioEmitter.h"
#include "Components/Audio/AudioListener.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Transform.h"
#include "Components/Name.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Spline/SplineFence.h"
#include "Components/Hierarchy.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Reflection.h"
#include "ECS/World.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/DoubleField.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Mount.h"
#include "UI/Controls/ScrollView.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/UIStyle.h"
#include "SharedHeadlessDevice.h"
#include "UI/UIManager.h"
#include "UI/Controls/Slider.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Vector3Field.h"
#include "UI/Controls/WorldPositionField.h"

using GameEngine::ApplicationConfig;
using GameEngine::EngineCore;

using GameEngine::ECS::Entity;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;

using GameEngine::Components::Transform;
using GameEngine::Components::Parent;
using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;

using GameEngine::Editor::UndoRedoService;

using GameEngine::DoubleField;
using GameEngine::FloatField;
using GameEngine::InspectorContext;
using GameEngine::InspectorFn;
using GameEngine::InspectorRegistry;
using GameEngine::Slider;
using GameEngine::TextInput;
using GameEngine::UIElement;
using GameEngine::Vector3Field;
using GameEngine::WorldPositionField;

namespace
{

using Snapshot = UndoRedoService::SnapshotTarget::Snapshot;

bool CaptureInt(int* const& value, Snapshot& out)
{
    out.resize(sizeof(int));
    std::memcpy(out.data(), value, sizeof(int));
    return true;
}

bool ApplyInt(int* const& value, const Snapshot& snap)
{
    if (snap.size() != sizeof(int))
        return false;
    std::memcpy(value, snap.data(), sizeof(int));
    return true;
}

// A step over a local int: the test keeps the int alive for as long as the service.
UndoRedoService::SnapshotTarget MakeIntTarget(int& value)
{
    return UndoRedoService::SnapshotTarget(&value, &CaptureInt, &ApplyInt);
}

struct TransformEditTarget
{
    World* World = nullptr;
    EntityHandle Entity;
};

bool CaptureTransform(const TransformEditTarget& target, Snapshot& out)
{
    return target.World->CaptureComponentBytes(target.Entity, GameEngine::ECS::GetComponentTypeId<Transform>(), out);
}

bool ApplyTransform(const TransformEditTarget& target, const Snapshot& snap)
{
    return target.World->ApplyComponentBytesImmediate(target.Entity, GameEngine::ECS::GetComponentTypeId<Transform>(),
                                                      snap);
}

UndoRedoService::SnapshotTarget MakeTransformTarget(World* world, EntityHandle entity)
{
    return UndoRedoService::SnapshotTarget(TransformEditTarget{world, entity}, &CaptureTransform,
                                           &ApplyTransform);
}

bool CaptureElementId(const UIElement::WeakRef<UIElement>& element, Snapshot& out)
{
    const UIElement* live = element.Get();
    if (!live)
        return false;
    out.assign(live->GetId().begin(), live->GetId().end());
    return true;
}

bool ApplyElementId(const UIElement::WeakRef<UIElement>& element, const Snapshot& snap)
{
    UIElement* live = element.Get();
    if (!live)
        return false;
    live->SetId(std::string(snap.begin(), snap.end()));
    return true;
}

static void MultiplyMat4ColumnMajor(const float* a, const float* b, float* out)
{
    // Column-major 4x4 multiply: out = a * b
    // m[col*4 + row]
    for (int col = 0; col < 4; ++col)
    {
        for (int row = 0; row < 4; ++row)
        {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k)
            {
                sum += a[k * 4 + row] * b[col * 4 + k];
            }
            out[col * 4 + row] = sum;
        }
    }
}

static std::array<float, 16> ComputeWorldMatrix(World* world, EntityHandle entity)
{
    std::array<float, 16> out{};
    // identity
    for (int i = 0; i < 16; ++i) out[(size_t)i] = 0.0f;
    out[0] = out[5] = out[10] = out[15] = 1.0f;

    if (!world || !entity.IsValid() || !world->IsValid(entity))
        return out;

    // Accumulate by walking up the Parent chain, pre-multiplying ancestor local transforms.
    EntityHandle cur = entity;

    // Start with local(cur)
    auto* t0 = world->GetComponent<Transform>(cur);
    if (!t0)
        return out;
    const GameEngine::Mathematics::Matrix4x4 local = t0->ToMatrix4x4(t0->GetPosition() - WorldPosition{});
    std::copy(local.Data(), local.Data() + 16, out.begin());

    while (true)
    {
        auto* p = world->GetComponent<Parent>(cur);
        if (!p || !p->Entity.IsValid() || !world->IsValid(p->Entity))
            break;

        auto* pt = world->GetComponent<Transform>(p->Entity);
        if (!pt)
            break;

        std::array<float, 16> tmp{};
        const GameEngine::Mathematics::Matrix4x4 parentLocal = pt->ToMatrix4x4(pt->GetPosition() - WorldPosition{});
        MultiplyMat4ColumnMajor(parentLocal.Data(), out.data(), tmp.data());
        out = tmp;
        cur = p->Entity;
    }

    return out;
}

static void ExpectMat4Near(const std::array<float, 16>& a, const std::array<float, 16>& b, float eps = 1.0e-5f)
{
    for (int i = 0; i < 16; ++i)
    {
        EXPECT_NEAR(a[(size_t)i], b[(size_t)i], eps);
    }
}

// The Transform inspector lays its rows out in build order: Local Position,
// Local Rotation, Local Scale, World Position.
static std::vector<UIElement*> CollectTransformRowFields(UIElement* node)
{
    std::vector<UIElement*> out;
    auto walk = [&out](UIElement* element, const auto& self) -> void
    {
        if (!element)
            return;
        if (dynamic_cast<Vector3Field*>(element) || dynamic_cast<WorldPositionField*>(element))
        {
            out.push_back(element);
            return;
        }
        for (const auto& child : element->GetChildren())
            self(child.get(), self);
    };
    walk(node, walk);
    return out;
}

// The row's draggable name label ("Local Position"), which is where the reset
// double-click and the row context menu are wired — not the X/Y/Z axis labels
// inside the row field.
static GameEngine::Label* FindRowLabelFor(UIElement* node, UIElement* field)
{
    if (!node || !field)
        return nullptr;

    bool holdsField = false;
    for (const auto& ch : node->GetChildren())
        holdsField = holdsField || (ch.get() == field);

    if (holdsField)
    {
        for (const auto& ch : node->GetChildren())
        {
            if (auto* label = dynamic_cast<GameEngine::Label*>(ch.get()))
                return label;
        }
        return nullptr;
    }

    for (const auto& ch : node->GetChildren())
    {
        if (auto* found = FindRowLabelFor(ch.get(), field))
            return found;
    }
    return nullptr;
}

// The dispatch the UI module's own control tests use: hand the element an event
// and let its registered handlers run.
static void SendMouse(UIElement& el, GameEngine::EventId id, int button = 0)
{
    GameEngine::UIEvent e{};
    e.Id = id;
    e.X = 0.0f;
    e.Y = 0.0f;
    e.Button = button;
    e.Target = &el;
    e.CurrentTarget = &el;
    el.DispatchEvent(e);
}

class UndoRedoServiceTests : public ::testing::Test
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

    World* GetWorld() const
    {
        return EngineCore::GetInstance().EnsurePrimaryWorld();
    }

    void SetUp() override
    {
        World* world = GetWorld();
        ASSERT_NE(world, nullptr);
        world->Clear();
    }
};

TEST_F(UndoRedoServiceTests, InteractiveEditCoalescesToSingleUndoCommand)
{
    UndoRedoService svc;

    int value = 0;
    const UndoRedoService::SnapshotTarget target = MakeIntTarget(value);

    auto edit = svc.BeginInteractiveEdit("Value Scrub", target);
    ASSERT_TRUE((bool)edit);

    // Preview multiple times; no command should be pushed until Commit.
    edit.Preview([&]() { value = 1; });
    edit.Preview([&]() { value = 2; });
    EXPECT_EQ(svc.GetUndoCount(), 0u);
    EXPECT_EQ(svc.GetRedoCount(), 0u);

    edit.Commit();

    EXPECT_EQ(value, 2);
    EXPECT_EQ(svc.GetUndoCount(), 1u);
    EXPECT_EQ(svc.GetRedoCount(), 0u);

    svc.Undo();
    EXPECT_EQ(value, 0);
    EXPECT_EQ(svc.GetUndoCount(), 0u);
    EXPECT_EQ(svc.GetRedoCount(), 1u);

    svc.Redo();
    EXPECT_EQ(value, 2);
    EXPECT_EQ(svc.GetUndoCount(), 1u);
    EXPECT_EQ(svc.GetRedoCount(), 0u);
}

// The section enable dot on a multi-selection switches the component on every selected entity, in
// one undo step that puts each entity's own switch back. The switch is the component's
// ECS::ComponentDisabled tag, which the component's bytes do not carry, so the step snapshots it. A
// selection that disagrees reads as mixed until the click switches it to one state. The click is
// announced as a commit and its undo as UndoRedo, the kind that makes the inspector redraw the dot.
TEST_F(UndoRedoServiceTests, ComponentEnabledToggleSwitchesTheWholeSelectionInOneUndoStep)
{
    World* world = GetWorld();
    const GameEngine::ECS::ComponentTypeId typeId =
        GameEngine::ECS::GetComponentTypeId<GameEngine::Components::AudioEmitter>();
    const EntityHandle primary = world->CreateEntity();
    const EntityHandle peerOn = world->CreateEntity();
    const EntityHandle peerOff = world->CreateEntity();
    const std::vector<EntityHandle> selection{primary, peerOn, peerOff};
    for (EntityHandle entity : selection)
        world->AddComponentImmediate(entity, GameEngine::Components::AudioEmitter{});
    world->SetComponentEnabledImmediate(peerOff, typeId, false);
    ASSERT_TRUE(GameEngine::Editor::IsComponentEnabledMixed(world, selection, typeId));

    using ChangeKind = GameEngine::Editor::EditorChangeNotifications::ChangeKind;
    GameEngine::Editor::EditorChangeNotifications notifications;
    std::vector<ChangeKind> announced;
    const auto subscription = notifications.SubscribeComponentChanged(
        [&announced](const GameEngine::Editor::EditorChangeNotifications::ComponentChangedEvent& e)
        { announced.push_back(e.kind); });

    UndoRedoService svc;
    GameEngine::Editor::CommitComponentEnabledToggle(*world, &svc, &notifications, primary, selection, typeId,
                                                     "Audio Emitter", false);
    EXPECT_EQ(announced, std::vector<ChangeKind>(3, ChangeKind::Commit));
    ASSERT_EQ(svc.GetUndoCount(), 1u) << "one click is one undo step for the whole selection";
    EXPECT_STREQ(svc.GetUndoNameAt(svc.GetUndoCount() - 1), "Switch Audio Emitter off (3 entities)")
        << "the step names the component, the direction and how many entities it switched";
    for (EntityHandle entity : selection)
        EXPECT_FALSE(world->IsComponentEnabled(entity, typeId)) << "every selected emitter switches off";
    EXPECT_FALSE(GameEngine::Editor::IsComponentEnabledMixed(world, selection, typeId));

    announced.clear();
    svc.Undo();
    EXPECT_TRUE(world->IsComponentEnabled(primary, typeId));
    EXPECT_TRUE(world->IsComponentEnabled(peerOn, typeId));
    EXPECT_FALSE(world->IsComponentEnabled(peerOff, typeId)) << "undo puts each entity's own switch back";
    EXPECT_EQ(announced, std::vector<ChangeKind>(3, ChangeKind::UndoRedo)) << "the inspector redraws on undo";
    notifications.Unsubscribe(subscription);
    svc.Redo();
    for (EntityHandle entity : selection)
        EXPECT_FALSE(world->IsComponentEnabled(entity, typeId));
}

namespace
{
// Components no production code registers editor traits for, so the tooltip test owns their entries
// in the process-wide registry without replacing a real component's traits for the tests after it.
struct ToggleTooltipProbe
{
    int Value = 0;
};
struct HostedToggleTooltipProbe
{
    int Value = 0;
};
struct ToggleTooltipProbeHost
{
    int Value = 0;
};
} // namespace

// The section enable dot's tooltip is the one the component's owner registered for its type, or,
// for a type that registers none, the one the component hosting its section registered for its
// entries, each replacing the generic tooltip; a selection that disagrees adds which way a click
// switches them all: the opposite of the primary entity's state.
TEST_F(UndoRedoServiceTests, ComponentEnabledToggleTooltipIsTheOwnersWhenItRegistersOne)
{
    namespace Components = GameEngine::Components;
    namespace Editor = GameEngine::Editor;
    using GameEngine::ECS::GetComponentTypeId;
    World* world = GetWorld();
    const GameEngine::ECS::ComponentTypeId probeId = GetComponentTypeId<ToggleTooltipProbe>();
    const EntityHandle probeOn = world->CreateEntity();
    const EntityHandle probeOff = world->CreateEntity();
    world->AddComponentImmediate(probeOn, ToggleTooltipProbe{});
    world->AddComponentImmediate(probeOff, ToggleTooltipProbe{});
    world->SetComponentEnabledImmediate(probeOff, probeId, false);
    const std::vector<EntityHandle> mixed{probeOn, probeOff};

    const std::string generic =
        Editor::ComponentEnabledToggleTooltip(world, probeOn, {}, GetComponentTypeId<Components::AudioListener>());
    ASSERT_FALSE(generic.empty());

    Editor::EditorComponentTraits traits;
    traits.EnableToggleTooltip = "Switch the probe on or off. Off stops its voice.";
    Editor::EditorComponentTraitsRegistry::Get().Register(probeId, std::move(traits));
    EXPECT_EQ(Editor::ComponentEnabledToggleTooltip(world, probeOn, {}, probeId),
              "Switch the probe on or off. Off stops its voice.");
    EXPECT_EQ(Editor::ComponentEnabledToggleTooltip(world, probeOn, mixed, probeId),
              "Switch the probe on or off. Off stops its voice. The selected entities disagree; a click switches "
              "all of them off.");
    EXPECT_EQ(Editor::ComponentEnabledToggleTooltip(world, probeOff, mixed, probeId),
              "Switch the probe on or off. Off stops its voice. The selected entities disagree; a click switches "
              "all of them on.");

    const GameEngine::ECS::ComponentTypeId hostedId = GetComponentTypeId<HostedToggleTooltipProbe>();
    const EntityHandle hosted = world->CreateEntity();
    world->AddComponentImmediate(hosted, HostedToggleTooltipProbe{});
    Editor::EditorComponentTraits hostTraits;
    hostTraits.HostsInspectorSection = [](GameEngine::ECS::ComponentTypeId typeId)
    { return typeId == hostedId; };
    hostTraits.HostedEnableToggleTooltip = "Switch this effect on or off. Off leaves the probe host alone.";
    Editor::EditorComponentTraitsRegistry::Get().Register(GetComponentTypeId<ToggleTooltipProbeHost>(),
                                                          std::move(hostTraits));
    EXPECT_EQ(Editor::ComponentEnabledToggleTooltip(world, hosted, {}, hostedId),
              "Switch this effect on or off. Off leaves the probe host alone.");
}

// A dot click that switches nothing records no undo step: a type with no switch (Transform), or an
// entity that already has the clicked state.
TEST_F(UndoRedoServiceTests, AComponentDotClickThatSwitchesNothingRecordsNoUndoStep)
{
    namespace Components = GameEngine::Components;
    using GameEngine::ECS::GetComponentTypeId;
    World* world = GetWorld();
    const EntityHandle entity = world->CreateEntity();
    world->AddComponentImmediate(entity, Components::Transform{});
    world->AddComponentImmediate(entity, Components::AudioEmitter{});

    UndoRedoService svc;
    GameEngine::Editor::CommitComponentEnabledToggle(*world, &svc, nullptr, entity, {},
                                                     GetComponentTypeId<Components::Transform>(), "Transform", false);
    GameEngine::Editor::CommitComponentEnabledToggle(*world, &svc, nullptr, entity, {},
                                                     GetComponentTypeId<Components::AudioEmitter>(), "Audio Emitter",
                                                     true);
    EXPECT_EQ(svc.GetUndoCount(), 0u);
}

// The Animator's dot is its switch, like every other component's: it writes the Animator's
// ECS::ComponentDisabled tag and leaves autoPlayOnEnterPlayMode, which is a row of its own.
TEST_F(UndoRedoServiceTests, TheAnimatorDotSwitchesTheAnimatorAndLeavesAutoPlay)
{
    namespace Components = GameEngine::Components;
    World* world = GetWorld();
    const EntityHandle entity = world->CreateEntity();
    world->AddComponentImmediate(entity, Components::Animator{});
    const GameEngine::ECS::ComponentTypeId typeId = GameEngine::ECS::GetComponentTypeId<Components::Animator>();
    ASSERT_TRUE(world->GetComponent<Components::Animator>(entity)->autoPlayOnEnterPlayMode);

    UndoRedoService svc;
    GameEngine::Editor::CommitComponentEnabledToggle(*world, &svc, nullptr, entity, {}, typeId, "Animator", false);
    EXPECT_FALSE(world->IsComponentEnabled(entity, typeId)) << "the dot switches the Animator itself";
    EXPECT_TRUE(world->GetComponent<Components::Animator>(entity)->autoPlayOnEnterPlayMode)
        << "auto-play is its own row, untouched by the dot";
    EXPECT_STREQ(svc.GetUndoNameAt(svc.GetUndoCount() - 1), "Switch Animator off");
    GameEngine::RegisterAnimatorInspector();
    EXPECT_EQ(GameEngine::Editor::ComponentEnabledToggleTooltip(world, entity, {}, typeId),
              "Switch this component on or off. Off keeps its animation from playing; auto-play is the row below.")
        << "the tooltip says the dot no longer stands for auto-play";
}

// A terrain effect keeps its own Enabled field for the bake to read
// (ECS::ComponentFlags::KeepsOwnEnabledField). Its section dot edits that field in one undo step
// named after the effect, and writes no ComponentDisabled tag the bake would not see (#2094: the
// Enabled row this dot replaces recorded no undo step).
TEST_F(UndoRedoServiceTests, ATerrainEffectDotEditsItsEnabledFieldInOneUndoStep)
{
    using GameEngine::Components::TerrainFlattenEffect;
    World* world = GetWorld();
    const EntityHandle entity = world->CreateEntity();
    world->AddComponentImmediate(entity, TerrainFlattenEffect{});
    const GameEngine::ECS::ComponentTypeId typeId = GameEngine::ECS::GetComponentTypeId<TerrainFlattenEffect>();
    ASSERT_FALSE(GameEngine::ECS::ComponentRegistry::SwitchesThroughDisabledTag(typeId));

    bool shown = false;
    ASSERT_TRUE(GameEngine::Editor::TryGetComponentEnabled(world, entity, typeId, shown)) << "the effect has a dot";
    EXPECT_TRUE(shown);

    UndoRedoService svc;
    GameEngine::Editor::CommitComponentEnabledToggle(*world, &svc, nullptr, entity, {}, typeId, "Flatten", false);
    ASSERT_EQ(svc.GetUndoCount(), 1u);
    EXPECT_STREQ(svc.GetUndoNameAt(svc.GetUndoCount() - 1), "Switch Flatten off");
    EXPECT_FALSE(world->GetComponent<TerrainFlattenEffect>(entity)->Enabled);
    EXPECT_TRUE(world->IsComponentEnabled(entity, typeId)) << "no tag: the bake reads the field";

    svc.Undo();
    EXPECT_TRUE(world->GetComponent<TerrainFlattenEffect>(entity)->Enabled);
    svc.Redo();
    EXPECT_FALSE(world->GetComponent<TerrainFlattenEffect>(entity)->Enabled);
}

TEST_F(UndoRedoServiceTests, TransformSnapshotUndoRedoRestoresExactLocalPosition)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    Entity e = world->Create();

    Vector3 startPos(1.0f, 2.0f, 3.0f);
    Quaternion rot(1.0f, 0.0f, 0.0f, 0.0f);
    Vector3 scale(1.0f, 1.0f, 1.0f);
    Transform start = Transform::FromTRS(WorldPosition::FromVector3(startPos),rot, scale);
    e.Set(start);
    world->ProcessCommands();

    EntityHandle handle = e.GetHandle();

    UndoRedoService svc;
    const UndoRedoService::SnapshotTarget target = MakeTransformTarget(world, handle);

    auto edit = svc.BeginInteractiveEdit("Transform Translate", target);
    ASSERT_TRUE((bool)edit);

    Vector3 endPos(4.0f, -1.0f, 0.25f);
    edit.Preview([&]()
                 {
                     // Apply a new transform in the same way the editor does: immediate set.
                     Transform updated = Transform::FromTRS(WorldPosition::FromVector3(endPos),rot, scale);
                     world->AddComponentImmediate(handle, updated);
                 });

    edit.Commit();

    {
        auto* t = world->GetComponent<Transform>(handle);
        ASSERT_NE(t, nullptr);
        Vector3 p =t->GetPosition() - WorldPosition{};
        EXPECT_NEAR(p.x, endPos.x, 1.0e-5f);
        EXPECT_NEAR(p.y, endPos.y, 1.0e-5f);
        EXPECT_NEAR(p.z, endPos.z, 1.0e-5f);
    }

    svc.Undo();
    {
        auto* t = world->GetComponent<Transform>(handle);
        ASSERT_NE(t, nullptr);
        Vector3 p =t->GetPosition() - WorldPosition{};
        EXPECT_NEAR(p.x, startPos.x, 1.0e-5f);
        EXPECT_NEAR(p.y, startPos.y, 1.0e-5f);
        EXPECT_NEAR(p.z, startPos.z, 1.0e-5f);
    }

    svc.Redo();
    {
        auto* t = world->GetComponent<Transform>(handle);
        ASSERT_NE(t, nullptr);
        Vector3 p =t->GetPosition() - WorldPosition{};
        EXPECT_NEAR(p.x, endPos.x, 1.0e-5f);
        EXPECT_NEAR(p.y, endPos.y, 1.0e-5f);
        EXPECT_NEAR(p.z, endPos.z, 1.0e-5f);
    }
}

TEST_F(UndoRedoServiceTests, TransformInspectorEditPreviewsLiveAndCommitsOnce)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    // Ensure the Transform inspector is registered for this test run.
    GameEngine::RegisterTransformInspector();

    Entity e = world->Create();
    Vector3 startPos(0.0f, 0.0f, 0.0f);
    Quaternion rot(1.0f, 0.0f, 0.0f, 0.0f);
    Vector3 scale(1.0f, 1.0f, 1.0f);
    Transform start = Transform::FromTRS(WorldPosition::FromVector3(startPos),rot, scale);
    e.Set(start);
    world->ProcessCommands();

    EntityHandle handle = e.GetHandle();
    auto* t = world->GetComponentForWrite<Transform>(handle);
    ASSERT_NE(t, nullptr);

    // Build the inspector UI subtree into a lightweight root element.
    UIElement root("TestRoot");
    UndoRedoService undo;

    InspectorContext ctx{};
    ctx.Parent = &root;
    ctx.World = world;
    ctx.Entity = handle;
    ctx.Object = t;
    ctx.Undo = &undo;
    ctx.ChangeNotifications = nullptr; // keep test focused on preview/commit + undo stack

    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Transform>();
    ASSERT_NE(inspector, nullptr);
    (*inspector)(ctx);

    // Find the Local Position field and its X component editor.
    std::vector<UIElement*> rowFields = CollectTransformRowFields(&root);
    ASSERT_FALSE(rowFields.empty());
    auto* localPosField = dynamic_cast<WorldPositionField*>(rowFields[0]);
    ASSERT_NE(localPosField, nullptr);

    DoubleField* xField = nullptr;
    for (const auto& ch : localPosField->GetChildren())
    {
        if (auto* f = dynamic_cast<DoubleField*>(ch.get()))
        {
            xField = f;
            break;
        }
    }
    ASSERT_NE(xField, nullptr);

    TextInput* editor = nullptr;
    for (const auto& ch : xField->GetChildren())
    {
        if (auto* ti = dynamic_cast<TextInput*>(ch.get()))
        {
            editor = ti;
            break;
        }
    }
    ASSERT_NE(editor, nullptr);

    // Begin editing the X component. While typing (preview), no undo entries should be pushed.
    editor->OnFocusChanged(true);
    editor->OnKey(GameEngine::Input::kKeyCode_A, GameEngine::Input::kModControl, nullptr); // Ctrl+A
    editor->OnChar(static_cast<unsigned int>('2'));
    editor->OnChar(static_cast<unsigned int>('0')); // now "20"

    EXPECT_EQ(undo.GetUndoCount(), 0u);
    EXPECT_EQ(undo.GetRedoCount(), 0u);

    // Preview should have applied live to ECS.
    {
        auto* cur = world->GetComponent<Transform>(handle);
        ASSERT_NE(cur, nullptr);
        Vector3 p =cur->GetPosition() - WorldPosition{};
        EXPECT_NEAR(p.x, 20.0f, 1.0e-5f);
        EXPECT_NEAR(p.y, startPos.y, 1.0e-5f);
        EXPECT_NEAR(p.z, startPos.z, 1.0e-5f);
    }

    // Commit via Enter. This should create exactly one undo step.
    editor->OnKey(257 /*GLFW_KEY_ENTER*/, 0, nullptr);

    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_EQ(undo.GetRedoCount(), 0u);
    EXPECT_STREQ(undo.GetUndoNameAt(undo.GetUndoCount() - 1), "Transform Position");

    undo.Undo();
    {
        auto* cur = world->GetComponent<Transform>(handle);
        ASSERT_NE(cur, nullptr);
        Vector3 p =cur->GetPosition() - WorldPosition{};
        EXPECT_NEAR(p.x, startPos.x, 1.0e-5f);
        EXPECT_NEAR(p.y, startPos.y, 1.0e-5f);
        EXPECT_NEAR(p.z, startPos.z, 1.0e-5f);
    }

    undo.Redo();
    {
        auto* cur = world->GetComponent<Transform>(handle);
        ASSERT_NE(cur, nullptr);
        Vector3 p =cur->GetPosition() - WorldPosition{};
        EXPECT_NEAR(p.x, 20.0f, 1.0e-5f);
        EXPECT_NEAR(p.y, startPos.y, 1.0e-5f);
        EXPECT_NEAR(p.z, startPos.z, 1.0e-5f);
    }
}

// Reset lands every selected entity on the row default (scale 1, not 0) and is a
// single undo step that restores each entity's own prior value — a value edit
// offsets peers by the primary's delta, which would leave them scattered around
// the default instead of on it.
TEST_F(UndoRedoServiceTests, TransformInspectorResetRowRestoresDefaultsAcrossSelectionAndUndoesOnce)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    GameEngine::RegisterTransformInspector();

    const Quaternion rot(1.0f, 0.0f, 0.0f, 0.0f);
    Entity primary = world->Create();
    Entity peer = world->Create();
    primary.Set(Transform::FromTRS(WorldPosition{3.0, 4.0, 5.0},rot, Vector3(2.0f, 2.0f, 2.0f)));
    peer.Set(Transform::FromTRS(WorldPosition{-1.0, 0.0, 7.0},rot, Vector3(5.0f, 5.0f, 5.0f)));
    world->ProcessCommands();

    const EntityHandle primaryHandle = primary.GetHandle();
    const EntityHandle peerHandle = peer.GetHandle();
    auto* primaryTransform = world->GetComponentForWrite<Transform>(primaryHandle);
    ASSERT_NE(primaryTransform, nullptr);

    UIElement root("TestRoot");
    UndoRedoService undo;

    InspectorContext ctx{};
    ctx.Parent = &root;
    ctx.World = world;
    ctx.Entity = primaryHandle;
    ctx.Entities = {primaryHandle, peerHandle};
    ctx.Object = primaryTransform;
    ctx.Undo = &undo;
    ctx.ChangeNotifications = nullptr;

    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Transform>();
    ASSERT_NE(inspector, nullptr);
    (*inspector)(ctx);

    // Rows in build order: Local Position, Local Rotation, Local Scale, World Position.
    std::vector<UIElement*> fields = CollectTransformRowFields(&root);
    ASSERT_GE(fields.size(), 4u);

    GameEngine::Label* scaleLabel = FindRowLabelFor(&root, fields[2]);
    ASSERT_NE(scaleLabel, nullptr);

    // Double-click the row label: press, release, press again inside the interval.
    SendMouse(*scaleLabel, GameEngine::kEventMouseDown, 0);
    SendMouse(*scaleLabel, GameEngine::kEventMouseUp, 0);
    SendMouse(*scaleLabel, GameEngine::kEventMouseDown, 0);

    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_STREQ(undo.GetUndoNameAt(undo.GetUndoCount() - 1), "Reset Local Scale");

    {
        const Vector3 p = world->GetComponent<Transform>(primaryHandle)->GetScale();
        const Vector3 s = world->GetComponent<Transform>(peerHandle)->GetScale();
        EXPECT_NEAR(p.x, 1.0f, 1.0e-5f);
        EXPECT_NEAR(p.y, 1.0f, 1.0e-5f);
        EXPECT_NEAR(p.z, 1.0f, 1.0e-5f);
        EXPECT_NEAR(s.x, 1.0f, 1.0e-5f);
        EXPECT_NEAR(s.y, 1.0f, 1.0e-5f);
        EXPECT_NEAR(s.z, 1.0f, 1.0e-5f);
    }

    undo.Undo();
    {
        const Vector3 p = world->GetComponent<Transform>(primaryHandle)->GetScale();
        const Vector3 s = world->GetComponent<Transform>(peerHandle)->GetScale();
        EXPECT_NEAR(p.x, 2.0f, 1.0e-5f);
        EXPECT_NEAR(s.x, 5.0f, 1.0e-5f);
    }

    undo.Redo();
    {
        const Vector3 p = world->GetComponent<Transform>(primaryHandle)->GetScale();
        const Vector3 s = world->GetComponent<Transform>(peerHandle)->GetScale();
        EXPECT_NEAR(p.x, 1.0f, 1.0e-5f);
        EXPECT_NEAR(s.x, 1.0f, 1.0e-5f);
    }

    // Position resets to zero, so the default is per-row, not a blanket zero-fill.
    GameEngine::Label* posLabel = FindRowLabelFor(&root, fields[0]);
    ASSERT_NE(posLabel, nullptr);
    SendMouse(*posLabel, GameEngine::kEventMouseDown, 0);
    SendMouse(*posLabel, GameEngine::kEventMouseUp, 0);
    SendMouse(*posLabel, GameEngine::kEventMouseDown, 0);

    {
        const Vector3 p = world->GetComponent<Transform>(primaryHandle)->GetPosition() - WorldPosition{};
        const Vector3 s = world->GetComponent<Transform>(peerHandle)->GetPosition() - WorldPosition{};
        EXPECT_NEAR(p.x, 0.0f, 1.0e-5f);
        EXPECT_NEAR(p.z, 0.0f, 1.0e-5f);
        EXPECT_NEAR(s.x, 0.0f, 1.0e-5f);
        EXPECT_NEAR(s.z, 0.0f, 1.0e-5f);
    }
}

// The row menu offers Reset beside Copy and Paste, and its command resets the row. InterceptableContextMenu
// captures the menu that the row's right-click opens.
TEST_F(UndoRedoServiceTests, TransformInspectorRowMenuOffersResetAndItsCommandResets)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    GameEngine::RegisterTransformInspector();

    const Quaternion rot(1.0f, 0.0f, 0.0f, 0.0f);
    Entity primary = world->Create();
    primary.Set(Transform::FromTRS(WorldPosition{},rot, Vector3(2.0f, 2.0f, 2.0f)));
    world->ProcessCommands();

    const EntityHandle handle = primary.GetHandle();
    auto* transform = world->GetComponentForWrite<Transform>(handle);
    ASSERT_NE(transform, nullptr);

    UIElement root("TestRoot");
    UndoRedoService undo;

    InspectorContext ctx{};
    ctx.Parent = &root;
    ctx.World = world;
    ctx.Entity = handle;
    ctx.Object = transform;
    ctx.Undo = &undo;
    ctx.ChangeNotifications = nullptr;

    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Transform>();
    ASSERT_NE(inspector, nullptr);
    (*inspector)(ctx);

    std::vector<UIElement*> fields = CollectTransformRowFields(&root);
    ASSERT_GE(fields.size(), 4u);
    GameEngine::Label* scaleLabel = FindRowLabelFor(&root, fields[2]);
    ASSERT_NE(scaleLabel, nullptr);
    ASSERT_NE(scaleLabel->GetParent(), nullptr);

    // Control first: a left-click on the label opens no menu.
    constexpr int kLeftMouseButton = 0;
    ASSERT_FALSE(EditorTesting::OpenRowContextMenu(*scaleLabel->GetParent(), *scaleLabel, kLeftMouseButton).has_value())
        << "a left-click opened the row context menu";

    const std::optional<GameEngine::InterceptableContextMenu::Capture> captured =
        EditorTesting::OpenRowContextMenu(*scaleLabel->GetParent(), *scaleLabel);
    ASSERT_TRUE(captured.has_value()) << "right-clicking the row label opened no menu";

    const GameEngine::InterceptableContextMenu::CapturedItem* resetItem = nullptr;
    bool sawCopy = false;
    bool sawPaste = false;
    for (const auto& item : captured->Items)
    {
        sawCopy = sawCopy || item.Path == "Copy Local Scale (X, Y, Z)";
        sawPaste = sawPaste || item.Path == "Paste Local Scale (X, Y, Z)";
        if (item.Path == "Reset Local Scale (X, Y, Z)")
            resetItem = &item;
    }
    EXPECT_TRUE(sawCopy) << "the row menu lost its Copy entry";
    EXPECT_TRUE(sawPaste) << "the row menu lost its Paste entry";
    ASSERT_NE(resetItem, nullptr) << "the row menu offers no Reset entry";
    EXPECT_TRUE(resetItem->Enabled) << "Reset is greyed out; it never depends on the clipboard";

    ASSERT_TRUE(static_cast<bool>(captured->Invoke));
    captured->Invoke(resetItem->CommandId);

    const Vector3 scale = world->GetComponent<Transform>(handle)->GetScale();
    EXPECT_NEAR(scale.x, 1.0f, 1.0e-5f);
    EXPECT_NEAR(scale.y, 1.0f, 1.0e-5f);
    EXPECT_NEAR(scale.z, 1.0f, 1.0e-5f);

    ASSERT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_STREQ(undo.GetUndoNameAt(undo.GetUndoCount() - 1), "Reset Local Scale");
    undo.Undo();
    EXPECT_NEAR(world->GetComponent<Transform>(handle)->GetScale().x, 2.0f, 1.0e-5f);
}

// The Copy text of the three Transform rows: six significant digits, no trailing zeros, ", " between values.
// Paste reads the text back to the same value within the six digits.
TEST_F(UndoRedoServiceTests, TransformRowCopyTextHasSixSignificantDigits)
{
    EXPECT_EQ(GameEngine::TransformRowClipboardText(Vector3(0.0f, 0.9f, 0.0f)), "0, 0.9, 0");
    EXPECT_EQ(GameEngine::TransformRowClipboardText(Vector3(0.0f, 0.0f, 0.0f)), "0, 0, 0");
    EXPECT_EQ(GameEngine::TransformRowClipboardText(Vector3(1.1f, 0.15f, 1.1f)), "1.1, 0.15, 1.1");
    EXPECT_EQ(GameEngine::TransformRowClipboardText(Vector3(1.23456789f, -0.000012345f, 123456789.0f)),
              "1.23457, -1.2345e-05, 1.23457e+08");

    const Vector3 value(1.23456789f, -0.000012345f, 123456789.0f);
    GameEngine::Mathematics::WorldPosition parsed;
    ASSERT_TRUE(GameEngine::TryParseTransformRowClipboardText(GameEngine::TransformRowClipboardText(value), parsed));
    EXPECT_NEAR(parsed.X, value.x, 1.0e-5 * std::abs(value.x));
    EXPECT_NEAR(parsed.Y, value.y, 1.0e-5 * std::abs(value.y));
    EXPECT_NEAR(parsed.Z, value.z, 1.0e-5 * std::abs(value.z));
}

// The inspector's undo snapshot covers the whole selection, not just the primary:
// undoing a typed edit has to put every entity the edit moved back where it was.
TEST_F(UndoRedoServiceTests, TransformInspectorEditUndoRestoresEveryEntityInSelection)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    GameEngine::RegisterTransformInspector();

    const Quaternion rot(1.0f, 0.0f, 0.0f, 0.0f);
    const Vector3 scale(1.0f, 1.0f, 1.0f);
    Entity primary = world->Create();
    Entity peer = world->Create();
    primary.Set(Transform::FromTRS(WorldPosition{},rot, scale));
    peer.Set(Transform::FromTRS(WorldPosition{5.0, 0.0, 0.0},rot, scale));
    world->ProcessCommands();

    const EntityHandle primaryHandle = primary.GetHandle();
    const EntityHandle peerHandle = peer.GetHandle();
    auto* primaryTransform = world->GetComponentForWrite<Transform>(primaryHandle);
    ASSERT_NE(primaryTransform, nullptr);

    UIElement root("TestRoot");
    UndoRedoService undo;

    InspectorContext ctx{};
    ctx.Parent = &root;
    ctx.World = world;
    ctx.Entity = primaryHandle;
    ctx.Entities = {primaryHandle, peerHandle};
    ctx.Object = primaryTransform;
    ctx.Undo = &undo;
    ctx.ChangeNotifications = nullptr;

    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Transform>();
    ASSERT_NE(inspector, nullptr);
    (*inspector)(ctx);

    std::vector<UIElement*> fields = CollectTransformRowFields(&root);
    ASSERT_GE(fields.size(), 1u);

    DoubleField* xField = nullptr;
    for (const auto& ch : fields[0]->GetChildren())
    {
        if (auto* f = dynamic_cast<DoubleField*>(ch.get()))
        {
            xField = f;
            break;
        }
    }
    ASSERT_NE(xField, nullptr);

    TextInput* editor = nullptr;
    for (const auto& ch : xField->GetChildren())
    {
        if (auto* ti = dynamic_cast<TextInput*>(ch.get()))
        {
            editor = ti;
            break;
        }
    }
    ASSERT_NE(editor, nullptr);

    editor->OnFocusChanged(true);
    editor->OnKey(GameEngine::Input::kKeyCode_A, GameEngine::Input::kModControl, nullptr);
    editor->OnChar(static_cast<unsigned int>('2'));
    editor->OnChar(static_cast<unsigned int>('0'));
    editor->OnKey(257 /*GLFW_KEY_ENTER*/, 0, nullptr);

    ASSERT_EQ(undo.GetUndoCount(), 1u);

    // A value edit carries the peer by the primary's delta: 5 + 20.
    EXPECT_NEAR(world->GetComponent<Transform>(primaryHandle)->GetPosition().X, 20.0f, 1.0e-5f);
    EXPECT_NEAR(world->GetComponent<Transform>(peerHandle)->GetPosition().X, 25.0f, 1.0e-5f);

    undo.Undo();
    EXPECT_NEAR(world->GetComponent<Transform>(primaryHandle)->GetPosition().X, 0.0f, 1.0e-5f);
    EXPECT_NEAR(world->GetComponent<Transform>(peerHandle)->GetPosition().X, 5.0f, 1.0e-5f);

    undo.Redo();
    EXPECT_NEAR(world->GetComponent<Transform>(primaryHandle)->GetPosition().X, 20.0f, 1.0e-5f);
    EXPECT_NEAR(world->GetComponent<Transform>(peerHandle)->GetPosition().X, 25.0f, 1.0e-5f);
}

TEST_F(UndoRedoServiceTests, AnimatorSlidersPreviewLiveAndRemainUndoable)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    GameEngine::RegisterAnimatorInspector();

    Entity entity = world->Create();
    GameEngine::Components::Animator initial{};
    initial.speedScale = 1.0f;
    initial.blendSeconds = 0.25f;
    entity.Set(initial);
    world->ProcessCommands();

    const EntityHandle handle = entity.GetHandle();
    UIElement root("TestRoot");
    UndoRedoService undo;

    InspectorContext ctx{};
    ctx.Parent = &root;
    ctx.World = world;
    World* currentWorld = world;
    ctx.GetWorld = [&currentWorld]() { return currentWorld; };
    ctx.Entity = handle;
    ctx.Object = world->GetComponentForWrite<GameEngine::Components::Animator>(handle);
    ctx.Undo = &undo;
    ctx.ChangeNotifications = nullptr;

    InspectorFn* inspector =
        InspectorRegistry::Get().TryGetComponentInspector<GameEngine::Components::Animator>();
    ASSERT_NE(inspector, nullptr);
    (*inspector)(ctx);

    Slider* speedScaleSlider = nullptr;
    Slider* blendTimeSlider = nullptr;
    auto findAnimatorSliders = [&](UIElement* node, const auto& self) -> void
    {
        if (!node)
            return;
        if (auto* slider = dynamic_cast<Slider*>(node))
        {
            if (slider->GetMin() == 0.0f && slider->GetMax() == 3.0f)
                speedScaleSlider = slider;
            else if (slider->GetMin() == 0.0f && slider->GetMax() == 5.0f)
                blendTimeSlider = slider;
        }
        for (const auto& child : node->GetChildren())
            self(child.get(), self);
    };
    findAnimatorSliders(&root, findAnimatorSliders);

    ASSERT_NE(speedScaleSlider, nullptr);
    ASSERT_NE(blendTimeSlider, nullptr);
    EXPECT_FLOAT_EQ(speedScaleSlider->GetTrackPaddingPx(), 7.0f);
    EXPECT_FLOAT_EQ(blendTimeSlider->GetTrackPaddingPx(), 7.0f);

    auto exerciseSlider = [&](Slider* slider, float GameEngine::Components::Animator::* field,
                              float before, float after, const char* undoName)
    {
        slider->SetValueWithoutNotify(after);
        slider->NotifyValueChanging();

        auto* previewed = world->GetComponent<GameEngine::Components::Animator>(handle);
        ASSERT_NE(previewed, nullptr);
        EXPECT_FLOAT_EQ(previewed->*field, after);
        EXPECT_EQ(undo.GetUndoCount(), 0u);

        slider->NotifyValueChanged();
        EXPECT_EQ(undo.GetUndoCount(), 1u);
        EXPECT_STREQ(undo.GetUndoNameAt(undo.GetUndoCount() - 1), undoName);

        undo.Undo();
        auto* undone = world->GetComponent<GameEngine::Components::Animator>(handle);
        ASSERT_NE(undone, nullptr);
        EXPECT_FLOAT_EQ(undone->*field, before);

        undo.Redo();
        auto* redone = world->GetComponent<GameEngine::Components::Animator>(handle);
        ASSERT_NE(redone, nullptr);
        EXPECT_FLOAT_EQ(redone->*field, after);

        undo.Clear();
    };

    exerciseSlider(speedScaleSlider, &GameEngine::Components::Animator::speedScale,
                   initial.speedScale, 2.0f, "Change Animator Speed Scale");
    exerciseSlider(blendTimeSlider, &GameEngine::Components::Animator::blendSeconds,
                   initial.blendSeconds, 1.5f, "Change Animator Blend Time");

    // A committed snapshot remains attached to the world that was edited even
    // after the Inspector binds a replacement world.
    speedScaleSlider->SetValueWithoutNotify(2.5f);
    speedScaleSlider->NotifyValueChanging();
    speedScaleSlider->NotifyValueChanged();
    ASSERT_EQ(undo.GetUndoCount(), 1u);

    World reboundWorld;
    currentWorld = &reboundWorld;
    undo.Undo();
    const auto* undoneAfterRebind =
        world->GetComponent<GameEngine::Components::Animator>(handle);
    ASSERT_NE(undoneAfterRebind, nullptr);
    EXPECT_FLOAT_EQ(undoneAfterRebind->speedScale, 2.0f);
    undo.Clear();

    // If the rebind happens during a drag, the stale commit cancels the active
    // edit and restores its preview in the original world.
    currentWorld = world;
    speedScaleSlider->SetValueWithoutNotify(0.5f);
    speedScaleSlider->NotifyValueChanging();
    const auto* previewBeforeRebind =
        world->GetComponent<GameEngine::Components::Animator>(handle);
    ASSERT_NE(previewBeforeRebind, nullptr);
    EXPECT_FLOAT_EQ(previewBeforeRebind->speedScale, 0.5f);

    currentWorld = &reboundWorld;
    speedScaleSlider->NotifyValueChanged();

    const auto* originalWorldAnimator = world->GetComponent<GameEngine::Components::Animator>(handle);
    ASSERT_NE(originalWorldAnimator, nullptr);
    EXPECT_FLOAT_EQ(originalWorldAnimator->speedScale, 2.0f);
    EXPECT_EQ(undo.GetUndoCount(), 0u);
}

TEST_F(UndoRedoServiceTests, AnimatorInspectorHidesUnevaluatedPlaybackRows)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    GameEngine::RegisterAnimatorInspector();

    Entity entity = world->Create();
    entity.Set(GameEngine::Components::Animator{});
    world->ProcessCommands();

    const EntityHandle handle = entity.GetHandle();
    UIElement root("TestRoot");
    UndoRedoService undo;

    InspectorContext ctx{};
    ctx.Parent = &root;
    ctx.World = world;
    World* currentWorld = world;
    ctx.GetWorld = [&currentWorld]() { return currentWorld; };
    ctx.Entity = handle;
    ctx.Object = world->GetComponentForWrite<GameEngine::Components::Animator>(handle);
    ctx.Undo = &undo;
    ctx.ChangeNotifications = nullptr;

    InspectorFn* inspector =
        InspectorRegistry::Get().TryGetComponentInspector<GameEngine::Components::Animator>();
    ASSERT_NE(inspector, nullptr);
    (*inspector)(ctx);

    std::vector<std::string> labels;
    std::string controllerTooltip;
    auto collect = [&](UIElement* node, const auto& self) -> void
    {
        if (!node)
            return;
        if (auto* label = dynamic_cast<GameEngine::Label*>(node))
        {
            labels.push_back(label->GetText());
            if (label->GetText() == "Controller")
                controllerTooltip = label->GetTooltip();
        }
        for (const auto& child : node->GetChildren())
            self(child.get(), self);
    };
    collect(&root, collect);

    auto hasLabel = [&](const char* text)
    {
        return std::find(labels.begin(), labels.end(), text) != labels.end();
    };

    EXPECT_TRUE(hasLabel("Clip"));
    EXPECT_TRUE(hasLabel("Timeline"));
    EXPECT_TRUE(hasLabel("Controller"));
    EXPECT_TRUE(hasLabel("Loop"));
    EXPECT_TRUE(hasLabel("Active"));
    EXPECT_TRUE(hasLabel("Speed Scale"));
    EXPECT_TRUE(hasLabel("Blend Time"));
    EXPECT_TRUE(hasLabel("Root Node"));
    EXPECT_TRUE(hasLabel("Max Polyphony"));
    EXPECT_TRUE(hasLabel("Preview"));
    EXPECT_TRUE(hasLabel("Auto-play in play mode"));

    EXPECT_FALSE(hasLabel("Current Animation"));
    EXPECT_FALSE(hasLabel("Queued Animation"));
    EXPECT_FALSE(hasLabel("Source"));
    EXPECT_FALSE(hasLabel("Library"));
    EXPECT_FALSE(hasLabel("Library Animation"));
    EXPECT_FALSE(hasLabel("AnimationPlayer"));
    EXPECT_FALSE(hasLabel("AnimationMixer"));
    EXPECT_FALSE(hasLabel("Deterministic"));
    EXPECT_FALSE(hasLabel("Reset on Save"));
    EXPECT_FALSE(hasLabel("Root Motion"));
    EXPECT_FALSE(hasLabel("Apply Root Motion"));
    EXPECT_FALSE(hasLabel("Callback Mode"));

    EXPECT_NE(controllerTooltip.find("not evaluated"), std::string::npos);
}

TEST_F(UndoRedoServiceTests, BoundedComponentSliderCommitsOneUndoableDrag)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    Entity entity = world->Create();
    GameEngine::Components::Animator initial{};
    initial.speedScale = 1.0f;
    entity.Set(initial);
    world->ProcessCommands();

    const EntityHandle handle = entity.GetHandle();
    UIElement root("TestRoot");
    UndoRedoService undo;
    Slider* slider = GameEngine::InspectorDrag::AddComponentFloatSliderRow<
        GameEngine::Components::Animator>(
            &root, "Speed Scale", initial.speedScale, 0.0f, 3.0f,
            world, handle, nullptr, &undo, "Change Animator Speed Scale",
            [](GameEngine::Components::Animator& animator, float value)
            {
                animator.speedScale = value;
            });
    ASSERT_NE(slider, nullptr);

    for (float previewValue : {1.25f, 1.5f, 2.0f})
    {
        slider->SetValueWithoutNotify(previewValue);
        slider->NotifyValueChanging();
        ASSERT_NE(world->GetComponent<GameEngine::Components::Animator>(handle), nullptr);
        EXPECT_FLOAT_EQ(
            world->GetComponent<GameEngine::Components::Animator>(handle)->speedScale,
            previewValue);
        EXPECT_EQ(undo.GetUndoCount(), 0u);
    }
    ASSERT_NE(world->GetComponent<GameEngine::Components::Animator>(handle), nullptr);
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(handle)->speedScale, 2.0f);

    slider->NotifyValueChanged();
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_STREQ(undo.GetUndoNameAt(undo.GetUndoCount() - 1), "Change Animator Speed Scale");

    undo.Undo();
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(handle)->speedScale, 1.0f);
    undo.Redo();
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(handle)->speedScale, 2.0f);
}

TEST_F(UndoRedoServiceTests, ComponentSliderNumberBoxEscapeKeepsEachValueAndAddsNoStep)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    GameEngine::Components::Animator first{};
    first.speedScale = 1.0f;
    GameEngine::Components::Animator second{};
    second.speedScale = 2.0f;
    Entity primary = world->Create();
    Entity secondary = world->Create();
    primary.Set(first);
    secondary.Set(second);
    world->ProcessCommands();

    UIElement root("TestRoot");
    UndoRedoService undo;
    Slider* slider = GameEngine::InspectorDrag::AddComponentFloatSliderRow<GameEngine::Components::Animator>(
        &root, "Speed Scale", first.speedScale, 0.0f, 3.0f, world, primary.GetHandle(), nullptr, &undo,
        "Change Animator Speed Scale",
        [](GameEngine::Components::Animator& animator, float value) { animator.speedScale = value; }, nullptr,
        {secondary.GetHandle()});
    ASSERT_NE(slider, nullptr);
    FloatField* box = nullptr;
    for (const auto& child : slider->GetParent()->GetChildren())
        if (auto* field = dynamic_cast<FloatField*>(child.get()))
            box = field;
    ASSERT_NE(box, nullptr);
    TextInput* editor = nullptr;
    for (const auto& child : box->GetChildren())
        if (auto* input = dynamic_cast<TextInput*>(child.get()))
            editor = input;
    ASSERT_NE(editor, nullptr);

    editor->OnFocusChanged(true);
    editor->OnKey(GameEngine::Input::kKeyCode_A, GameEngine::Input::kModControl, nullptr);
    editor->OnChar(static_cast<unsigned int>('3'));
    editor->OnKey(GameEngine::Input::kKeyCode_Escape, 0, nullptr);

    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(primary.GetHandle())->speedScale, 1.0f);
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(secondary.GetHandle())->speedScale, 2.0f);
    EXPECT_EQ(undo.GetUndoCount(), 0u);
}

TEST_F(UndoRedoServiceTests, ComponentSliderDirectCommitGroupsMultiSelectionUndo)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    GameEngine::Components::Animator initial{};
    initial.speedScale = 1.0f;
    Entity primary = world->Create();
    Entity secondary = world->Create();
    primary.Set(initial);
    secondary.Set(initial);
    world->ProcessCommands();

    UndoRedoService undo;
    auto handlers = GameEngine::InspectorDrag::MakeComponentInteractiveHandlers<
        GameEngine::Components::Animator, float>(
            world,
            primary.GetHandle(),
            nullptr,
            &undo,
            "Change Animator Speed Scale",
            [](GameEngine::Components::Animator& animator, float value)
            {
                animator.speedScale = value;
            },
            {secondary.GetHandle()});

    // Typed values and double-click resets can commit without a preview event.
    handlers.Commit(2.0f);
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(primary.GetHandle())->speedScale, 2.0f);
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(secondary.GetHandle())->speedScale, 2.0f);

    undo.Undo();
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(primary.GetHandle())->speedScale, 1.0f);
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(secondary.GetHandle())->speedScale, 1.0f);
    undo.Redo();
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(primary.GetHandle())->speedScale, 2.0f);
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(secondary.GetHandle())->speedScale, 2.0f);
}

TEST_F(UndoRedoServiceTests, ComponentSliderIgnoresPeersWithoutComponentForUndo)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    GameEngine::Components::Animator initial{};
    initial.speedScale = 1.0f;
    Entity primary = world->Create();
    Entity editablePeer = world->Create();
    Entity peerWithoutAnimator = world->Create();
    primary.Set(initial);
    editablePeer.Set(initial);
    world->ProcessCommands();

    UndoRedoService undo;
    auto handlers = GameEngine::InspectorDrag::MakeComponentInteractiveHandlers<
        GameEngine::Components::Animator, float>(
            world,
            primary.GetHandle(),
            nullptr,
            &undo,
            "Change Animator Speed Scale",
            [](GameEngine::Components::Animator& animator, float value)
            {
                animator.speedScale = value;
            },
            {editablePeer.GetHandle(), peerWithoutAnimator.GetHandle()});

    handlers.Preview(2.0f);
    handlers.Commit(2.0f);

    ASSERT_EQ(undo.GetUndoCount(), 1u);
    ASSERT_NE(world->GetComponent<GameEngine::Components::Animator>(primary.GetHandle()), nullptr);
    ASSERT_NE(world->GetComponent<GameEngine::Components::Animator>(editablePeer.GetHandle()), nullptr);
    EXPECT_EQ(world->GetComponent<GameEngine::Components::Animator>(peerWithoutAnimator.GetHandle()), nullptr);
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(primary.GetHandle())->speedScale, 2.0f);
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(editablePeer.GetHandle())->speedScale, 2.0f);

    undo.Undo();
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(primary.GetHandle())->speedScale, 1.0f);
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(editablePeer.GetHandle())->speedScale, 1.0f);
    EXPECT_EQ(world->GetComponent<GameEngine::Components::Animator>(peerWithoutAnimator.GetHandle()), nullptr);

    undo.Redo();
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(primary.GetHandle())->speedScale, 2.0f);
    EXPECT_FLOAT_EQ(world->GetComponent<GameEngine::Components::Animator>(editablePeer.GetHandle())->speedScale, 2.0f);
    EXPECT_EQ(world->GetComponent<GameEngine::Components::Animator>(peerWithoutAnimator.GetHandle()), nullptr);
}

TEST_F(UndoRedoServiceTests, ComponentSliderDispatchesEachChangeNotificationOnce)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    GameEngine::Components::Animator initial{};
    initial.speedScale = 1.0f;
    Entity entity = world->Create();
    entity.Set(initial);
    world->ProcessCommands();

    const EntityHandle handle = entity.GetHandle();
    UndoRedoService undo;
    GameEngine::Editor::EditorChangeNotifications notifications;
    int previewCount = 0;
    int commitCount = 0;
    int undoRedoCount = 0;
    const auto subscription = notifications.SubscribeComponentChanged(
        [&](const GameEngine::Editor::EditorChangeNotifications::ComponentChangedEvent& event)
        {
            if (event.world != world || event.entity != handle)
                return;
            switch (event.kind)
            {
                case GameEngine::Editor::EditorChangeNotifications::ChangeKind::Preview:
                    ++previewCount;
                    break;
                case GameEngine::Editor::EditorChangeNotifications::ChangeKind::Commit:
                    ++commitCount;
                    break;
                case GameEngine::Editor::EditorChangeNotifications::ChangeKind::UndoRedo:
                    ++undoRedoCount;
                    break;
                case GameEngine::Editor::EditorChangeNotifications::ChangeKind::InspectorRebuild:
                    break;
            }
        });
    ASSERT_TRUE(subscription);

    auto handlers = GameEngine::InspectorDrag::MakeComponentInteractiveHandlers<
        GameEngine::Components::Animator, float>(
            world,
            handle,
            &notifications,
            &undo,
            "Change Animator Speed Scale",
            [](GameEngine::Components::Animator& animator, float value)
            {
                animator.speedScale = value;
            },
            {});

    handlers.Preview(2.0f);
    EXPECT_EQ(previewCount, 1);
    EXPECT_EQ(commitCount, 0);

    handlers.Commit(2.0f);
    EXPECT_EQ(previewCount, 1);
    EXPECT_EQ(commitCount, 1);
    ASSERT_EQ(undo.GetUndoCount(), 1u);

    undo.Undo();
    EXPECT_EQ(undoRedoCount, 1);
    undo.Redo();
    EXPECT_EQ(undoRedoCount, 2);

    // Typed values and double-click resets commit without a preview event.
    handlers.Commit(1.5f);
    EXPECT_EQ(previewCount, 1);
    EXPECT_EQ(commitCount, 2);
}

TEST_F(UndoRedoServiceTests, CreateEntityUndoRedo_PreservesHandle_ForSubsequentTransformRedo)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    world->Clear();

    // Create an entity and apply initial Transform immediately (mirrors editor create path).
    EntityHandle h = world->CreateEntity();
    ASSERT_TRUE(h.IsValid());

    Vector3 startPos(1.0f, 2.0f, 3.0f);
    Quaternion rot(1.0f, 0.0f, 0.0f, 0.0f);
    Vector3 scale(1.0f, 1.0f, 1.0f);
    Transform start = Transform::FromTRS(WorldPosition::FromVector3(startPos),rot, scale);
    world->AddComponentImmediate(h, start);

    // Undo service with two commands: create + transform edit.
    UndoRedoService svc;

    // Create command that destroys/revives the same handle.
    class CreateCmd final : public GameEngine::Editor::IEditorCommand
    {
    public:
        CreateCmd(World* w, EntityHandle e, Transform t) : m_World(w), m_Entity(e), m_Transform(t) {}
        const char* GetName() const override { return "Create Empty Entity"; }
        void Do() override { Redo(); }
        void Undo() override
        {
            if (m_World) m_World->DestroyEntityImmediatePreserveHandle(m_Entity);
        }
        void Redo() override
        {
            if (!m_World) return;
            if (!m_World->ReviveEntityImmediatePreserveHandle(m_Entity)) return;
            m_World->AddComponentImmediate(m_Entity, m_Transform);
        }
    private:
        World* m_World = nullptr;
        EntityHandle m_Entity{};
        Transform m_Transform{};
    };

    svc.CommitAlreadyApplied(std::make_unique<CreateCmd>(world, h, start));

    // Transform snapshot edit on the created entity.
    const UndoRedoService::SnapshotTarget target = MakeTransformTarget(world, h);

    Vector3 endPos(4.0f, -1.0f, 0.25f);
    Transform end = Transform::FromTRS(WorldPosition::FromVector3(endPos),rot, scale);

    auto edit = svc.BeginInteractiveEdit("Transform Translate", target);
    ASSERT_TRUE((bool)edit);
    edit.Preview([&]()
                 {
                     world->AddComponentImmediate(h, end);
                 });
    edit.Commit();

    EXPECT_TRUE(svc.CanUndo());
    EXPECT_EQ(svc.GetUndoCount(), 2u);

    // Undo transform
    svc.Undo();
    EXPECT_TRUE(world->IsValid(h));
    {
        auto* t = world->GetComponent<Transform>(h);
        ASSERT_NE(t, nullptr);
        Vector3 p =t->GetPosition() - WorldPosition{};
        EXPECT_NEAR(p.x, startPos.x, 1.0e-5f);
        EXPECT_NEAR(p.y, startPos.y, 1.0e-5f);
        EXPECT_NEAR(p.z, startPos.z, 1.0e-5f);
    }

    // Undo create -> entity should no longer be valid
    svc.Undo();
    EXPECT_FALSE(world->IsValid(h));

    // Redo create -> entity should be revived with initial transform
    svc.Redo();
    EXPECT_TRUE(world->IsValid(h));
    {
        auto* t = world->GetComponent<Transform>(h);
        ASSERT_NE(t, nullptr);
        Vector3 p =t->GetPosition() - WorldPosition{};
        EXPECT_NEAR(p.x, startPos.x, 1.0e-5f);
        EXPECT_NEAR(p.y, startPos.y, 1.0e-5f);
        EXPECT_NEAR(p.z, startPos.z, 1.0e-5f);
    }

    // Redo transform -> should still apply to the same handle after revive
    svc.Redo();
    EXPECT_TRUE(world->IsValid(h));
    {
        auto* t = world->GetComponent<Transform>(h);
        ASSERT_NE(t, nullptr);
        Vector3 p =t->GetPosition() - WorldPosition{};
        EXPECT_NEAR(p.x, endPos.x, 1.0e-5f);
        EXPECT_NEAR(p.y, endPos.y, 1.0e-5f);
        EXPECT_NEAR(p.z, endPos.z, 1.0e-5f);
    }
}

TEST_F(UndoRedoServiceTests, CreateAsEmptyParent_PreservesChildWorldMatrix_UndoRedo)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    world->Clear();

    // Create a parent with a non-trivial local transform.
    EntityHandle parent = world->CreateEntity();
    ASSERT_TRUE(parent.IsValid());
    Transform parentT = Transform::FromTRS(WorldPosition{3.0, 1.0, -2.0},Quaternion{}, Vector3(2.0f, 1.0f, 0.5f));
    world->AddComponentImmediate(parent, parentT);

    // Create a child with a non-trivial local transform under the parent.
    EntityHandle child = world->CreateEntity();
    ASSERT_TRUE(child.IsValid());
    Transform childLocal = Transform::FromTRS(WorldPosition{-1.0, 0.5, 2.0},Quaternion{}, Vector3(1.0f, 2.0f, 1.0f));
    world->AddComponentImmediate(child, childLocal);
    world->AddComponentImmediate(child, Parent{parent});

    const std::array<float, 16> worldBefore = ComputeWorldMatrix(world, child);

    UndoRedoService svc;

    // Apply the same algorithm as HierarchyPanel's "Create/As Empty Parent" and commit to undo stack.
    EntityHandle newParent = world->CreateEntity();
    ASSERT_TRUE(newParent.IsValid());

    // Capture originals for undo
    Transform childTransformBefore = childLocal;
    Parent childParentBefore{parent};
    bool childHadParent = true;

    // Do: insert parent between old parent and child; newParent takes child's local; child becomes identity.
    world->AddComponentImmediate(newParent, childTransformBefore);
    world->AddComponentImmediate(newParent, childParentBefore);
    world->AddComponentImmediate(child, Parent{newParent});
    Transform identity{};
    identity.SetIdentity();
    world->AddComponentImmediate(child, identity);

    class InsertParentCmd final : public GameEngine::Editor::IEditorCommand
    {
    public:
        InsertParentCmd(World* w, EntityHandle c, EntityHandle np, bool hadParent, Parent beforeParent, Transform beforeXf)
            : m_World(w), m_Child(c), m_NewParent(np), m_HadParent(hadParent), m_BeforeParent(beforeParent), m_BeforeXf(beforeXf) {}
        const char* GetName() const override { return "Create Empty Parent"; }
        void Do() override { Redo(); }
        void Undo() override
        {
            if (!m_World) return;
            // Restore child first.
            m_World->AddComponentImmediate(m_Child, m_BeforeXf);
            if (m_HadParent) m_World->AddComponentImmediate(m_Child, m_BeforeParent);
            else m_World->RemoveComponentImmediate<Parent>(m_Child);
            m_World->DestroyEntityImmediatePreserveHandle(m_NewParent);
        }
        void Redo() override
        {
            if (!m_World) return;
            if (!m_World->ReviveEntityImmediatePreserveHandle(m_NewParent)) return;
            m_World->AddComponentImmediate(m_NewParent, m_BeforeXf);
            if (m_HadParent) m_World->AddComponentImmediate(m_NewParent, m_BeforeParent);
            else m_World->RemoveComponentImmediate<Parent>(m_NewParent);
            m_World->AddComponentImmediate(m_Child, Parent{m_NewParent});
            Transform id{}; id.SetIdentity();
            m_World->AddComponentImmediate(m_Child, id);
        }
    private:
        World* m_World = nullptr;
        EntityHandle m_Child{};
        EntityHandle m_NewParent{};
        bool m_HadParent = false;
        Parent m_BeforeParent{};
        Transform m_BeforeXf{};
    };

    svc.CommitAlreadyApplied(std::make_unique<InsertParentCmd>(world, child, newParent, childHadParent, childParentBefore, childTransformBefore));

    // After insertion, child's world matrix should be unchanged.
    const std::array<float, 16> worldAfter = ComputeWorldMatrix(world, child);
    ExpectMat4Near(worldAfter, worldBefore);

    // Undo insertion: world matrix should still match the original.
    svc.Undo();
    EXPECT_TRUE(world->IsValid(child));
    const std::array<float, 16> worldUndo = ComputeWorldMatrix(world, child);
    ExpectMat4Near(worldUndo, worldBefore);

    // Redo insertion: world matrix should still match the original.
    svc.Redo();
    EXPECT_TRUE(world->IsValid(child));
    const std::array<float, 16> worldRedo = ComputeWorldMatrix(world, child);
    ExpectMat4Near(worldRedo, worldBefore);
}

class NoOpCommand final : public GameEngine::Editor::IEditorCommand
{
public:
    const char* GetName() const override { return "NoOp"; }
    void Do() override {}
    void Undo() override {}
};

// Play mode detaches the edit history on enter and re-attaches it on exit; the
// History panel and get_undo_stack read the timestamps after that round trip.
TEST_F(UndoRedoServiceTests, DetachAttachHistoryPreservesUndoTimestamps)
{
    UndoRedoService svc;
    svc.Execute(std::make_unique<NoOpCommand>());
    svc.Execute(std::make_unique<NoOpCommand>());
    ASSERT_EQ(svc.GetUndoCount(), 2u);

    const auto first = svc.GetUndoTimestampAt(0);
    const auto second = svc.GetUndoTimestampAt(1);
    ASSERT_NE(first, std::chrono::system_clock::time_point{});
    ASSERT_NE(second, std::chrono::system_clock::time_point{});

    UndoRedoService::History history = svc.DetachHistory();
    EXPECT_EQ(svc.GetUndoCount(), 0u);
    svc.AttachHistory(std::move(history));

    ASSERT_EQ(svc.GetUndoCount(), 2u);
    EXPECT_EQ(svc.GetUndoTimestampAt(0), first);
    EXPECT_EQ(svc.GetUndoTimestampAt(1), second);
}

// A step's id travels with it: undone, redone, and through play mode's detach, on either
// stack; the AI Assistant's ledger names its steps by these ids.
TEST_F(UndoRedoServiceTests, AnEntryKeepsItsIdThroughUndoRedoAndDetach)
{
    UndoRedoService svc;
    svc.Execute(std::make_unique<NoOpCommand>());
    svc.Execute(std::make_unique<NoOpCommand>());
    const std::uint64_t first = svc.GetUndoEntryIdAt(0);
    const std::uint64_t second = svc.GetUndoEntryIdAt(1);
    ASSERT_NE(first, 0u);
    ASSERT_NE(second, 0u);
    ASSERT_NE(first, second);

    svc.Undo();
    EXPECT_EQ(svc.GetRedoEntryIdAt(0), second);
    svc.Redo();
    EXPECT_EQ(svc.GetUndoEntryIdAt(1), second);

    svc.Undo();
    svc.AttachHistory(svc.DetachHistory());
    EXPECT_EQ(svc.GetUndoEntryIdAt(0), first);
    EXPECT_EQ(svc.GetRedoEntryIdAt(0), second);
    svc.Redo();
    EXPECT_EQ(svc.GetUndoEntryIdAt(1), second);

    svc.Undo();
    svc.Execute(std::make_unique<NoOpCommand>());
    EXPECT_NE(svc.GetUndoEntryIdAt(1), second) << "an id is never reused";
}

TEST_F(UndoRedoServiceTests, TrimmingTheHistoryDropsTheOldestIds)
{
    UndoRedoService svc(UndoRedoService::Config{2});
    svc.Execute(std::make_unique<NoOpCommand>());
    svc.Execute(std::make_unique<NoOpCommand>());
    const std::uint64_t second = svc.GetUndoEntryIdAt(1);
    svc.Execute(std::make_unique<NoOpCommand>());

    ASSERT_EQ(svc.GetUndoCount(), 2u);
    EXPECT_EQ(svc.GetUndoEntryIdAt(0), second);
    EXPECT_GT(svc.GetUndoEntryIdAt(1), second);
}

// A step outlives the UI that recorded it, so a target takes plain functions of a state it copies:
// a callable that captures (a section's `this`) does not construct one.
TEST_F(UndoRedoServiceTests, ASnapshotTargetTakesPlainFunctionsOfItsStateAndRefusesACapturingCallable)
{
    int* captured = nullptr;
    const auto capturing = [captured](int* const&, Snapshot&) { return captured != nullptr; };
    const auto plain = [](int* const&, Snapshot&) { return true; };
    using ApplyFn = bool (*)(int* const&, const Snapshot&);
    static_assert(std::is_constructible_v<UndoRedoService::SnapshotTarget, int*, decltype(plain), ApplyFn>);
    static_assert(!std::is_constructible_v<UndoRedoService::SnapshotTarget, int*, decltype(capturing), ApplyFn>);

    int value = 0;
    UndoRedoService svc;
    UndoRedoService::InteractiveEdit edit = svc.BeginInteractiveEdit("Value", MakeIntTarget(value));
    edit.Preview([&value]() { value = 3; });
    edit.Commit();
    svc.Undo();
    EXPECT_EQ(value, 0);
    svc.Redo();
    EXPECT_EQ(value, 3);
}

// A step outlives the element that recorded it: while the element lives, undo and redo write it;
// once it is gone, they do nothing to it and still move the step between the two stacks.
TEST_F(UndoRedoServiceTests, AStepWhoseElementIsDestroyedUndoesAndRedoesWithoutTouchingIt)
{
    UndoRedoService svc;
    auto element = std::make_unique<UIElement>();
    element->SetId("before");
    {
        UndoRedoService::InteractiveEdit edit = svc.BeginInteractiveEdit(
            "Rename", UndoRedoService::SnapshotTarget(UIElement::MakeWeakRef(element.get()), &CaptureElementId,
                                                      &ApplyElementId));
        edit.Preview([&element]() { element->SetId("after"); });
        edit.Commit();
    }
    ASSERT_EQ(svc.GetUndoCount(), 1u);
    svc.Undo();
    EXPECT_EQ(element->GetId(), "before");
    svc.Redo();
    EXPECT_EQ(element->GetId(), "after");
    element.reset();

    svc.Undo();
    EXPECT_EQ(svc.GetUndoCount(), 0u);
    EXPECT_EQ(svc.GetRedoCount(), 1u);
    svc.Redo();
    EXPECT_EQ(svc.GetUndoCount(), 1u);
    EXPECT_EQ(svc.GetRedoCount(), 0u);
}

TEST_F(UndoRedoServiceTests, AnInteractiveEditIsOpenUntilItCommitsCancelsOrIsDestroyed)
{
    UndoRedoService svc;
    int value = 0;
    const UndoRedoService::SnapshotTarget target = MakeIntTarget(value);
    EXPECT_FALSE(svc.HasOpenInteractiveEdit());

    UndoRedoService::InteractiveEdit committed = svc.BeginInteractiveEdit("Drag", target);
    EXPECT_TRUE(svc.HasOpenInteractiveEdit());
    UndoRedoService::InteractiveEdit moved = std::move(committed);
    EXPECT_TRUE(svc.HasOpenInteractiveEdit());
    value = 1;
    moved.Commit();
    EXPECT_FALSE(svc.HasOpenInteractiveEdit());

    UndoRedoService::InteractiveEdit cancelled = svc.BeginInteractiveEdit("Drag", target);
    cancelled.Cancel();
    EXPECT_FALSE(svc.HasOpenInteractiveEdit());

    {
        UndoRedoService::InteractiveEdit dropped = svc.BeginInteractiveEdit("Drag", target);
        EXPECT_TRUE(svc.HasOpenInteractiveEdit());
    }
    EXPECT_FALSE(svc.HasOpenInteractiveEdit());
}

} // namespace

TEST_F(UndoRedoServiceTests, MultiTargetRestoreValidatesBeforeAnyWrite)
{
    World* world = GetWorld();
    const auto first = world->CreateEntity();
    const auto second = world->CreateEntity();
    world->AddComponentImmediate(first, Transform::FromTRS({1.0f, 0.0f, 0.0f}, Quaternion::Identity(), {1.0f, 1.0f, 1.0f}));
    world->AddComponentImmediate(second, Transform::FromTRS({2.0f, 0.0f, 0.0f}, Quaternion::Identity(), {1.0f, 1.0f, 1.0f}));
    auto target = GameEngine::Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
        world, {first, second}, GameEngine::ECS::GetComponentTypeId<Transform>(), nullptr);
    UndoRedoService::SnapshotTarget::Snapshot before;
    ASSERT_TRUE(target.Capture(before));
    world->AddComponentImmediate(first, Transform::FromTRS({10.0f, 0.0f, 0.0f}, Quaternion::Identity(), {1.0f, 1.0f, 1.0f}));
    before.pop_back();
    EXPECT_FALSE(target.Apply(before));
    EXPECT_DOUBLE_EQ(world->GetComponent<Transform>(first)->GetPosition().X, 10.0);
}

TEST_F(UndoRedoServiceTests, ScenePreviewsAreDirtyAndUndoToTheSavedStateIsClean)
{
    World* world = GetWorld();
    const auto entity = world->CreateEntity();
    world->AddComponentImmediate(entity, Transform{});
    UndoRedoService history;
    GameEngine::Editor::EditorChangeNotifications notifications;
    GameEngine::Editor::SceneDocumentManager document;
    document.SetWorld(world);
    document.SetUndoRedoService(&history);
    document.SetChangeNotifications(&notifications);
    document.MarkClean();
    auto target = GameEngine::Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
        world, {entity}, GameEngine::ECS::GetComponentTypeId<Transform>(), &notifications);
    auto edit = history.BeginInteractiveEdit("Position", target);
    edit.Preview([world, entity]
    {
        world->AddComponentImmediate(entity, Transform::FromTRS({3.0f, 0.0f, 0.0f}, Quaternion::Identity(), {1.0f, 1.0f, 1.0f}));
    });
    EXPECT_TRUE(document.IsDirty());
    EXPECT_TRUE(history.GetHistoryNodes().empty());
    edit.Commit();
    history.Undo();
    EXPECT_FALSE(document.IsDirty());
    history.Redo();
    EXPECT_TRUE(document.IsDirty());
}

TEST_F(UndoRedoServiceTests, ColorPickerEditsTheFixedSelectionAsOneUndoStep)
{
    using namespace GameEngine;
    using ColorComponent = Components::TerrainColorEffect;
    World* world = GetWorld();
    const auto primary = world->CreateEntity();
    const auto secondary = world->CreateEntity();
    ColorComponent first{};
    first.Color = ColorLinear(0.1f, 0.2f, 0.3f, 0.25f);
    ColorComponent second{};
    second.Color = ColorLinear(0.4f, 0.5f, 0.6f, 0.75f);
    world->AddComponentImmediate(primary, first);
    world->AddComponentImmediate(secondary, second);
    UndoRedoService history;
    ColorPickerCallbacks callbacks;
    auto binding = std::make_shared<InspectorUI::ComponentColorBinding<ColorComponent>>();
    binding->World = world;
    binding->Entity = primary;
    binding->AdditionalEntities = {secondary};
    binding->Undo = &history;
    binding->Color = &ColorComponent::Color;
    binding->ChangeLabel = "Terrain color";
    binding->OpenPicker = [&callbacks](std::uint32_t, float, ColorPickerCallbacks opened)
    {
        callbacks = std::move(opened);
    };
    InspectorUI::OpenComponentColorPicker(binding);
    ASSERT_TRUE(static_cast<bool>(callbacks.onValueChanging));
    callbacks.onValueChanging(0xff88aa44u, 1.0f);
    callbacks.onApply(0xff88aa44u, 1.0f);
    EXPECT_FLOAT_EQ(world->GetComponent<ColorComponent>(primary)->Color.r,
                    world->GetComponent<ColorComponent>(secondary)->Color.r);
    EXPECT_FLOAT_EQ(world->GetComponent<ColorComponent>(primary)->Color.a, 0.25f);
    EXPECT_FLOAT_EQ(world->GetComponent<ColorComponent>(secondary)->Color.a, 0.75f);
    EXPECT_EQ(history.GetHistoryNodes().size(), 1u);
    history.Undo();
    EXPECT_FLOAT_EQ(world->GetComponent<ColorComponent>(primary)->Color.r, first.Color.r);
    EXPECT_FLOAT_EQ(world->GetComponent<ColorComponent>(secondary)->Color.r, second.Color.r);
    EXPECT_EQ(history.GetHistoryNodes().size(), 1u);
}

TEST_F(UndoRedoServiceTests, HistoryPanelKeepsRevisionsInsideItsScrollViewport)
{
    using namespace GameEngine;
    Editor::UndoRedoService undo;
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    UIElement* list = panel.FindById(HashStringId("HistoryList"));
    ASSERT_NE(list, nullptr);
    ASSERT_NE(list->GetParent(), nullptr);
    EXPECT_TRUE(list->GetParent()->HasClass("scroll-content"));
    UIElement* start = list->FindById(HashStringId("HistoryNode0"));
    ASSERT_NE(start, nullptr);
    auto* startTitle = dynamic_cast<Label*>(start->FindById(HashStringId("HistoryTitle")));
    ASSERT_NE(startTitle, nullptr);
    EXPECT_EQ(startTitle->GetText(), "Starting state");
    EXPECT_NE(list->FindById(HashStringId("HistoryEmpty")), nullptr) << "an empty history says what appears here";
    undo.Execute(std::make_unique<NoOpCommand>());
    EXPECT_EQ(list->FindById(HashStringId("HistoryEmpty")), nullptr);
}

TEST_F(UndoRedoServiceTests, DetachedHistoryPanelDoesNotAccumulateRowsDuringEvents)
{
    using namespace GameEngine;
    UndoHistoryPanel panel;
    UIElement* list = panel.FindById(HashStringId("HistoryList"));
    ASSERT_NE(list, nullptr);
    ASSERT_EQ(list->GetChildren().size(), 0u);
    Editor::UndoRedoService undo;
    panel.SetUndoRedoService(&undo);
    // The starting state and the empty history's hint.
    ASSERT_EQ(list->GetChildren().size(), 2u);
    UIElement source;
    source.RegisterEventHandler(kEventButtonClick, [&panel](UIEvent&)
    {
        panel.Rebuild();
        panel.Rebuild();
    });
    UIElement::SetInEventDispatch(true);
    SendMouse(source, kEventButtonClick);
    UIElement::SetInEventDispatch(false);
    EXPECT_EQ(list->GetChildren().size(), 2u);
}

namespace
{
// Clicks a history row inside event dispatch, as the editor's pointer does. The panel does not rebuild
// inside the row's own click handler, so the row stays alive; the test then rebuilds the panel.
void ClickRowInDispatch(GameEngine::Button& row)
{
    GameEngine::UIElement::SetInEventDispatch(true);
    row.TriggerClick();
    GameEngine::UIElement::SetInEventDispatch(false);
}

GameEngine::UIElement* FindHistoryBranches(GameEngine::UIElement& row)
{
    for (const auto& child : row.GetChildren())
    {
        if (child->HasClass("history-branches"))
            return child.get();
    }
    return nullptr;
}

GameEngine::UIElement* FindHistoryMark(GameEngine::UIElement& row)
{
    GameEngine::UIElement* gutter = FindHistoryBranches(row);
    if (!gutter)
        return nullptr;
    for (const auto& lane : gutter->GetChildren())
        for (const auto& part : lane->GetChildren())
            if (part->HasClass("history-node-mark"))
                return part.get();
    return nullptr;
}

// The column of the row's gutter that holds its step mark; -1 for none.
int MarkColumn(GameEngine::UIElement& row)
{
    GameEngine::UIElement* gutter = FindHistoryBranches(row);
    if (!gutter)
        return -1;
    const auto& lanes = gutter->GetChildren();
    for (std::size_t lane = 0; lane < lanes.size(); ++lane)
        for (const auto& part : lanes[lane]->GetChildren())
            if (part->HasClass("history-node-mark"))
                return static_cast<int>(lane);
    return -1;
}
}

TEST_F(UndoRedoServiceTests, HistoryPanelKeepsLongLinearChainsInOneLane)
{
    using namespace GameEngine;
    UndoRedoService undo;
    constexpr int kChainLength = 128;
    for (int action = 0; action < kChainLength; ++action)
        undo.Execute(std::make_unique<NoOpCommand>());
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    UIElement* list = panel.FindById(HashStringId("HistoryList"));
    ASSERT_NE(list, nullptr);
    ASSERT_EQ(list->GetChildren().size(), kChainLength + 1u);
    for (const auto& row : list->GetChildren())
    {
        auto* button = dynamic_cast<Button*>(row.get());
        ASSERT_NE(button, nullptr);
        EXPECT_TRUE(button->GetText().empty());
        auto* title = dynamic_cast<Label*>(row->FindById(HashStringId("HistoryTitle")));
        ASSERT_NE(title, nullptr);
        EXPECT_FALSE(title->GetText().empty());
        auto* gutter = FindHistoryBranches(*row);
        ASSERT_NE(gutter, nullptr);
        EXPECT_EQ(gutter->GetChildren().size(), 1u);
    }
}

TEST_F(UndoRedoServiceTests, HistoryPanelCarriesAncestorGuidesThroughNestedBranches)
{
    using namespace GameEngine;
    UndoRedoService undo;
    undo.Execute(std::make_unique<NoOpCommand>()); // 1: shared ancestor
    undo.Execute(std::make_unique<NoOpCommand>()); // 2: first branch
    undo.Execute(std::make_unique<NoOpCommand>()); // 3: nested branch
    undo.Undo();
    undo.Execute(std::make_unique<NoOpCommand>()); // 4: nested sibling
    undo.Execute(std::make_unique<NoOpCommand>()); // 5: sibling continuation
    ASSERT_TRUE(undo.Checkout(1));
    undo.Execute(std::make_unique<NoOpCommand>()); // 6: final outer branch
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    UIElement* list = panel.FindById(HashStringId("HistoryList"));
    ASSERT_NE(list, nullptr);
    const std::uint64_t expectedOrder[] = {0, 1, 2, 3, 4, 5, 6};
    ASSERT_EQ(list->GetChildren().size(), std::size(expectedOrder));
    for (std::size_t index = 0; index < std::size(expectedOrder); ++index)
        EXPECT_EQ(list->GetChildren()[index]->GetId(), "HistoryNode" + std::to_string(expectedOrder[index]));

    // Step 1 forks to 2 and 6, step 2 forks to 3 and 4: a first child continues its parent's column,
    // and each later branch takes the next free column, so 6 is in column 1 and 4 in column 2.
    const std::pair<std::uint64_t, int> expectedColumns[] = {{1, 0}, {2, 0}, {3, 0}, {4, 2}, {5, 2}, {6, 1}};
    for (const auto& [id, column] : expectedColumns)
    {
        UIElement* row = panel.FindById(HashStringId("HistoryNode" + std::to_string(id)));
        ASSERT_NE(row, nullptr);
        EXPECT_EQ(MarkColumn(*row), column) << "step id " << id;
    }
    // Row 3 carries the lines of both pending branches down columns 1 and 2.
    UIElement* nested = panel.FindById(HashStringId("HistoryNode3"));
    ASSERT_NE(nested, nullptr);
    auto* nestedBranches = FindHistoryBranches(*nested);
    ASSERT_NE(nestedBranches, nullptr);
    ASSERT_EQ(nestedBranches->GetChildren().size(), 3u);
    EXPECT_EQ(nestedBranches->GetChildren()[1]->GetChildren().size(), 2u);
    EXPECT_EQ(nestedBranches->GetChildren()[2]->GetChildren().size(), 2u);
    // Row 2's connector to step 4 crosses step 6's line in column 1: the line has a gap there, and the
    // connector stays solid, because a dashed line means a pending step.
    UIElement* fork = panel.FindById(HashStringId("HistoryNode2"));
    ASSERT_NE(fork, nullptr);
    UIElement* crossed = FindHistoryBranches(*fork)->GetChildren()[1].get();
    int lineGaps = 0;
    int connectorGaps = 0;
    for (const auto& part : crossed->GetChildren())
    {
        lineGaps += part->HasClass("history-line-up-crossed") || part->HasClass("history-line-down-crossed");
        connectorGaps += part->HasClass("history-line-left-crossed") || part->HasClass("history-line-right-crossed");
    }
    EXPECT_EQ(lineGaps, 2);
    EXPECT_EQ(connectorGaps, 0);
}

TEST_F(UndoRedoServiceTests, HistoryPanelMarksTheCurrentRevisionAfterSwitchingBranches)
{
    using namespace GameEngine;
    UndoRedoService undo;
    undo.Execute(std::make_unique<NoOpCommand>());
    undo.Undo();
    undo.Execute(std::make_unique<NoOpCommand>());
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    auto* first = dynamic_cast<Button*>(panel.FindById(HashStringId("HistoryNode1")));
    ASSERT_NE(first, nullptr);
    ClickRowInDispatch(*first);
    panel.Rebuild();
    EXPECT_EQ(undo.GetCurrentNodeId(), 1u);
    UIElement* current = panel.FindById(HashStringId("HistoryNode1"));
    ASSERT_NE(current, nullptr);
    EXPECT_TRUE(current->HasClass("history-current"));
    auto* badge = dynamic_cast<Label*>(panel.FindById(HashStringId("HistoryCurrent")));
    ASSERT_NE(badge, nullptr);
    EXPECT_EQ(badge->GetText(), "Current");
    EXPECT_EQ(badge->GetParent(), current);
    UIElement* other = panel.FindById(HashStringId("HistoryNode2"));
    ASSERT_NE(other, nullptr);
    EXPECT_FALSE(other->HasClass("history-current"));
}

TEST_F(UndoRedoServiceTests, HistoryRowsShowOriginalTransformValuesAcrossBranches)
{
    using namespace GameEngine;
    World* world = GetWorld();
    const auto entity = world->CreateEntity();
    world->AddComponentImmediate(entity, Transform{});
    UndoRedoService undo;
    auto target = Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
        world, {entity}, ECS::GetComponentTypeId<Transform>(), nullptr);
    auto edit = undo.BeginInteractiveEdit("Move", target);
    edit.Preview([world, entity] { world->GetComponentForWrite<Transform>(entity)->Translate(2.0f, 3.0f, 4.0f); });
    edit.Commit();
    undo.CommitPendingEdit();
    undo.Undo();
    auto branch = undo.BeginInteractiveEdit("Move", target);
    branch.Preview([world, entity] { world->GetComponentForWrite<Transform>(entity)->Translate(8.0f, 0.0f, 0.0f); });
    branch.Commit();
    undo.CommitPendingEdit();
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    auto* first = panel.FindById(HashStringId("HistoryNode1"));
    auto* second = panel.FindById(HashStringId("HistoryNode2"));
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    auto* firstDetails = dynamic_cast<Label*>(first->FindById(HashStringId("HistoryDetails")));
    auto* secondDetails = dynamic_cast<Label*>(second->FindById(HashStringId("HistoryDetails")));
    ASSERT_NE(firstDetails, nullptr);
    ASSERT_NE(secondDetails, nullptr);
    EXPECT_EQ(firstDetails->GetText(), "Position: (0, 0, 0) -> (2, 3, 4)");
    EXPECT_EQ(secondDetails->GetText(), "Position: (0, 0, 0) -> (8, 0, 0)");
    ASSERT_TRUE(undo.Checkout(1));
    EXPECT_EQ(undo.GetHistoryNodes()[1].GetDescription(), "Position: (0, 0, 0) -> (8, 0, 0)");
}

TEST_F(UndoRedoServiceTests, HistoryDescribesNamesAndReflectedColorsAndToggles)
{
    using namespace GameEngine;
    World* world = GetWorld();
    const auto entity = world->CreateEntity();
    Components::Name name{};
    std::memcpy(name.value, "Cube", 5);
    world->AddComponentImmediate(entity, name);
    world->AddComponentImmediate(entity, Components::Light{});
    UndoRedoService undo;
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(*world, entity, &undo, nullptr, "Rename Entity", [&]
    {
        Components::Name renamed{};
        std::memcpy(renamed.value, "Key Light", 10);
        world->AddComponentImmediate(entity, renamed);
        return true;
    }));
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(*world, entity, &undo, nullptr, "Light", [&]
    {
        auto* light = world->GetComponentForWrite<Components::Light>(entity);
        light->Color[0] = 0.5f;
        light->CastsShadows = true;
        return true;
    }));
    ASSERT_EQ(undo.GetHistoryNodes().size(), 2u);
    EXPECT_EQ(undo.GetHistoryNodes()[0].GetDescription(), "Name: \"Cube\" -> \"Key Light\"");
    const std::string details = undo.GetHistoryNodes()[1].GetDescription();
    EXPECT_NE(details.find("Color: (1, 1, 1) -> (0.5, 1, 1)"), std::string::npos);
    EXPECT_NE(details.find("Casts Shadows: false -> true"), std::string::npos);
    EXPECT_EQ(details.find("Intensity"), std::string::npos);
    undo.Undo();
    undo.Undo();
    EXPECT_EQ(undo.GetHistoryNodes()[1].GetDescription(), details);
}

TEST_F(UndoRedoServiceTests, HistoryDescriptionsDistinguishSelectedEntitiesAndValidatePayloads)
{
    using namespace GameEngine;
    World* world = GetWorld();
    const auto first = world->CreateEntity();
    const auto second = world->CreateEntity();
    world->AddComponentImmediate(first, Transform{});
    world->AddComponentImmediate(second, Transform::FromTRS({4, 0, 0}, Quaternion::Identity(), {1, 1, 1}));
    auto target = Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
        world, {first, second}, ECS::GetComponentTypeId<Transform>(), nullptr);
    UndoRedoService::SnapshotTarget::Snapshot before;
    UndoRedoService::SnapshotTarget::Snapshot after;
    ASSERT_TRUE(target.Capture(before));
    world->GetComponentForWrite<Transform>(first)->Translate(2, 0, 0);
    world->GetComponentForWrite<Transform>(second)->Translate(2, 0, 0);
    ASSERT_TRUE(target.Capture(after));
    const std::string details = target.Describe(before, after);
    EXPECT_NE(details.find(Editor::EntityIdLabel(first) + ": Position: (0, 0, 0) -> (2, 0, 0)"), std::string::npos)
        << details;
    EXPECT_NE(details.find(Editor::EntityIdLabel(second) + ": Position: (4, 0, 0) -> (6, 0, 0)"), std::string::npos)
        << details;
    after.pop_back();
    EXPECT_TRUE(target.Describe(before, after).empty());
}

TEST_F(UndoRedoServiceTests, HistoryFormatsMaterialPropertiesAndIgnoresUnchangedValues)
{
    using GameEngine::Editor::HistoryValueFormatter;
    const std::string before = R"({"schemaVersion":3,"materialName":"Paint","properties":{"baseColor":[1,1,1,1],"roughness":0.5}})";
    const std::string after = R"({"schemaVersion":3,"materialName":"Paint","properties":{"baseColor":[0.5,0.25,1,1],"roughness":0.5}})";
    const auto bytes = [](const std::string& text)
    {
        return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    };
    EXPECT_EQ(HistoryValueFormatter::DescribeMaterial(bytes(before), bytes(after), "Paint.material"),
        "Value.Properties.Base Color: (1, 1, 1, 1) -> (0.5, 0.25, 1, 1)");
    EXPECT_TRUE(HistoryValueFormatter::DescribeMaterial(bytes(before), bytes(before), "Paint.material").empty());
    const std::string invalid = "not JSON";
    EXPECT_TRUE(HistoryValueFormatter::DescribeMaterial(bytes(invalid), bytes(after), "Paint.material").empty());
}

TEST_F(UndoRedoServiceTests, HistoryShowsAHeldDragAsPendingAndItsValuesOnceReleased)
{
    using namespace GameEngine;
    World* world = GetWorld();
    const auto entity = world->CreateEntity();
    world->AddComponentImmediate(entity, Transform{});
    UndoRedoService undo;
    auto target = Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
        world, {entity}, ECS::GetComponentTypeId<Transform>(), nullptr);
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    auto edit = undo.BeginInteractiveEdit("Move", target);
    edit.Preview([world, entity] { world->GetComponentForWrite<Transform>(entity)->Translate(2, 0, 0); });
    UIElement* pending = panel.FindById(HashStringId("HistoryPending"));
    ASSERT_NE(pending, nullptr);
    auto* pendingTitle = dynamic_cast<Label*>(pending->FindById(HashStringId("HistoryTitle")));
    auto* pendingNumber = dynamic_cast<Label*>(pending->FindById(HashStringId("HistoryIndex")));
    ASSERT_NE(pendingTitle, nullptr);
    ASSERT_NE(pendingNumber, nullptr);
    EXPECT_NE(FindHistoryMark(*pending), nullptr) << "the pending row has the node of the step it becomes";
    const std::string pendingText = pendingTitle->GetText();
    const std::string pendingNumberText = pendingNumber->GetText();
    EXPECT_TRUE(undo.GetHistoryNodes().empty());
    edit.Commit();
    EXPECT_EQ(panel.FindById(HashStringId("HistoryPending")), nullptr);
    auto* revision = panel.FindById(HashStringId("HistoryNode1"));
    ASSERT_NE(revision, nullptr);
    auto* details = dynamic_cast<Label*>(revision->FindById(HashStringId("HistoryDetails")));
    ASSERT_NE(details, nullptr);
    EXPECT_EQ(details->GetText(), "Position: (0, 0, 0) -> (2, 0, 0)");
    auto* title = dynamic_cast<Label*>(revision->FindById(HashStringId("HistoryTitle")));
    auto* number = dynamic_cast<Label*>(revision->FindById(HashStringId("HistoryIndex")));
    ASSERT_NE(title, nullptr);
    ASSERT_NE(number, nullptr);
    EXPECT_EQ(pendingText, title->GetText() + " (pending)") << "the pending row names what the step will";
    EXPECT_EQ(pendingNumberText, number->GetText());

    // In the editor a held drag previews inside pointer dispatch: the panel queues its rebuild and
    // shows the pending row directly after the current step once the queue drains.
    UIManager ui{nullptr};
    auto root = std::make_unique<Mount>();
    Mount* mount = root.get();
    ui.SetRoot(std::move(root));
    mount->SetTarget(&panel);
    auto held = undo.BeginInteractiveEdit("Move", target);
    UIElement::SetInEventDispatch(true);
    held.Preview([world, entity] { world->GetComponentForWrite<Transform>(entity)->Translate(3, 0, 0); });
    UIElement::SetInEventDispatch(false);
    ui.DrainDeferredActionsOnce();
    UIElement* list = panel.FindById(HashStringId("HistoryList"));
    ASSERT_NE(list, nullptr);
    std::vector<std::string> order;
    for (const auto& row : list->GetChildren())
        order.push_back(row->GetId());
    EXPECT_EQ(order, (std::vector<std::string>{"HistoryNode0", "HistoryNode1", "HistoryPending"}));
    held.Cancel();
    mount->SetTarget(nullptr);
}

TEST_F(UndoRedoServiceTests, HistoryTransformDetailsUseDegreesAndScaleInsteadOfMatrixBytes)
{
    using namespace GameEngine;
    World* world = GetWorld();
    const auto entity = world->CreateEntity();
    world->AddComponentImmediate(entity, Transform{});
    auto target = Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
        world, {entity}, ECS::GetComponentTypeId<Transform>(), nullptr);
    UndoRedoService::SnapshotTarget::Snapshot before;
    UndoRedoService::SnapshotTarget::Snapshot after;
    ASSERT_TRUE(target.Capture(before));
    world->AddComponentImmediate(entity, Transform::FromTRS({0, 0, 0},
        Components::QuaternionFromEulerXYZDegrees(0, 30, 0), {2, 3, 4}));
    ASSERT_TRUE(target.Capture(after));
    const std::string details = target.Describe(before, after);
    EXPECT_NE(details.find("Rotation (degrees):"), std::string::npos);
    EXPECT_NE(details.find("30"), std::string::npos) << details;
    EXPECT_NE(details.find("Scale: (1, 1, 1) -> (2, 3, 4)"), std::string::npos);
    EXPECT_EQ(details.find("matrix"), std::string::npos);
}

TEST_F(UndoRedoServiceTests, HistoryOmitsMaterialDefaultsWrittenByAnEdit)
{
    using namespace GameEngine;
    const std::string original = R"({"schemaVersion":3,"materialName":"Paint","lightingModel":"StandardPBR"})";
    const std::vector<std::uint8_t> before(original.begin(), original.end());
    MaterialAsset material(GUID::Null(), "Paint.material");
    ASSERT_TRUE(material.LoadFromData(before));
    MaterialDocument edited = material.GetDocument();
    edited.properties["roughness"] = 0.25f;
    const std::string saved = SerializeMaterialDocument(edited).dump();
    const std::vector<std::uint8_t> after(saved.begin(), saved.end());
    EXPECT_EQ(Editor::HistoryValueFormatter::DescribeMaterial(before, after, "Paint.material"),
        "Value.Properties.Roughness: 0.5 -> 0.25");
}

TEST_F(UndoRedoServiceTests, HistoryUsesRegisteredAssetNamesForReferences)
{
    using namespace GameEngine;
    auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    AssetMetadata copper{};
    copper.Guid = GUID::Generate();
    copper.Name = "History Copper";
    copper.Type = AssetType::Material;
    copper.Extension = ".material";
    copper.Path = registry.GetAssetRoot() / "History Copper.material";
    AssetMetadata brass = copper;
    brass.Guid = GUID::Generate();
    brass.Name = "History Brass";
    brass.Path = registry.GetAssetRoot() / "History Brass.material";
    ASSERT_TRUE(registry.RegisterAssetMetadata(copper));
    ASSERT_TRUE(registry.RegisterAssetMetadata(brass));
    const auto entity = GetWorld()->CreateEntity();
    Components::MeshRenderer renderer{};
    renderer.materialAssetGuid = Components::MaterialRef(copper.Guid);
    GetWorld()->AddComponentImmediate(entity, renderer);
    UndoRedoService undo;
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(*GetWorld(), entity, &undo, nullptr, "Assign Material", [&]
    {
        GetWorld()->GetComponentForWrite<Components::MeshRenderer>(entity)->materialAssetGuid = Components::MaterialRef(brass.Guid);
        return true;
    }));
    ASSERT_EQ(undo.GetHistoryNodes().size(), 1u);
    const std::string description = undo.GetHistoryNodes().front().GetDescription();
    EXPECT_EQ(description, "Material: \"History Copper\" -> \"History Brass\"");
    EXPECT_NE(description.find("\"History Copper\" -> \"History Brass\""), std::string::npos) << description;
    EXPECT_EQ(description.find(copper.Guid.ToCompactString()), std::string::npos);
    EXPECT_EQ(description.find(brass.Guid.ToCompactString()), std::string::npos);
    registry.UnregisterAsset(copper.Guid);
    registry.UnregisterAsset(brass.Guid);
    undo.Undo();
    undo.Redo();
    EXPECT_EQ(undo.GetHistoryNodes().front().GetDescription(), description);
}

// An entity field that names no entity reads "(none)" in the History panel, as an unset asset does.
TEST_F(UndoRedoServiceTests, HistoryShowsNoneForAnEntityFieldWithNoEntity)
{
    using namespace GameEngine;
    const auto sun = GetWorld()->CreateEntity();
    const auto sky = GetWorld()->CreateEntity();
    GetWorld()->AddComponentImmediate(sky, Components::SkyEnvironment{});
    UndoRedoService undo;
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(*GetWorld(), sky, &undo, nullptr, "Link Sun", [&]
    {
        GetWorld()->GetComponentForWrite<Components::SkyEnvironment>(sky)->SunLight = sun;
        return true;
    }));
    ASSERT_EQ(undo.GetHistoryNodes().size(), 1u);
    const std::string description = undo.GetHistoryNodes().front().GetDescription();
    EXPECT_NE(description.find("(none) -> " + sun.ToString()), std::string::npos) << description;
    EXPECT_EQ(description.find("null"), std::string::npos) << description;
}

TEST_F(UndoRedoServiceTests, HistoryFormatsStructArrayEditsByChangedSubFieldAndBoundsLargeChanges)
{
    using namespace GameEngine;
    auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    AssetMetadata postAsset{};
    postAsset.Guid = GUID::Generate();
    postAsset.Name = "Fence Post";
    postAsset.Type = AssetType::Model;
    postAsset.Extension = ".fbx";
    postAsset.Path = registry.GetAssetRoot() / "Fence Post.fbx";
    ASSERT_TRUE(registry.RegisterAssetMetadata(postAsset));

    World* world = GetWorld();
    const auto entity = world->CreateEntity();
    Components::Name name{};
    std::memcpy(name.value, "Fence", 6);
    world->AddComponentImmediate(entity, name);
    world->AddComponentImmediate(entity, Components::SplineFence{});

    UndoRedoService undo;
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);

    // Changing one sub-field of one struct-array element names only that slot and sub-field.
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(*world, entity, &undo, nullptr, "Edit Fence", [world, entity]
    {
        world->GetComponentForWrite<Components::SplineFence>(entity)->Parts[2].Kind =
            Components::SplineFencePartKind::Post;
        return true;
    }));
    ASSERT_EQ(undo.GetHistoryNodes().size(), 1u);
    EXPECT_EQ(undo.GetHistoryNodes().back().GetDescription(), "Parts 2 Kind: None -> Post");
    EXPECT_EQ(undo.GetHistoryNodes().back().GetTitle(), "Fence: Parts 2 Kind");
    auto* firstRow = panel.FindById(HashStringId("HistoryNode" + std::to_string(undo.GetCurrentNodeId())));
    ASSERT_NE(firstRow, nullptr);
    auto* firstTitle = dynamic_cast<Label*>(firstRow->FindById(HashStringId("HistoryTitle")));
    auto* firstDetails = dynamic_cast<Label*>(firstRow->FindById(HashStringId("HistoryDetails")));
    ASSERT_NE(firstTitle, nullptr);
    ASSERT_NE(firstDetails, nullptr);
    EXPECT_EQ(firstTitle->GetText(), "Fence: Parts 2 Kind");
    EXPECT_EQ(firstDetails->GetText(), "Parts 2 Kind: None -> Post");

    // Changing an asset reference and an enum in one slot formats both cleanly without raw JSON objects.
    const GUID postGuid = postAsset.Guid;
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(
        *world, entity, &undo, nullptr, "Edit Fence",
        [world, entity, postGuid]
        {
            auto* fence = world->GetComponentForWrite<Components::SplineFence>(entity);
            fence->Parts[0].Mesh = Components::ModelRef(postGuid);
            fence->Parts[0].Kind = Components::SplineFencePartKind::Post;
            return true;
        }));
    ASSERT_EQ(undo.GetHistoryNodes().size(), 2u);
    EXPECT_EQ(undo.GetHistoryNodes().back().GetDescription(),
              "Parts 0 Mesh: (none) -> \"Fence Post\"\nParts 0 Kind: Span -> Post");
    auto* secondRow = panel.FindById(HashStringId("HistoryNode" + std::to_string(undo.GetCurrentNodeId())));
    ASSERT_NE(secondRow, nullptr);
    auto* secondDetails = dynamic_cast<Label*>(secondRow->FindById(HashStringId("HistoryDetails")));
    ASSERT_NE(secondDetails, nullptr);
    EXPECT_EQ(secondDetails->GetText(), "Parts 0 Mesh: (none) -> \"Fence Post\"; Parts 0 Kind: Span -> Post");

    // Changing many elements at once bounds the History entry rather than dumping every slot.
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(*world, entity, &undo, nullptr, "Edit Fence", [world, entity]
    {
        auto* fence = world->GetComponentForWrite<Components::SplineFence>(entity);
        for (std::uint32_t slot = 3; slot < 9; ++slot)
            fence->Parts[slot].Kind = Components::SplineFencePartKind::Span;
        return true;
    }));
    ASSERT_EQ(undo.GetHistoryNodes().size(), 3u);
    const std::string bounded = undo.GetHistoryNodes().back().GetDescription();
    EXPECT_EQ(bounded,
              "Parts 3 Kind: None -> Span\n"
              "Parts 4 Kind: None -> Span\n"
              "Parts 5 Kind: None -> Span\n"
              "Parts 6 Kind: None -> Span\n"
              "Parts: 2 more changes");
    EXPECT_EQ(bounded.find('{'), std::string::npos) << bounded;
    EXPECT_EQ(undo.GetHistoryNodes().back().GetTitle(), "Fence: Parts");

    registry.UnregisterAsset(postAsset.Guid);
}

TEST_F(UndoRedoServiceTests, SavingMaterialDefaultsWithoutChangingValuesHasNoHistoryDetails)
{
    using namespace GameEngine;
    const std::string original = R"({"schemaVersion":3,"materialName":"Paint","lightingModel":"StandardPBR","properties":{"baseColor":[1,0.5,0.25,0.5]}})";
    const std::vector<std::uint8_t> before(original.begin(), original.end());
    MaterialAsset material(GUID::Null(), "Paint.material");
    ASSERT_TRUE(material.LoadFromData(before));
    const std::string saved = SerializeMaterialDocument(material.GetDocument()).dump();
    const std::vector<std::uint8_t> after(saved.begin(), saved.end());
    EXPECT_TRUE(Editor::HistoryValueFormatter::DescribeMaterial(before, after, "Paint.material").empty());
}

TEST_F(UndoRedoServiceTests, HistoryUsesTextureNamesAndKeepsUnresolvedReferences)
{
    using namespace GameEngine;
    auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    AssetMetadata texture{};
    texture.Guid = GUID::Generate();
    texture.Name = "History Detail";
    texture.Type = AssetType::Texture;
    texture.Extension = ".png";
    texture.Path = registry.GetAssetRoot() / "History Detail.png";
    ASSERT_TRUE(registry.RegisterAssetMetadata(texture));
    const std::string original = R"({"schemaVersion":3,"materialName":"Paint","lightingModel":"StandardPBR"})";
    const std::vector<std::uint8_t> before(original.begin(), original.end());
    nlohmann::json edited = nlohmann::json::parse(original);
    edited["textures"]["albedoMap"] = texture.Guid.ToString();
    const std::string saved = edited.dump();
    const std::vector<std::uint8_t> after(saved.begin(), saved.end());
    const std::string resolved = Editor::HistoryValueFormatter::DescribeMaterial(before, after, "Paint.material");
    EXPECT_EQ(resolved, "Value.Textures.Albedo Map: (absent) -> \"History Detail\"");
    registry.UnregisterAsset(texture.Guid);
    const std::string missing = Editor::HistoryValueFormatter::DescribeMaterial(before, after, "Paint.material");
    EXPECT_NE(missing.find(texture.Guid.ToString()), std::string::npos) << missing;
}

TEST_F(UndoRedoServiceTests, HistoryPanelRefreshesHiddenInspectorEditsWhenItsTabIsReactivated)
{
    using namespace GameEngine;
    UndoRedoService undo;
    UndoHistoryPanel panel;
    UIElement inspector;
    UIManager ui{nullptr};
    auto root = std::make_unique<Mount>();
    Mount* mount = root.get();
    ui.SetRoot(std::move(root));
    panel.SetUndoRedoService(&undo);
    mount->SetTarget(&panel);
    mount->SwapTargetForActivation(&inspector);
    ASSERT_EQ(panel.GetOwnerManager(), &ui);
    EXPECT_EQ(ui.FindElementByInstanceId(panel.GetInstanceId()), nullptr);
    World* world = GetWorld();
    const auto entity = world->CreateEntity();
    world->AddComponentImmediate(entity, Transform{});
    auto target = Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
        world, {entity}, ECS::GetComponentTypeId<Transform>(), nullptr);
    UIElement::SetInEventDispatch(true);
    auto edit = undo.BeginInteractiveEdit("Move", target);
    edit.Preview([world, entity] { world->GetComponentForWrite<Transform>(entity)->Translate(2, 0, 0); });
    edit.Commit();
    UIElement::SetInEventDispatch(false);
    ui.DrainDeferredActionsOnce();
    EXPECT_EQ(panel.FindById(HashStringId("HistoryNode1")), nullptr);
    UIElement::SetInEventDispatch(true);
    mount->SwapTargetForActivation(&panel);
    UIElement::SetInEventDispatch(false);
    ui.DrainDeferredActionsOnce();
    EXPECT_EQ(panel.GetOwnerManager(), &ui);
    auto* revision = panel.FindById(HashStringId("HistoryNode1"));
    ASSERT_NE(revision, nullptr);
    auto* details = dynamic_cast<Label*>(revision->FindById(HashStringId("HistoryDetails")));
    ASSERT_NE(details, nullptr);
    EXPECT_EQ(details->GetText(), "Position: (0, 0, 0) -> (2, 0, 0)");
    auto* back = dynamic_cast<Button*>(panel.FindById(HashStringId("HistoryUndo")));
    ASSERT_NE(back, nullptr);
    EXPECT_TRUE(back->IsEnabled());
}

TEST_F(UndoRedoServiceTests, HistoryPanelAcceptsLaterUpdatesAfterDiscardingAHiddenRebuild)
{
    using namespace GameEngine;
    UndoRedoService undo;
    UndoHistoryPanel panel;
    UIElement inspector;
    UIManager ui{nullptr};
    auto root = std::make_unique<Mount>();
    Mount* mount = root.get();
    ui.SetRoot(std::move(root));
    panel.SetUndoRedoService(&undo);
    mount->SetTarget(&panel);
    mount->SwapTargetForActivation(&inspector);
    UIElement::SetInEventDispatch(true);
    undo.Execute(std::make_unique<NoOpCommand>());
    UIElement::SetInEventDispatch(false);
    ui.DrainDeferredActionsOnce();
    mount->SwapTargetForActivation(&panel);
    ui.DrainDeferredActionsOnce();
    UIElement::SetInEventDispatch(true);
    undo.Execute(std::make_unique<NoOpCommand>());
    UIElement::SetInEventDispatch(false);
    ui.DrainDeferredActionsOnce();
    EXPECT_NE(panel.FindById(HashStringId("HistoryNode2")), nullptr);
    auto* count = dynamic_cast<Label*>(panel.FindById(HashStringId("HistoryCount")));
    ASSERT_NE(count, nullptr);
    EXPECT_EQ(count->GetText(), "2 steps");
    mount->SwapTargetForActivation(&inspector);
    UIElement::SetInEventDispatch(true);
    undo.Clear();
    UIElement::SetInEventDispatch(false);
    ui.DrainDeferredActionsOnce();
    mount->SwapTargetForActivation(&panel);
    ui.DrainDeferredActionsOnce();
    EXPECT_EQ(count->GetText(), "0 steps");
    EXPECT_EQ(panel.FindById(HashStringId("HistoryNode2")), nullptr);
}

TEST_F(UndoRedoServiceTests, HistoryPanelKeepsAChangeMadeInAnEventThatAlsoHidesIt)
{
    using namespace GameEngine;
    UndoRedoService undo;
    UndoHistoryPanel panel;
    UIElement inspector;
    UIManager ui{nullptr};
    auto root = std::make_unique<Mount>();
    Mount* mount = root.get();
    ui.SetRoot(std::move(root));
    panel.SetUndoRedoService(&undo);
    mount->SetTarget(&panel);
    // One click commits an edit and activates the tab beside the panel.
    UIElement::SetInEventDispatch(true);
    undo.Execute(std::make_unique<NoOpCommand>());
    mount->SwapTargetForActivation(&inspector);
    UIElement::SetInEventDispatch(false);
    ui.DrainDeferredActionsOnce();
    mount->SwapTargetForActivation(&panel);
    ui.DrainDeferredActionsOnce();
    EXPECT_NE(panel.FindById(HashStringId("HistoryNode1")), nullptr) << "the panel shows rows from before the edit";
}

namespace
{
// A panel that owns a selection, as the Hierarchy, Assets and Animation panels do.
class SelectionPanel final : public GameEngine::UIElement
{
public:
    std::vector<int> Selection;
};

void ApplyPanelSelection(SelectionPanel& panel, const std::vector<int>& selection)
{
    panel.Selection = selection;
}

bool CaptureSelectionTestInteger(int* const& value, UndoRedoService::SnapshotTarget::Snapshot& bytes)
{
    bytes.resize(sizeof(int));
    std::memcpy(bytes.data(), value, sizeof(int));
    return true;
}

bool ApplySelectionTestInteger(int* const& value, const UndoRedoService::SnapshotTarget::Snapshot& bytes)
{
    if (bytes.size() != sizeof(int))
        return false;
    std::memcpy(value, bytes.data(), sizeof(int));
    return true;
}

UndoRedoService::SnapshotTarget SelectionTestIntegerTarget(int& value)
{
    return UndoRedoService::SnapshotTarget(&value, &CaptureSelectionTestInteger, &ApplySelectionTestInteger);
}

void SelectInPanel(UndoRedoService& history, SelectionPanel& panel, std::vector<int> selection)
{
    std::vector<int> before = panel.Selection;
    panel.Selection = selection;
    std::string selected = selection.empty() ? std::string{} : std::to_string(selection.size()) + " items";
    GameEngine::Editor::CommitSelectionStep<SelectionPanel, std::vector<int>>(
        history, "Hierarchy Selection", panel, &ApplyPanelSelection, std::move(before), std::move(selection),
        std::move(selected));
}
} // namespace

TEST(UndoRedoSelectionSteps, ASelectionChangeIsOneRevisionOfTheGraph)
{
    UndoRedoService history;
    SelectionPanel panel;
    int value = 0;
    SelectInPanel(history, panel, {1, 2});
    ASSERT_EQ(history.GetHistoryNodes().size(), 1u);
    EXPECT_STREQ(history.GetHistoryNodes().front().GetName(), "Hierarchy Selection");
    {
        auto edit = history.BeginInteractiveEdit("Position", SelectionTestIntegerTarget(value));
        edit.Preview([&value] { value = 4; });
        edit.Commit();
    }
    history.Undo();
    history.Undo();
    EXPECT_TRUE(panel.Selection.empty());
    SelectInPanel(history, panel, {3});
    EXPECT_EQ(history.GetHistoryNodes().size(), 3u) << "the selection after the undo starts a branch";
    ASSERT_TRUE(history.Checkout(history.GetHistoryNodes()[1].Id));
    EXPECT_EQ(panel.Selection, (std::vector<int>{1, 2}));
    EXPECT_EQ(value, 4);
}

// The selection that a create causes a frame later joins the create's step: one Undo takes back both, and
// one Redo makes both again.
TEST(UndoRedoSelectionSteps, ASelectionThatJoinsTheNewestStepIsUndoneWithIt)
{
    UndoRedoService history;
    SelectionPanel panel;
    panel.Selection = {1};
    int value = 0;
    {
        auto edit = history.BeginInteractiveEdit("Create", SelectionTestIntegerTarget(value));
        edit.Preview([&value] { value = 4; });
        edit.Commit();
    }
    const UndoRedoService::NodeId created = history.GetCurrentNodeId();

    panel.Selection = {7};
    GameEngine::Editor::CommitSelectionStep<SelectionPanel, std::vector<int>>(
        history, "Assets Selection", panel, &ApplyPanelSelection, {1}, {7}, "1 items", created);

    EXPECT_EQ(history.GetUndoCount(), 1u) << "the selection became a step of its own";
    EXPECT_EQ(history.GetCurrentNodeId(), created);
    history.Undo();
    EXPECT_EQ(value, 0);
    EXPECT_EQ(panel.Selection, (std::vector<int>{1})) << "the undo of the create kept the selection it caused";
    history.Redo();
    EXPECT_EQ(value, 4);
    EXPECT_EQ(panel.Selection, (std::vector<int>{7}));
}

// A selection whose step is not the newest one, because another step came after it, is a step of its own.
TEST(UndoRedoSelectionSteps, ASelectionDoesNotJoinAStepThatIsNoLongerTheNewest)
{
    UndoRedoService history;
    SelectionPanel panel;
    int value = 0;
    {
        auto edit = history.BeginInteractiveEdit("Create", SelectionTestIntegerTarget(value));
        edit.Preview([&value] { value = 4; });
        edit.Commit();
    }
    const UndoRedoService::NodeId created = history.GetCurrentNodeId();
    SelectInPanel(history, panel, {2});

    panel.Selection = {7};
    GameEngine::Editor::CommitSelectionStep<SelectionPanel, std::vector<int>>(
        history, "Assets Selection", panel, &ApplyPanelSelection, {2}, {7}, "1 items", created);

    EXPECT_EQ(history.GetUndoCount(), 3u);
    history.Undo();
    EXPECT_EQ(panel.Selection, (std::vector<int>{2}));
    EXPECT_EQ(value, 4) << "the late selection took the create with it";
}

TEST(UndoRedoSelectionSteps, ASelectionStepOfADestroyedPanelDoesNothing)
{
    UndoRedoService history;
    auto panel = std::make_unique<SelectionPanel>();
    SelectInPanel(history, *panel, {1});
    panel.reset();
    history.Undo();
    EXPECT_EQ(history.GetUndoCount(), 0u);
    history.Redo();
    EXPECT_EQ(history.GetUndoCount(), 1u);
}

namespace
{
struct RefusableInteger
{
    int* Value = nullptr;
    bool* Refuse = nullptr;
};

bool CaptureRefusableInteger(const RefusableInteger& state, UndoRedoService::SnapshotTarget::Snapshot& bytes)
{
    return CaptureSelectionTestInteger(state.Value, bytes);
}

bool ApplyRefusableInteger(const RefusableInteger& state, const UndoRedoService::SnapshotTarget::Snapshot& bytes)
{
    return !*state.Refuse && ApplySelectionTestInteger(state.Value, bytes);
}

UndoRedoService::SnapshotTarget RefusableIntegerTarget(int& value, bool& refuse)
{
    return UndoRedoService::SnapshotTarget(RefusableInteger{&value, &refuse}, &CaptureRefusableInteger,
                                           &ApplyRefusableInteger);
}

void RecordIntegerStep(UndoRedoService& history, int& value, bool& refuse, int next)
{
    auto edit = history.BeginInteractiveEdit("Value", RefusableIntegerTarget(value, refuse));
    edit.Preview([&value, next] { value = next; });
    edit.Commit();
}

// True when the scroll view shows the whole row; the row's place is read in the list's own space.
bool IsRowInView(const GameEngine::ScrollView& scroll, const GameEngine::UIElement& list,
                 const GameEngine::UIElement& row)
{
    constexpr float kTolerance = 0.5f;
    const float rowTop = row.GetLayoutY() - list.GetLayoutY();
    const float rowBottom = rowTop + row.GetLayoutHeight();
    return rowTop >= scroll.GetScrollY() - kTolerance &&
           rowBottom <= scroll.GetScrollY() + scroll.GetViewportHeight() + kTolerance;
}
} // namespace

TEST_F(UndoRedoServiceTests, HistoryPanelMarksAStepWhoseObjectIsGone)
{
    using namespace GameEngine;
    World* world = GetWorld();
    const auto entity = world->CreateEntity();
    world->AddComponentImmediate(entity, Transform{});
    UndoRedoService undo;
    auto target = Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
        world, {entity}, ECS::GetComponentTypeId<Transform>(), nullptr);
    auto edit = undo.BeginInteractiveEdit("Move", target);
    edit.Preview([world, entity] { world->GetComponentForWrite<Transform>(entity)->Translate(2.0f, 0.0f, 0.0f); });
    edit.Commit();
    world->DestroyEntityImmediate(entity);
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    undo.Undo();
    EXPECT_TRUE(undo.GetLastError().empty()) << undo.GetLastError();
    EXPECT_EQ(undo.GetCurrentNodeId(), undo.GetRootNodeId());
    UIElement* row = panel.FindById(HashStringId("HistoryNode1"));
    ASSERT_NE(row, nullptr);
    EXPECT_TRUE(row->HasClass("history-passed-over"));
    EXPECT_NE(row->GetTooltip().find("Undo and Redo move past this step without changing anything."), std::string::npos)
        << row->GetTooltip();
    auto* tag = dynamic_cast<Label*>(row->FindById(HashStringId("HistorySkipped")));
    ASSERT_NE(tag, nullptr) << "the row's title carries a mark the engine draws";
    EXPECT_EQ(tag->GetText(), "Skipped");
    UIElement* other = panel.FindById(HashStringId("HistoryNode0"));
    ASSERT_NE(other, nullptr);
    EXPECT_EQ(other->FindById(HashStringId("HistorySkipped")), nullptr);
}

TEST_F(UndoRedoServiceTests, HistoryPanelDoesNotRebuildWhileHiddenAndRebuildsWhenShown)
{
    using namespace GameEngine;
    UndoRedoService undo;
    UndoHistoryPanel panel;
    UIElement inspector;
    UIManager ui{nullptr};
    auto root = std::make_unique<Mount>();
    Mount* mount = root.get();
    ui.SetRoot(std::move(root));
    panel.SetUndoRedoService(&undo);
    mount->SetTarget(&panel);
    mount->SwapTargetForActivation(&inspector);
    UIElement* list = panel.FindById(HashStringId("HistoryList"));
    ASSERT_NE(list, nullptr);
    // The starting state and the empty history's hint.
    ASSERT_EQ(list->GetChildren().size(), 2u);
    const UIElement* startRow = list->GetChildren().front().get();
    undo.Execute(std::make_unique<NoOpCommand>());
    undo.Execute(std::make_unique<NoOpCommand>());
    EXPECT_EQ(list->GetChildren().size(), 2u);
    EXPECT_EQ(list->GetChildren().front().get(), startRow);
    mount->SwapTargetForActivation(&panel);
    EXPECT_NE(panel.FindById(HashStringId("HistoryNode2")), nullptr);
}

TEST_F(UndoRedoServiceTests, HistoryPanelShowsThePendingRowDirectlyAfterTheCurrentStep)
{
    using namespace GameEngine;
    UndoRedoService undo;
    undo.Execute(std::make_unique<NoOpCommand>()); // 1: the fork
    undo.Execute(std::make_unique<NoOpCommand>()); // 2: the first branch
    undo.Undo();
    undo.Execute(std::make_unique<NoOpCommand>()); // 3: the second branch
    ASSERT_TRUE(undo.Checkout(2));
    int value = 0;
    bool refuse = false;
    auto edit = undo.BeginInteractiveEdit("Value", RefusableIntegerTarget(value, refuse));
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    edit.Preview([&value] { value = 4; });
    UIElement* list = panel.FindById(HashStringId("HistoryList"));
    ASSERT_NE(list, nullptr);
    std::vector<std::string> order;
    for (const auto& row : list->GetChildren())
        order.push_back(row->GetId());
    const std::vector<std::string> expected = {"HistoryNode0", "HistoryNode1", "HistoryNode2", "HistoryPending",
                                               "HistoryNode3"};
    EXPECT_EQ(order, expected);
    UIElement* pending = panel.FindById(HashStringId("HistoryPending"));
    ASSERT_NE(pending, nullptr);
    UIElement* content = pending->FindById(HashStringId("HistoryContent"));
    UIElement* title = pending->FindById(HashStringId("HistoryTitle"));
    ASSERT_NE(content, nullptr);
    ASSERT_NE(title, nullptr);
    EXPECT_TRUE(content->HasClass("history-content-pending"));
    EXPECT_TRUE(title->HasClass("history-title-pending"));
    EXPECT_NE(pending->GetTooltip().find("when a held drag ends or the next edit starts"), std::string::npos)
        << pending->GetTooltip();
    edit.Cancel();
}

TEST_F(UndoRedoServiceTests, HistoryPanelNumbersStepsInTheOrderMadeWithNoGaps)
{
    using namespace GameEngine;
    UndoRedoService undo;
    int value = 0;
    bool refuse = false;
    RecordIntegerStep(undo, value, refuse, 1);
    {
        // A cancelled drag takes an id that no step keeps.
        auto cancelled = undo.BeginInteractiveEdit("Value", RefusableIntegerTarget(value, refuse));
        cancelled.Cancel();
    }
    RecordIntegerStep(undo, value, refuse, 2);
    RecordIntegerStep(undo, value, refuse, 3);
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    UIElement* list = panel.FindById(HashStringId("HistoryList"));
    ASSERT_NE(list, nullptr);
    ASSERT_EQ(list->GetChildren().size(), 4u);
    std::vector<std::string> numbers;
    for (std::size_t index = 1; index < list->GetChildren().size(); ++index)
    {
        auto* number = dynamic_cast<Label*>(list->GetChildren()[index]->FindById(HashStringId("HistoryIndex")));
        ASSERT_NE(number, nullptr);
        numbers.push_back(number->GetText());
        auto* title = dynamic_cast<Label*>(list->GetChildren()[index]->FindById(HashStringId("HistoryTitle")));
        ASSERT_NE(title, nullptr);
        EXPECT_EQ(title->GetText().find('#'), std::string::npos) << title->GetText();
    }
    EXPECT_EQ(numbers, (std::vector<std::string>{"1", "2", "3"}));
}

TEST_F(UndoRedoServiceTests, HistoryPanelMarksTheForkAndIndentsTheLaterBranch)
{
    using namespace GameEngine;
    UndoRedoService undo;
    undo.Execute(std::make_unique<NoOpCommand>()); // 1: the fork
    undo.Execute(std::make_unique<NoOpCommand>()); // 2: the first branch
    undo.Execute(std::make_unique<NoOpCommand>()); // 3: continues the first branch
    ASSERT_TRUE(undo.Checkout(1));
    undo.Execute(std::make_unique<NoOpCommand>()); // 4: the second branch
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    UIElement* fork = panel.FindById(HashStringId("HistoryNode1"));
    UIElement* first = panel.FindById(HashStringId("HistoryNode2"));
    UIElement* continued = panel.FindById(HashStringId("HistoryNode3"));
    UIElement* second = panel.FindById(HashStringId("HistoryNode4"));
    ASSERT_NE(fork, nullptr);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(continued, nullptr);
    ASSERT_NE(second, nullptr);
    UIElement* forkMark = FindHistoryMark(*fork);
    ASSERT_NE(forkMark, nullptr);
    EXPECT_TRUE(forkMark->HasClass("history-node-fork"));
    UIElement* firstMark = FindHistoryMark(*first);
    ASSERT_NE(firstMark, nullptr);
    EXPECT_FALSE(firstMark->HasClass("history-node-fork"));
    EXPECT_EQ(MarkColumn(*fork), 0);
    EXPECT_EQ(MarkColumn(*first), 0);
    EXPECT_EQ(MarkColumn(*continued), 0);
    EXPECT_EQ(MarkColumn(*second), 1);
    // Every row has the same gutter, so the numbers and titles line up in one column.
    UIElement* start = panel.FindById(HashStringId("HistoryNode0"));
    ASSERT_NE(start, nullptr);
    for (UIElement* row : {start, fork, first, continued, second})
        EXPECT_EQ(FindHistoryBranches(*row)->GetChildren().size(), 2u) << row->GetId();
    EXPECT_NE(second->GetTooltip().find("Branches from step 1"), std::string::npos) << second->GetTooltip();
    EXPECT_EQ(first->GetTooltip().find("Branch"), std::string::npos) << first->GetTooltip();
    EXPECT_EQ(continued->GetTooltip().find("Branch"), std::string::npos) << continued->GetTooltip();
}

TEST_F(UndoRedoServiceTests, HistoryPanelDrawsASelectionRowQuieterThanAnEditRow)
{
    using namespace GameEngine;
    UndoRedoService undo;
    SelectionPanel selection;
    SelectInPanel(undo, selection, {1});
    undo.Execute(std::make_unique<NoOpCommand>());
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    UIElement* selectionRow = panel.FindById(HashStringId("HistoryNode1"));
    UIElement* editRow = panel.FindById(HashStringId("HistoryNode2"));
    ASSERT_NE(selectionRow, nullptr);
    ASSERT_NE(editRow, nullptr);
    EXPECT_TRUE(selectionRow->HasClass("history-selection"));
    EXPECT_FALSE(editRow->HasClass("history-selection"));
}

TEST_F(UndoRedoServiceTests, HistoryPanelShowsAFailedUndoAsAnErrorNotice)
{
    using namespace GameEngine;
    UndoRedoService undo;
    int value = 0;
    bool refuse = false;
    RecordIntegerStep(undo, value, refuse, 5);
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    refuse = true;
    undo.Undo();
    ASSERT_FALSE(undo.GetLastError().empty());
    UIElement* notice = panel.FindById(HashStringId("HistoryError"));
    ASSERT_NE(notice, nullptr);
    EXPECT_TRUE(notice->HasClass("inspector-notice-error"));
    EXPECT_EQ(value, 5);
}

TEST_F(UndoRedoServiceTests, HistoryPanelClearAsksBeforeItRemovesMoreThanOneStep)
{
    using namespace GameEngine;
    UndoRedoService undo;
    undo.Execute(std::make_unique<NoOpCommand>());
    undo.Execute(std::make_unique<NoOpCommand>());
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    auto* clear = dynamic_cast<Button*>(panel.FindById(HashStringId("HistoryClear")));
    ASSERT_NE(clear, nullptr);
    EXPECT_NE(clear->GetTooltip().find("cannot be undone"), std::string::npos) << clear->GetTooltip();
    clear->TriggerClick();
    EXPECT_EQ(undo.GetHistoryNodes().size(), 2u) << "Clear removed the history without asking";
    auto* confirm = dynamic_cast<ConfirmActionModal*>(panel.FindById(HashStringId("HistoryClearConfirm")));
    ASSERT_NE(confirm, nullptr);
    EXPECT_TRUE(confirm->IsVisible());
    confirm->ChooseConfirm();
    EXPECT_TRUE(undo.GetHistoryNodes().empty());
}

namespace
{
// Adds the theme sheets in theme.css import order, then the panel's own sheet.
void AddHistoryPanelSheets(GameEngine::UIManager& ui)
{
    constexpr const char* kSheets[] = {
        "Assets/UI/theme/tokens.css",
        "Assets/UI/theme/core.css",
        "Assets/UI/theme/views.css",
        "Assets/UI/theme/widgets.css",
        "Assets/UI/controls/UndoHistory/UndoHistory.css",
    };
    for (const char* sheetPath : kSheets)
    {
        std::ifstream input(std::filesystem::path(GE_EDITOR_SOURCE_DIR) / sheetPath, std::ios::binary);
        const std::string css((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        ASSERT_FALSE(css.empty()) << "stylesheet did not read: " << sheetPath;
        GameEngine::Stylesheet sheet{};
        ASSERT_TRUE(GameEngine::UIParsing::CSSParser::ParseStylesFromString(css, sheet)) << sheetPath;
        sheet.SourceName = sheetPath;
        ui.AddStylesheet(std::make_shared<const GameEngine::Stylesheet>(std::move(sheet)));
    }
}
} // namespace

TEST_F(UndoRedoServiceTests, HistoryPanelScrollsTheCurrentStepIntoView)
{
    using namespace GameEngine;
    constexpr std::uint32_t kViewportWidth = 400;
    constexpr std::uint32_t kViewportHeight = 300;
    constexpr int kSettleFrames = 3;
    constexpr float kFrameSeconds = 1.0f / 60.0f;
    UndoRedoService undo;
    constexpr int kSteps = 40;
    for (int step = 0; step < kSteps; ++step)
        undo.Execute(std::make_unique<NoOpCommand>());
    const SharedDeviceReleaseRetirement retireReleases;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device: the panel cannot lay out its text";
    UIManager ui{device};
    ui.SetLayoutSizeOverride(kViewportWidth, kViewportHeight);
    ASSERT_NO_FATAL_FAILURE(AddHistoryPanelSheets(ui));
    auto owned = std::make_unique<UndoHistoryPanel>();
    UndoHistoryPanel* panel = owned.get();
    ui.SetRoot(std::move(owned));
    panel->SetUndoRedoService(&undo);
    for (int frame = 0; frame < kSettleFrames; ++frame)
        ui.Update(kFrameSeconds, /*interactive=*/true);
    auto* scroll = dynamic_cast<ScrollView*>(panel->FindById(HashStringId("HistoryScroll")));
    UIElement* list = panel->FindById(HashStringId("HistoryList"));
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(list, nullptr);
    ASSERT_GT(scroll->GetContentHeight(), scroll->GetViewportHeight() * 2.0f) << "the list must overflow its view";
    UIElement* last = panel->FindById(HashStringId("HistoryNode" + std::to_string(kSteps)));
    ASSERT_NE(last, nullptr);
    EXPECT_TRUE(IsRowInView(*scroll, *list, *last)) << "scroll " << scroll->GetScrollY();

    ASSERT_TRUE(undo.Checkout(1));
    for (int frame = 0; frame < kSettleFrames; ++frame)
        ui.Update(kFrameSeconds, /*interactive=*/true);
    UIElement* first = panel->FindById(HashStringId("HistoryNode1"));
    ASSERT_NE(first, nullptr);
    EXPECT_TRUE(IsRowInView(*scroll, *list, *first)) << "scroll " << scroll->GetScrollY();
}

namespace
{
// The id of the row that carries the Redo tag; empty when no row carries it.
std::string RowMarkedForRedo(GameEngine::UndoHistoryPanel& panel)
{
    GameEngine::UIElement* tag = panel.FindById(GameEngine::HashStringId("HistoryRedoNext"));
    return tag && tag->GetParent() ? std::string(tag->GetParent()->GetId()) : std::string{};
}

std::string HistoryRowId(std::uint64_t id)
{
    return "HistoryNode" + std::to_string(id);
}

// The number the row of step `id` shows; "missing" when the panel has no such row.
std::string RowNumber(GameEngine::UndoHistoryPanel& panel, std::uint64_t id)
{
    GameEngine::UIElement* row = panel.FindById(GameEngine::HashStringId(HistoryRowId(id)));
    auto* number = row ? dynamic_cast<GameEngine::Label*>(row->FindById(GameEngine::HashStringId("HistoryIndex"))) : nullptr;
    return number ? std::string(number->GetText()) : std::string("missing");
}
} // namespace

TEST_F(UndoRedoServiceTests, HistoryPanelMarksTheStepRedoTakesAtAForkWhosePreferredBranchIsNotItsFirst)
{
    using namespace GameEngine;
    UndoRedoService undo;
    undo.Execute(std::make_unique<NoOpCommand>()); // 1: the fork
    undo.Execute(std::make_unique<NoOpCommand>()); // 2: the first branch, straight down the fork's column
    undo.Undo();
    undo.Execute(std::make_unique<NoOpCommand>()); // 3: the second branch, visited last
    ASSERT_TRUE(undo.Checkout(1));
    ASSERT_EQ(undo.GetRedoEntryIdAt(0), 3u);
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    EXPECT_EQ(RowMarkedForRedo(panel), HistoryRowId(undo.GetRedoEntryIdAt(0)));
    UIElement* redoRow = panel.FindById(HashStringId(HistoryRowId(3)));
    UIElement* straightRow = panel.FindById(HashStringId(HistoryRowId(2)));
    ASSERT_NE(redoRow, nullptr);
    ASSERT_NE(straightRow, nullptr);
    EXPECT_TRUE(redoRow->HasClass("history-next"));
    EXPECT_FALSE(straightRow->HasClass("history-next"));
    auto* redo = dynamic_cast<Button*>(panel.FindById(HashStringId("HistoryRedo")));
    ASSERT_NE(redo, nullptr);
    EXPECT_EQ(redo->GetTooltip().rfind("Redo step 3 (", 0), 0u) << redo->GetTooltip();
}

TEST_F(UndoRedoServiceTests, HistoryPanelTellsAppliedNextAndOtherStepsApart)
{
    using namespace GameEngine;
    UndoRedoService undo;
    SelectionPanel selection;
    SelectInPanel(undo, selection, {1});           // 1: applied selection
    undo.Execute(std::make_unique<NoOpCommand>()); // 2: other
    undo.Execute(std::make_unique<NoOpCommand>()); // 3: other
    undo.Undo();
    undo.Undo();
    undo.Execute(std::make_unique<NoOpCommand>()); // 4: next
    undo.Execute(std::make_unique<NoOpCommand>()); // 5: next
    undo.Undo();
    undo.Undo();
    ASSERT_EQ(undo.GetCurrentNodeId(), 1u);
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    const std::pair<std::uint64_t, const char*> expected[] = {
        {0, "history-applied"}, {1, "history-applied"}, {2, "history-other"},
        {3, "history-other"},   {4, "history-next"},    {5, "history-next"},
    };
    constexpr const char* kStates[] = {"history-applied", "history-next", "history-other"};
    for (const auto& [id, state] : expected)
    {
        UIElement* row = panel.FindById(HashStringId(HistoryRowId(id)));
        ASSERT_NE(row, nullptr) << id;
        for (const char* candidate : kStates)
            EXPECT_EQ(row->HasClass(candidate), std::strcmp(candidate, state) == 0) << "step " << id << " " << candidate;
    }
    // An applied selection row keeps its quiet title and is not drawn as one that is undone.
    UIElement* selectionRow = panel.FindById(HashStringId(HistoryRowId(1)));
    EXPECT_TRUE(selectionRow->HasClass("history-selection"));
    EXPECT_EQ(RowMarkedForRedo(panel), HistoryRowId(4));
    // Rows of another branch have the quietest title. A row that Redo applies after the next one has a
    // title quieter than an applied row and than the row Redo applies next. Numbers and details keep
    // their gray, so they keep 4.5:1 on the panel.
    const std::pair<std::uint64_t, const char*> fades[] = {
        {0, nullptr}, {1, nullptr}, {2, "history-faded"}, {3, "history-faded"}, {4, nullptr}, {5, "history-faded-redo"},
    };
    constexpr const char* kFades[] = {"history-faded", "history-faded-redo"};
    for (const auto& [id, fade] : fades)
    {
        UIElement* row = panel.FindById(HashStringId(HistoryRowId(id)));
        ASSERT_NE(row, nullptr) << id;
        for (const char* part : {"HistoryTitle", "HistoryContent", "HistoryIndex"})
        {
            UIElement* element = row->FindById(HashStringId(part));
            ASSERT_NE(element, nullptr) << "step " << id << " " << part;
            const bool faded = fade && std::strcmp(part, "HistoryTitle") == 0;
            for (const char* candidate : kFades)
                EXPECT_EQ(element->HasClass(candidate), faded && std::strcmp(candidate, fade) == 0)
                    << "step " << id << " " << part << " " << candidate;
        }
    }
}

namespace
{
// A step whose object is gone: every replay passes over it.
class GoneObjectCommand final : public GameEngine::Editor::IEditorCommand
{
public:
    const char* GetName() const override { return "Move"; }
    void Do() override {}
    void Undo() override {}
    GameEngine::Editor::ReplayResult TryUndo() override { return GameEngine::Editor::ReplayResult::PassedOver; }
    GameEngine::Editor::ReplayResult TryRedo() override { return GameEngine::Editor::ReplayResult::PassedOver; }
};

// True when the row's title has neither fade class.
bool RowTitleIsNotFaded(GameEngine::UIElement& panel, std::uint64_t id)
{
    GameEngine::UIElement* row = panel.FindById(GameEngine::HashStringId(HistoryRowId(id)));
    GameEngine::UIElement* title = row ? row->FindById(GameEngine::HashStringId("HistoryTitle")) : nullptr;
    return title && !title->HasClass("history-faded") && !title->HasClass("history-faded-redo");
}
} // namespace

// A Skipped title has the detail gray already; a fade would draw it fainter than its own detail.
TEST_F(UndoRedoServiceTests, HistoryPanelDoesNotFadeTheTitleOfASkippedStep)
{
    using namespace GameEngine;
    UndoRedoService undo;
    undo.Execute(std::make_unique<NoOpCommand>());       // 1
    undo.Execute(std::make_unique<GoneObjectCommand>()); // 2: Redo applies it next
    undo.Execute(std::make_unique<GoneObjectCommand>()); // 3: Redo applies it after step 2
    ASSERT_TRUE(undo.Checkout(1));
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    for (const std::uint64_t id : {2u, 3u})
    {
        UIElement* row = panel.FindById(HashStringId(HistoryRowId(id)));
        ASSERT_NE(row, nullptr) << id;
        ASSERT_TRUE(row->HasClass("history-passed-over")) << id;
        ASSERT_TRUE(row->HasClass("history-next")) << id;
        EXPECT_TRUE(RowTitleIsNotFaded(panel, id)) << "step " << id << " on the redo chain";
    }

    undo.Execute(std::make_unique<NoOpCommand>()); // 4: steps 2 and 3 are now another branch
    undo.Undo();
    for (const std::uint64_t id : {2u, 3u})
    {
        ASSERT_TRUE(panel.FindById(HashStringId(HistoryRowId(id)))->HasClass("history-other")) << id;
        EXPECT_TRUE(RowTitleIsNotFaded(panel, id)) << "step " << id << " on another branch";
    }
}

TEST_F(UndoRedoServiceTests, HistoryPanelMovesTheRedoMarkWithUndoRedoAndARowClick)
{
    using namespace GameEngine;
    UndoRedoService undo;
    for (int step = 0; step < 3; ++step)
        undo.Execute(std::make_unique<NoOpCommand>());
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    EXPECT_EQ(RowMarkedForRedo(panel), "") << "nothing to redo at the newest step";
    undo.Undo();
    EXPECT_EQ(RowMarkedForRedo(panel), HistoryRowId(3));
    undo.Undo();
    EXPECT_EQ(RowMarkedForRedo(panel), HistoryRowId(2));
    undo.Redo();
    EXPECT_EQ(RowMarkedForRedo(panel), HistoryRowId(3));
    auto* first = dynamic_cast<Button*>(panel.FindById(HashStringId(HistoryRowId(1))));
    ASSERT_NE(first, nullptr);
    ClickRowInDispatch(*first);
    panel.Rebuild();
    ASSERT_EQ(undo.GetCurrentNodeId(), 1u);
    EXPECT_EQ(RowMarkedForRedo(panel), HistoryRowId(undo.GetRedoEntryIdAt(0)));
    EXPECT_EQ(RowMarkedForRedo(panel), HistoryRowId(2));
}

TEST_F(UndoRedoServiceTests, HistoryPanelKeepsAStepsNumberWhenAnEarlierBranchGrows)
{
    using namespace GameEngine;
    UndoRedoService undo;
    undo.Execute(std::make_unique<NoOpCommand>()); // 1: the fork
    undo.Execute(std::make_unique<NoOpCommand>()); // 2: the first branch
    undo.Undo();
    undo.Execute(std::make_unique<NoOpCommand>()); // 3: the second branch, shown below the first
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    const std::string before = RowNumber(panel, 3);
    ASSERT_TRUE(undo.Checkout(2));
    undo.Execute(std::make_unique<NoOpCommand>()); // 4: grows the first branch, above step 3's row
    EXPECT_EQ(RowNumber(panel, 3), before);
    EXPECT_EQ(RowNumber(panel, 4), "4");
}

namespace
{
// A step whose detail has two lines, as a step that changes two fields has.
class TwoFieldCommand final : public GameEngine::Editor::IEditorCommand
{
public:
    const char* GetName() const override { return "Move"; }
    std::string GetDescription() const override
    {
        return "Position: (0, 0, 0) -> (1, 0, 0)\nScale: (1, 1, 1) -> (2, 2, 2)";
    }
    void Do() override {}
    void Undo() override {}
};

// Records a drag of `entity`'s Transform to `x` as one step named "Move".
void RecordMove(UndoRedoService& undo, World& world, EntityHandle entity, float x)
{
    auto edit = undo.BeginInteractiveEdit(
        "Move", GameEngine::Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
                    &world, {entity}, GameEngine::ECS::GetComponentTypeId<Transform>(), nullptr));
    edit.Preview([&world, entity, x] { world.GetComponentForWrite<Transform>(entity)->Translate(x, 0.0f, 0.0f); });
    edit.Commit();
}

GameEngine::Components::Name MakeEntityName(std::string_view text)
{
    GameEngine::Components::Name name{};
    std::memcpy(name.value, text.data(), text.size());
    return name;
}

// The title of the newest step the history holds.
std::string NewestStepTitle(const UndoRedoService& undo)
{
    return undo.GetHistoryNodes().empty() ? std::string("none") : undo.GetHistoryNodes().back().GetTitle();
}

// Records a drop of `entity` under `destParent` at `index` as the Hierarchy records it: one step that
// holds the move and the selection the drop gives the moved entity.
void RecordHierarchyMove(UndoRedoService& undo, SelectionPanel& selection, World& world,
                         EntityHandle entity, EntityHandle destParent, std::size_t index)
{
    const EntityHandle moved[] = {entity};
    undo.BeginCompound("Reorder Entities");
    GameEngine::Editor::HierarchyMoveStates states =
        GameEngine::Editor::MoveEntitiesKeepingWorldPose(world, moved, destParent, index);
    undo.CommitAlreadyApplied(std::make_unique<GameEngine::Editor::ReparentReorderEntitiesCommand>(
        "Reparent Entities", &world, nullptr, moved, std::move(states.Before), std::move(states.After)));
    SelectInPanel(undo, selection, {1});
    undo.EndCompound();
}
} // namespace

TEST_F(UndoRedoServiceTests, NextUndoAndRedoStepsAreNamedByTheTitlesThePanelShows)
{
    using namespace GameEngine;
    World* world = GetWorld();
    const auto lamp = world->CreateEntity();
    world->AddComponentImmediate(lamp, Transform{});
    world->AddComponentImmediate(lamp, MakeEntityName("Lamp"));
    UndoRedoService undo;
    EXPECT_EQ(undo.GetNextUndoStep().Number, 0u) << "the starting state has no step to undo";
    EXPECT_TRUE(undo.GetNextUndoStep().Title.empty());
    RecordMove(undo, *world, lamp, 1.0f); // 1: the fork
    RecordMove(undo, *world, lamp, 2.0f); // 2: the first branch
    undo.Undo();
    RecordMove(undo, *world, lamp, 3.0f); // 3: the second branch, visited last
    ASSERT_TRUE(undo.Checkout(undo.GetHistoryNodes().front().Id));

    EXPECT_EQ(undo.GetNextUndoStep().Number, 1u);
    EXPECT_EQ(undo.GetNextUndoStep().Title, "Lamp: Position") << "the title, not the command's name";
    EXPECT_EQ(undo.GetNextRedoStep().Number, 3u) << "at a fork, Redo takes the branch visited last";
    EXPECT_EQ(undo.GetNextRedoStep().Title, "Lamp: Position");

    auto held = undo.BeginInteractiveEdit(
        "Move", Editor::MultiEntityUndo::MakeComponentSnapshotTarget(world, {lamp}, ECS::GetComponentTypeId<Transform>(),
                                                                     nullptr));
    held.Preview([world, lamp] { world->GetComponentForWrite<Transform>(lamp)->Translate(4.0f, 0.0f, 0.0f); });
    EXPECT_EQ(undo.GetNextUndoStep().Number, 4u) << "Undo records the held drag as step 4 first";
    EXPECT_EQ(undo.GetNextUndoStep().Title, "Lamp: Position");
    EXPECT_EQ(undo.GetNextRedoStep().Number, 0u) << "a held drag leaves nothing to redo";
    held.Cancel();
}

TEST_F(UndoRedoServiceTests, HistoryPanelShowsAStepsDetailOnOneLine)
{
    using namespace GameEngine;
    UndoRedoService undo;
    undo.Execute(std::make_unique<TwoFieldCommand>());
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    UIElement* row = panel.FindById(HashStringId("HistoryNode1"));
    ASSERT_NE(row, nullptr);
    auto* details = dynamic_cast<Label*>(row->FindById(HashStringId("HistoryDetails")));
    ASSERT_NE(details, nullptr);
    EXPECT_EQ(details->GetText(), "Position: (0, 0, 0) -> (1, 0, 0); Scale: (1, 1, 1) -> (2, 2, 2)");
    EXPECT_NE(row->GetTooltip().find("(1, 0, 0)\nScale:"), std::string::npos) << "the tooltip keeps one line per field";
}

namespace
{
// Where the connector of step 2's row crosses the line of another branch, laid out with the panel's
// sheets: the row's height, and the gaps in px between the connector and the crossed line above and
// below it. `detail` gives step 2 a detail line, which makes its row taller.
struct CrossingGaps
{
    float RowHeight = 0.0f;
    float Above = 0.0f;
    float Below = 0.0f;
};

void MeasureCrossingGaps(GameEngine::Rendering::IDevice* device, bool detail, CrossingGaps& gaps)
{
    using namespace GameEngine;
    UndoRedoService undo;
    undo.Execute(std::make_unique<NoOpCommand>()); // 1: shared ancestor
    if (detail)
        undo.Execute(std::make_unique<TwoFieldCommand>()); // 2: first branch
    else
        undo.Execute(std::make_unique<NoOpCommand>());
    undo.Execute(std::make_unique<NoOpCommand>()); // 3: nested branch
    undo.Undo();
    undo.Execute(std::make_unique<NoOpCommand>()); // 4: nested sibling; step 2's connector to it crosses step 6's line
    undo.Execute(std::make_unique<NoOpCommand>()); // 5: sibling continuation
    ASSERT_TRUE(undo.Checkout(1));
    undo.Execute(std::make_unique<NoOpCommand>()); // 6: outer branch
    UIManager ui{device};
    ui.SetLayoutSizeOverride(400, 300);
    ASSERT_NO_FATAL_FAILURE(AddHistoryPanelSheets(ui));
    auto owned = std::make_unique<UndoHistoryPanel>();
    UndoHistoryPanel* panel = owned.get();
    ui.SetRoot(std::move(owned));
    panel->SetUndoRedoService(&undo);
    for (int frame = 0; frame < 3; ++frame)
        ui.Update(1.0f / 60.0f, /*interactive=*/true);
    UIElement* fork = panel->FindById(HashStringId(HistoryRowId(2)));
    ASSERT_NE(fork, nullptr);
    const UIElement* up = nullptr;
    const UIElement* down = nullptr;
    const UIElement* connector = nullptr;
    for (const auto& part : FindHistoryBranches(*fork)->GetChildren()[1]->GetChildren())
    {
        if (part->HasClass("history-line-up-crossed"))
            up = part.get();
        else if (part->HasClass("history-line-down-crossed"))
            down = part.get();
        else if (part->HasClass("history-line-left") || part->HasClass("history-line-right"))
            connector = part.get();
    }
    ASSERT_NE(up, nullptr);
    ASSERT_NE(down, nullptr);
    ASSERT_NE(connector, nullptr);
    gaps.RowHeight = fork->GetLayoutHeight();
    gaps.Above = connector->GetLayoutY() - (up->GetLayoutY() + up->GetLayoutHeight());
    gaps.Below = down->GetLayoutY() - (connector->GetLayoutY() + connector->GetLayoutHeight());
}
} // namespace

// The gap is a fixed length, so it reads the same in a row with a detail line and in a row without one.
TEST_F(UndoRedoServiceTests, HistoryPanelLeavesTheSameGapAtACrossingInRowsOfEitherHeight)
{
    using namespace GameEngine;
    const SharedDeviceReleaseRetirement retireReleases;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device: the panel cannot lay out its text";
    CrossingGaps plain;
    CrossingGaps tall;
    ASSERT_NO_FATAL_FAILURE(MeasureCrossingGaps(device, false, plain));
    ASSERT_NO_FATAL_FAILURE(MeasureCrossingGaps(device, true, tall));
    ASSERT_GT(tall.RowHeight, plain.RowHeight + 8.0f) << "the detail line makes the row taller";
    constexpr float kTolerance = 0.5f;
    EXPECT_NEAR(plain.Above, tall.Above, kTolerance);
    EXPECT_NEAR(plain.Below, tall.Below, kTolerance);
    EXPECT_GE(plain.Above, 2.0f);
    EXPECT_GE(plain.Below, 2.0f);
}

TEST_F(UndoRedoServiceTests, HistoryPanelDisablesClearWhenTheHistoryHasNoStep)
{
    using namespace GameEngine;
    UndoRedoService undo;
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    auto* clear = dynamic_cast<Button*>(panel.FindById(HashStringId("HistoryClear")));
    ASSERT_NE(clear, nullptr);
    EXPECT_FALSE(clear->IsEnabled());
    EXPECT_EQ(clear->GetTooltip(), "Nothing to clear.");
    undo.Execute(std::make_unique<NoOpCommand>());
    EXPECT_TRUE(clear->IsEnabled());
    EXPECT_NE(clear->GetTooltip().find("cannot be undone"), std::string::npos) << clear->GetTooltip();
}

TEST_F(UndoRedoServiceTests, StepsThatCreateDuplicateOrDeleteEntitiesAreTitledByTheEntitiesWithoutTheirChildren)
{
    using namespace GameEngine;
    World* world = GetWorld();
    const auto lamp = world->CreateEntity();
    world->AddComponentImmediate(lamp, MakeEntityName("Lamp"));
    const auto bulb = world->CreateEntity();
    world->AddComponentImmediate(bulb, MakeEntityName("Bulb"));
    world->AddComponentImmediate(bulb, Parent{lamp});
    const auto rock = world->CreateEntity();
    world->AddComponentImmediate(rock, MakeEntityName("Rock"));
    UndoRedoService undo;

    undo.CommitAlreadyApplied(std::make_unique<Editor::DuplicateEntitiesCommand>(
        "Create Entity", Editor::NewEntitiesKind::Created, world, nullptr, std::vector<EntityHandle>{lamp, bulb},
        nullptr, nullptr));
    EXPECT_EQ(NewestStepTitle(undo), "Created: Lamp");
    undo.CommitAlreadyApplied(std::make_unique<Editor::DuplicateEntitiesCommand>(
        "Duplicate Entities", Editor::NewEntitiesKind::Duplicated, world, nullptr,
        std::vector<EntityHandle>{lamp, bulb, rock}, nullptr, nullptr));
    EXPECT_EQ(NewestStepTitle(undo), "Duplicated: Lamp and 1 more");
    undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete Entities", world, nullptr,
                                                                 std::vector<EntityHandle>{lamp, bulb}));
    EXPECT_EQ(NewestStepTitle(undo), "Deleted: Lamp");
    undo.Undo();
}

TEST_F(UndoRedoServiceTests, AStepOnAnEntityAndItsGrandchildIsTitledByTheEntityOnly)
{
    using namespace GameEngine;
    World* world = GetWorld();
    const auto lamp = world->CreateEntity();
    world->AddComponentImmediate(lamp, MakeEntityName("Lamp"));
    const auto bulb = world->CreateEntity();
    world->AddComponentImmediate(bulb, MakeEntityName("Bulb"));
    world->AddComponentImmediate(bulb, Parent{lamp});
    const auto filament = world->CreateEntity();
    world->AddComponentImmediate(filament, MakeEntityName("Filament"));
    world->AddComponentImmediate(filament, Parent{bulb});
    UndoRedoService undo;

    // The selection skips the bulb between them.
    undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete Entities", world, nullptr,
                                                                 std::vector<EntityHandle>{lamp, filament}));
    EXPECT_EQ(NewestStepTitle(undo), "Deleted: Lamp");
    undo.Undo();
}

TEST_F(UndoRedoServiceTests, StepsThatRenameOrReparentAnEntityAreTitledByTheEntity)
{
    using namespace GameEngine;
    World* world = GetWorld();
    const auto lamp = world->CreateEntity();
    world->AddComponentImmediate(lamp, MakeEntityName("Lamp"));
    world->AddComponentImmediate(lamp, Transform{});
    const auto shelf = world->CreateEntity();
    world->AddComponentImmediate(shelf, MakeEntityName("Shelf"));
    world->AddComponentImmediate(shelf, Transform{});
    UndoRedoService undo;

    ASSERT_TRUE(Editor::CommitEntityRename(*world, lamp, "Lantern", &undo, nullptr));
    EXPECT_EQ(NewestStepTitle(undo), "Renamed: Lantern");

    SelectionPanel selection;
    RecordHierarchyMove(undo, selection, *world, lamp, shelf, 0);
    EXPECT_EQ(NewestStepTitle(undo), "Reparented: Lantern");
}

TEST_F(UndoRedoServiceTests, AReorderWithinOneParentIsTitledByTheMovedEntity)
{
    using namespace GameEngine;
    World* world = GetWorld();
    const auto lamp = world->CreateEntity();
    world->AddComponentImmediate(lamp, MakeEntityName("Lamp"));
    world->AddComponentImmediate(lamp, Transform{});
    const auto shelf = world->CreateEntity();
    world->AddComponentImmediate(shelf, MakeEntityName("Shelf"));
    world->AddComponentImmediate(shelf, Transform{});
    UndoRedoService undo;
    SelectionPanel selection;

    RecordHierarchyMove(undo, selection, *world, shelf, EntityHandle{}, 0);
    EXPECT_EQ(NewestStepTitle(undo), "Reordered: Shelf") << "the siblings the move renumbered are not named";
}

namespace
{
// Unreflected component with reusable tail padding, sized past arm64 register-return width.
struct UnreflectedPaddedComponent
{
    float First = 1.0f;
    float Second = 2.0f;
    float Third = 3.0f;
    float Fourth = 4.0f;
    float Fifth = 5.0f;
    bool Flag = false;
};
} // namespace

// A reflected component edit whose only byte changes are in interior or tail padding records no undo step.
TEST_F(UndoRedoServiceTests, ComponentSnapshotEditIgnoringPaddingRecordsNoUndoStep)
{
    using GameEngine::Components::SkyEnvironment;
    using GameEngine::Components::StarShapeKind;

    constexpr std::size_t kInteriorGapStart = offsetof(SkyEnvironment, Mode) + sizeof(SkyEnvironment::Mode);
    constexpr std::size_t kInteriorGapEnd = offsetof(SkyEnvironment, GradientSkyTopColor);
    constexpr std::size_t kTailStart = offsetof(SkyEnvironment, StarShape) + sizeof(SkyEnvironment::StarShape);
    ASSERT_LT(kInteriorGapStart, kInteriorGapEnd);
    ASSERT_LT(kTailStart, sizeof(SkyEnvironment));

    World* world = GetWorld();
    const EntityHandle primary = world->CreateEntity();
    const EntityHandle peer = world->CreateEntity();
    world->AddComponentImmediate(primary, SkyEnvironment{});
    world->AddComponentImmediate(peer, SkyEnvironment{});
    constexpr GameEngine::ECS::ComponentTypeId kSkyType = GameEngine::ECS::GetComponentTypeId<SkyEnvironment>();

    UndoRedoService undo;
    auto target = GameEngine::Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
        world, {primary, peer}, kSkyType, nullptr);

    constexpr std::uint8_t kInteriorFlipMask = 0x5Au;
    constexpr std::uint8_t kTailFlipMask = 0xA5u;
    auto paddingEdit = undo.BeginInteractiveEdit("Edit Sky Padding", target);
    ASSERT_TRUE(static_cast<bool>(paddingEdit));
    paddingEdit.Preview([world, primary, peer]() {
        for (const EntityHandle entity : {primary, peer})
        {
            std::vector<std::uint8_t> bytes;
            ASSERT_TRUE(world->CaptureComponentBytes(entity, kSkyType, bytes));
            for (std::size_t offset = kInteriorGapStart; offset < kInteriorGapEnd; ++offset)
                bytes[offset] ^= kInteriorFlipMask;
            for (std::size_t offset = kTailStart; offset < bytes.size(); ++offset)
                bytes[offset] ^= kTailFlipMask;
            ASSERT_TRUE(world->SetComponentBytesImmediate(entity, kSkyType, bytes.data(), bytes.size()));
        }
    });
    paddingEdit.Commit();
    EXPECT_EQ(undo.GetUndoCount(), 0u);

    auto fieldEdit = undo.BeginInteractiveEdit("Edit Sky Star Shape", target);
    ASSERT_TRUE(static_cast<bool>(fieldEdit));
    fieldEdit.Preview([world, peer]() {
        world->GetComponentForWrite<SkyEnvironment>(peer)->StarShape = StarShapeKind::Sparkle;
    });
    fieldEdit.Commit();
    ASSERT_EQ(undo.GetUndoCount(), 1u);

    undo.Undo();
    EXPECT_EQ(world->GetComponent<SkyEnvironment>(peer)->StarShape, StarShapeKind::Point);
    undo.Redo();
    EXPECT_EQ(world->GetComponent<SkyEnvironment>(peer)->StarShape, StarShapeKind::Sparkle);
}

// Inspector row handlers copy stored component bytes whole, so unreflected padded components keep their tail bytes.
TEST_F(UndoRedoServiceTests, InteractiveRowHandlersPreservePaddingOfUnreflectedComponent)
{
    constexpr std::uint8_t kPaddingFill = 0xA5u;
    constexpr std::size_t kTailStart =
        offsetof(UnreflectedPaddedComponent, Flag) + sizeof(UnreflectedPaddedComponent::Flag);
    ASSERT_LT(kTailStart, sizeof(UnreflectedPaddedComponent));

    World* world = GetWorld();
    const EntityHandle entity = world->CreateEntity();
    alignas(UnreflectedPaddedComponent) std::byte storage[sizeof(UnreflectedPaddedComponent)];
    std::memset(storage, kPaddingFill, sizeof(storage));
    auto* authored = new (storage) UnreflectedPaddedComponent;
    world->AddComponentImmediate(entity, *authored);

    const GameEngine::ECS::ComponentTypeId typeId = GameEngine::ECS::GetComponentTypeId<UnreflectedPaddedComponent>();
    std::vector<std::uint8_t> beforeBytes;
    ASSERT_TRUE(world->CaptureComponentBytes(entity, typeId, beforeBytes));

    UndoRedoService undo;
    auto handlers = GameEngine::InspectorDrag::MakeComponentInteractiveHandlers<UnreflectedPaddedComponent, float>(
        world, entity, nullptr, &undo, "Change Value",
        [](UnreflectedPaddedComponent& component, float nextValue) { component.First = nextValue; }, {});

    handlers.Preview(7.0f);
    EXPECT_FLOAT_EQ(world->GetComponent<UnreflectedPaddedComponent>(entity)->First, 7.0f);
    handlers.Preview(1.0f);
    handlers.Commit(1.0f);

    std::vector<std::uint8_t> afterBytes;
    ASSERT_TRUE(world->CaptureComponentBytes(entity, typeId, afterBytes));
    EXPECT_EQ(afterBytes, beforeBytes);
    EXPECT_EQ(undo.GetUndoCount(), 0u);
}

namespace UndoFoldProbe
{
struct PaddedArrayElement
{
    std::uint8_t Tag = 1;
    std::uint32_t Value = 2;
    std::uint8_t Flag = 3;
};

struct PaddedArrayComponent
{
    std::uint32_t Header = 7;
    PaddedArrayElement Items[2]{};
};

struct CountingDefaultComponent
{
    static inline int s_DefaultConstructCount = 0;

    float First = 1.0f;
    float Second = 2.0f;
    bool Flag = false;

    CountingDefaultComponent() { ++s_DefaultConstructCount; }
    CountingDefaultComponent(const CountingDefaultComponent&) = default;
    CountingDefaultComponent& operator=(const CountingDefaultComponent&) = default;
};
static_assert(std::is_trivially_copyable_v<CountingDefaultComponent>);

struct ScopedProbeRegistration
{
    GameEngine::ECS::ComponentTypeId TypeId = 0;
    GameEngine::ECS::World* TargetWorld = nullptr;
    GameEngine::ECS::EntityHandle Entity{};

    ~ScopedProbeRegistration()
    {
        if (TargetWorld && Entity.IsValid() && TargetWorld->IsValid(Entity))
            TargetWorld->DestroyEntityImmediate(Entity);
        if (TypeId == 0)
            return;
        GameEngine::ECS::ComponentFieldRegistry::UnregisterForTests(TypeId);
        GameEngine::ECS::ComponentFactory::UnregisterForTests(TypeId);
        GameEngine::ECS::ComponentRegistry::UnregisterComponentForTests(TypeId);
    }
};
} // namespace UndoFoldProbe

GE_REFLECT(UndoFoldProbe::PaddedArrayElement, Tag, Value, Flag);
GE_REFLECT(UndoFoldProbe::PaddedArrayComponent, Header, Items);

// A blob/script component with a partial field table compares whole bytes, so changing a private byte records an undo step.
TEST_F(UndoRedoServiceTests, BlobScriptComponentEditOutsideReflectedFieldsRecordsUndoStep)
{
    struct ScriptComponentProbe
    {
        float PublicValue = 1.0f;
        std::int32_t PrivateState = 10;
    };

    constexpr const char* kBlobName = "Probe.UndoServiceScriptBlob";
    const GameEngine::ECS::ComponentTypeId blobType =
        GameEngine::ECS::ComponentRegistry::RegisterBlobComponent(kBlobName, sizeof(ScriptComponentProbe));
    ASSERT_NE(blobType, 0u);
    World* world = GetWorld();
    const EntityHandle entity = world->CreateEntity();
    const UndoFoldProbe::ScopedProbeRegistration blobCleanup{blobType, world, entity};
    const GameEngine::ECS::FieldInfo partialFields[] = {
        GameEngine::ECS::FieldInfo{"PublicValue",
                                   static_cast<std::uint32_t>(offsetof(ScriptComponentProbe, PublicValue)),
                                   sizeof(ScriptComponentProbe::PublicValue), GameEngine::ECS::FieldTypeId::Float},
    };
    GameEngine::ECS::ComponentFieldRegistry::RegisterOwned(blobType, partialFields, kBlobName);

    const ScriptComponentProbe initial{};
    ASSERT_TRUE(world->SetComponentBytesImmediate(entity, blobType, &initial, sizeof(initial)));

    UndoRedoService undo;
    auto target = GameEngine::Editor::MultiEntityUndo::MakeComponentSnapshotTarget(world, {entity}, blobType, nullptr);
    auto edit = undo.BeginInteractiveEdit("Edit Script Blob", target);
    ASSERT_TRUE(static_cast<bool>(edit));
    edit.Preview([world, entity, blobType, initial]() {
        ScriptComponentProbe updated = initial;
        updated.PrivateState = 42;
        ASSERT_TRUE(world->SetComponentBytesImmediate(entity, blobType, &updated, sizeof(updated)));
    });
    edit.Commit();
    ASSERT_EQ(undo.GetUndoCount(), 1u);

    undo.Undo();
    std::vector<std::uint8_t> restoredBytes;
    ASSERT_TRUE(world->CaptureComponentBytes(entity, blobType, restoredBytes));
    ScriptComponentProbe restored{};
    ASSERT_EQ(restoredBytes.size(), sizeof(restored));
    std::memcpy(&restored, restoredBytes.data(), sizeof(restored));
    EXPECT_EQ(restored.PrivateState, 10);

    undo.Redo();
    ASSERT_TRUE(world->CaptureComponentBytes(entity, blobType, restoredBytes));
    std::memcpy(&restored, restoredBytes.data(), sizeof(restored));
    EXPECT_EQ(restored.PrivateState, 42);
}

// A reflected component with a fixed-size array of a padded element struct ignores element padding and records sub-field edits.
TEST_F(UndoRedoServiceTests, StructArrayComponentEditIgnoresElementPaddingAndRecordsFieldChange)
{
    using UndoFoldProbe::PaddedArrayComponent;
    using UndoFoldProbe::PaddedArrayElement;
    using UndoFoldProbe::ScopedProbeRegistration;

    constexpr std::size_t kElementInteriorStart =
        offsetof(PaddedArrayElement, Tag) + sizeof(PaddedArrayElement::Tag);
    constexpr std::size_t kElementInteriorEnd = offsetof(PaddedArrayElement, Value);
    constexpr std::size_t kElementTailStart =
        offsetof(PaddedArrayElement, Flag) + sizeof(PaddedArrayElement::Flag);
    ASSERT_LT(kElementInteriorStart, kElementInteriorEnd);
    ASSERT_LT(kElementTailStart, sizeof(PaddedArrayElement));

    constexpr GameEngine::ECS::ComponentTypeId kElementType =
        GameEngine::ECS::GetComponentTypeId<PaddedArrayElement>();
    constexpr GameEngine::ECS::ComponentTypeId kOwnerType =
        GameEngine::ECS::GetComponentTypeId<PaddedArrayComponent>();
    ASSERT_EQ(GameEngine::ECS::ComponentRegistry::GetComponentInfo(kElementType), nullptr);

    World* world = GetWorld();
    const EntityHandle entity = world->CreateEntity();
    const ScopedProbeRegistration elementCleanup{kElementType};
    const ScopedProbeRegistration ownerCleanup{kOwnerType, world, entity};

    GameEngine::ECS::ComponentFieldRegistry::Register(kElementType,
                                                      GameEngine::ECS::GetReflectedFields<PaddedArrayElement>(),
                                                      GameEngine::ECS::ComponentTypeName<PaddedArrayElement>());
    const PaddedArrayElement elementDefaults{};
    GameEngine::ECS::ComponentFactory::RegisterDefaultBytes(kElementType, &elementDefaults, sizeof(elementDefaults),
                                                            false);

    GameEngine::ECS::ComponentFieldRegistry::Register(kOwnerType,
                                                      GameEngine::ECS::GetReflectedFields<PaddedArrayComponent>(),
                                                      GameEngine::ECS::ComponentTypeName<PaddedArrayComponent>());
    const PaddedArrayComponent ownerDefaults{};
    GameEngine::ECS::ComponentFactory::RegisterDefaultBytes(kOwnerType, &ownerDefaults, sizeof(ownerDefaults), false);

    world->AddComponentImmediate(entity, PaddedArrayComponent{});

    UndoRedoService undo;
    auto target = GameEngine::Editor::MultiEntityUndo::MakeComponentSnapshotTarget(world, {entity}, kOwnerType, nullptr);

    constexpr std::uint8_t kPaddingFlipMask = 0xA5u;
    constexpr std::size_t kItemsOffset = offsetof(PaddedArrayComponent, Items);
    auto paddingEdit = undo.BeginInteractiveEdit("Edit Element Padding", target);
    ASSERT_TRUE(static_cast<bool>(paddingEdit));
    paddingEdit.Preview([world, entity]() {
        std::vector<std::uint8_t> bytes;
        ASSERT_TRUE(world->CaptureComponentBytes(entity, kOwnerType, bytes));
        for (std::size_t offset = kElementInteriorStart; offset < kElementInteriorEnd; ++offset)
            bytes[kItemsOffset + offset] ^= kPaddingFlipMask;
        for (std::size_t offset = kElementTailStart; offset < sizeof(PaddedArrayElement); ++offset)
            bytes[kItemsOffset + sizeof(PaddedArrayElement) + offset] ^= kPaddingFlipMask;
        ASSERT_TRUE(world->SetComponentBytesImmediate(entity, kOwnerType, bytes.data(), bytes.size()));
    });
    paddingEdit.Commit();
    EXPECT_EQ(undo.GetUndoCount(), 0u);

    auto fieldEdit = undo.BeginInteractiveEdit("Edit Element Field", target);
    ASSERT_TRUE(static_cast<bool>(fieldEdit));
    fieldEdit.Preview([world, entity]() {
        world->GetComponentForWrite<PaddedArrayComponent>(entity)->Items[1].Flag = 9u;
    });
    fieldEdit.Commit();
    ASSERT_EQ(undo.GetUndoCount(), 1u);

    undo.Undo();
    EXPECT_EQ(world->GetComponent<PaddedArrayComponent>(entity)->Items[1].Flag, 3u);
    undo.Redo();
    EXPECT_EQ(world->GetComponent<PaddedArrayComponent>(entity)->Items[1].Flag, 9u);
}

// Interactive row preview and commit copy-construct from the stored component rather than default-constructing it.
TEST_F(UndoRedoServiceTests, InteractiveRowHandlersDoNotDefaultConstructComponentOnPreviewOrCommit)
{
    using UndoFoldProbe::CountingDefaultComponent;

    World* world = GetWorld();
    const EntityHandle primary = world->CreateEntity();
    const EntityHandle peer = world->CreateEntity();
    const CountingDefaultComponent initial{};
    world->AddComponentImmediate(primary, initial);
    world->AddComponentImmediate(peer, initial);

    UndoRedoService undo;
    auto handlers = GameEngine::InspectorDrag::MakeComponentInteractiveHandlers<CountingDefaultComponent, float>(
        world, primary, nullptr, &undo, "Change Value",
        [](CountingDefaultComponent& component, float nextValue) { component.First = nextValue; }, {peer});

    CountingDefaultComponent::s_DefaultConstructCount = 0;
    handlers.Preview(4.0f);
    handlers.Preview(8.0f);
    handlers.Commit(8.0f);

    EXPECT_EQ(CountingDefaultComponent::s_DefaultConstructCount, 0);
    EXPECT_FLOAT_EQ(world->GetComponent<CountingDefaultComponent>(primary)->First, 8.0f);
    EXPECT_FLOAT_EQ(world->GetComponent<CountingDefaultComponent>(peer)->First, 8.0f);
    EXPECT_EQ(undo.GetUndoCount(), 1u);
}
