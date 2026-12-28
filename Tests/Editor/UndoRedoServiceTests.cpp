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
#include "EditorContext.h"
#include "EditorContextMenu/InterceptableContextMenu.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Memory/AllocationCountScope.h"
#include "InspectorRegistry.h"
#include "Editor/Entities/ComponentEnabledToggle.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "Inspectors/AnimatorInspector.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "Inspectors/TransformInspector.h"
#include "Panels/ConfirmActionModal.h"
#include "PlayMode/PlayModeManager.h"
#include "Panels/UndoHistory/HistoryRow.h"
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
#include "UndoStepAt.h"
#include "Types/PathUtils.h"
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
#include "UI/Controls/ListView.h"
#include "UI/Controls/Mount.h"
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
    EXPECT_STREQ(NewestUndoStep(svc).GetName(), "Switch Audio Emitter off (3 entities)")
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
    EXPECT_STREQ(NewestUndoStep(svc).GetName(), "Switch Animator off");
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
    EXPECT_STREQ(NewestUndoStep(svc).GetName(), "Switch Flatten off");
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
    EXPECT_STREQ(NewestUndoStep(undo).GetName(), "Transform Position");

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
    EXPECT_STREQ(NewestUndoStep(undo).GetName(), "Reset Local Scale");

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
    EXPECT_STREQ(NewestUndoStep(undo).GetName(), "Reset Local Scale");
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
        EXPECT_STREQ(NewestUndoStep(undo).GetName(), undoName);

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

namespace
{

// The inspector row of the first label under `node` whose text is `text`, or null.
UIElement* RowOfLabel(UIElement* node, const std::string& text)
{
    if (!node)
        return nullptr;
    if (auto* label = dynamic_cast<GameEngine::Label*>(node); label && label->GetText() == text)
        return GameEngine::InspectorUI::RowOfControl(label);
    for (const auto& child : node->GetChildren())
        if (UIElement* row = RowOfLabel(child.get(), text))
            return row;
    return nullptr;
}

// The Animator inspector of `entity` under `root`, built with `editor` as the editor's context. `refreshes`, when
// given, gets the inspector's refresh callbacks.
void BuildAnimatorInspector(World* world, EntityHandle entity, UIElement& root, const GameEngine::EditorContext* editor,
                            std::vector<std::function<void()>>* refreshes = nullptr)
{
    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<GameEngine::Components::Animator>();
    ASSERT_NE(inspector, nullptr);
    InspectorContext context{};
    context.Parent = &root;
    context.World = world;
    context.Entity = entity;
    context.EditorCtx = editor;
    context.SimulationRefreshCallbacks = refreshes;
    (*inspector)(context);
}

} // namespace

// The game poses a character in play mode, and the start of play stops every preview: the Animator's Preview row is
// inactive there, with the reason. In edit mode the row takes input.
TEST_F(UndoRedoServiceTests, TheAnimatorPreviewRowIsInactiveInPlayMode)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);
    GameEngine::RegisterAnimatorInspector();
    Entity entity = world->Create();
    entity.Set(GameEngine::Components::Animator{});
    world->ProcessCommands();

    UIElement editRoot("EditRoot");
    BuildAnimatorInspector(world, entity.GetHandle(), editRoot, nullptr);
    UIElement* editRow = RowOfLabel(&editRoot, "Preview");
    ASSERT_NE(editRow, nullptr);
    EXPECT_TRUE(editRow->IsEnabled()) << "the Preview row takes no input in edit mode";

    GameEngine::Editor::PlayModeManager playMode;
    playMode.SetWorld(world);
    playMode.EnterPlayMode();
    ASSERT_TRUE(playMode.IsPlayingOrPaused());
    GameEngine::EditorContext editor;
    editor.PlayMode = &playMode;
    UIElement playRoot("PlayRoot");
    BuildAnimatorInspector(world, entity.GetHandle(), playRoot, &editor);
    UIElement* playRow = RowOfLabel(&playRoot, "Preview");
    ASSERT_NE(playRow, nullptr);
    EXPECT_FALSE(playRow->IsEnabled()) << "a preview can start or stop while the game poses the character";

    // A paused game still poses the character.
    playMode.TogglePause();
    ASSERT_TRUE(playMode.IsPaused());
    UIElement pauseRoot("PauseRoot");
    BuildAnimatorInspector(world, entity.GetHandle(), pauseRoot, &editor);
    UIElement* pauseRow = RowOfLabel(&pauseRoot, "Preview");
    ASSERT_NE(pauseRow, nullptr);
    EXPECT_FALSE(pauseRow->IsEnabled()) << "a preview can start or stop while the game is paused";
    playMode.ExitPlayMode();
}

// The start of play can leave the inspector as it was built in edit mode: its refresh makes the Preview row inactive
// while the game plays or is paused, and active again in edit mode.
TEST_F(UndoRedoServiceTests, TheAnimatorPreviewRowFollowsTheStartAndTheEndOfPlay)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);
    GameEngine::RegisterAnimatorInspector();
    Entity entity = world->Create();
    entity.Set(GameEngine::Components::Animator{});
    world->ProcessCommands();
    GameEngine::Editor::PlayModeManager playMode;
    playMode.SetWorld(world);
    GameEngine::EditorContext editor;
    editor.PlayMode = &playMode;
    UIElement root("Root");
    std::vector<std::function<void()>> refreshes;
    BuildAnimatorInspector(world, entity.GetHandle(), root, &editor, &refreshes);
    UIElement* row = RowOfLabel(&root, "Preview");
    ASSERT_NE(row, nullptr);
    ASSERT_TRUE(row->IsEnabled()) << "premise: the row takes input in edit mode";
    ASSERT_FALSE(refreshes.empty());

    playMode.EnterPlayMode();
    ASSERT_TRUE(playMode.IsPlayingOrPaused());
    for (const std::function<void()>& refresh : refreshes)
        refresh();
    EXPECT_FALSE(row->IsEnabled()) << "the row takes input after play starts";

    // A paused game still poses the character.
    playMode.TogglePause();
    ASSERT_TRUE(playMode.IsPaused());
    for (const std::function<void()>& refresh : refreshes)
        refresh();
    EXPECT_FALSE(row->IsEnabled()) << "the row takes input while the game is paused";

    playMode.ExitPlayMode();
    for (const std::function<void()>& refresh : refreshes)
        refresh();
    EXPECT_TRUE(row->IsEnabled()) << "the row stays inactive after play ends";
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
    EXPECT_STREQ(NewestUndoStep(undo).GetName(), "Change Animator Speed Scale");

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

namespace
{
// A command whose first undo gets no memory.
class ShortOfMemoryCommand final : public GameEngine::Editor::IEditorCommand
{
public:
    const char* GetName() const override { return "Short Of Memory"; }
    void Do() override {}
    void Undo() override
    {
        if (!std::exchange(m_WasTried, true))
            throw std::bad_alloc();
    }

private:
    bool m_WasTried = false;
};
} // namespace

// An undo that throws keeps its step, and the history takes the next undo and the next edit.
TEST_F(UndoRedoServiceTests, AnUndoThatThrowsKeepsItsStepAndTheHistoryGoesOn)
{
    UndoRedoService undo;
    undo.Execute(std::make_unique<ShortOfMemoryCommand>());
    EXPECT_THROW(undo.Undo(), std::bad_alloc);
    EXPECT_FALSE(undo.GetAnnouncedEditEntryId().has_value());
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    undo.Undo();
    EXPECT_EQ(undo.GetUndoCount(), 0u);
    undo.Execute(std::make_unique<NoOpCommand>());
    EXPECT_EQ(undo.GetUndoCount(), 1u);
}

// A jump whose second step throws stays at that step, so the next jump does not undo the first step again.
TEST_F(UndoRedoServiceTests, AJumpThatThrowsStaysAtTheStepThatThrew)
{
    UndoRedoService undo;
    undo.Execute(std::make_unique<NoOpCommand>());
    undo.Execute(std::make_unique<ShortOfMemoryCommand>());
    const UndoRedoService::NodeId threw = undo.GetCurrentNodeId();
    undo.Execute(std::make_unique<NoOpCommand>());
    EXPECT_THROW((void)undo.Checkout(undo.GetRootNodeId()), std::bad_alloc);
    EXPECT_EQ(undo.GetCurrentNodeId(), threw);
    EXPECT_EQ(undo.GetRedoCount(), 1u);
    EXPECT_TRUE(undo.Checkout(undo.GetRootNodeId()));
    EXPECT_EQ(undo.GetUndoCount(), 0u);
    EXPECT_EQ(undo.GetRedoCount(), 3u);
}

// Play mode detaches the edit history on enter and re-attaches it on exit; the
// History panel and get_undo_stack read the timestamps after that round trip.
TEST_F(UndoRedoServiceTests, DetachAttachHistoryPreservesUndoTimestamps)
{
    UndoRedoService svc;
    svc.Execute(std::make_unique<NoOpCommand>());
    svc.Execute(std::make_unique<NoOpCommand>());
    ASSERT_EQ(svc.GetUndoCount(), 2u);

    const auto first = UndoStepAt(svc, 0).Timestamp;
    const auto second = UndoStepAt(svc, 1).Timestamp;
    ASSERT_NE(first, std::chrono::system_clock::time_point{});
    ASSERT_NE(second, std::chrono::system_clock::time_point{});

    UndoRedoService::History history = svc.DetachHistory();
    EXPECT_EQ(svc.GetUndoCount(), 0u);
    svc.AttachHistory(std::move(history));

    ASSERT_EQ(svc.GetUndoCount(), 2u);
    EXPECT_EQ(UndoStepAt(svc, 0).Timestamp, first);
    EXPECT_EQ(UndoStepAt(svc, 1).Timestamp, second);
}

// A step's id travels with it: undone, redone, and through play mode's detach, on either
// stack; the AI Assistant's ledger names its steps by these ids.
TEST_F(UndoRedoServiceTests, AnEntryKeepsItsIdThroughUndoRedoAndDetach)
{
    UndoRedoService svc;
    svc.Execute(std::make_unique<NoOpCommand>());
    svc.Execute(std::make_unique<NoOpCommand>());
    const std::uint64_t first = svc.GetUndoPath().at(0);
    const std::uint64_t second = svc.GetUndoPath().at(1);
    ASSERT_NE(first, 0u);
    ASSERT_NE(second, 0u);
    ASSERT_NE(first, second);

    svc.Undo();
    EXPECT_EQ(svc.GetRedoPath().at(0), second);
    svc.Redo();
    EXPECT_EQ(svc.GetUndoPath().at(1), second);

    svc.Undo();
    svc.AttachHistory(svc.DetachHistory());
    EXPECT_EQ(svc.GetUndoPath().at(0), first);
    EXPECT_EQ(svc.GetRedoPath().at(0), second);
    svc.Redo();
    EXPECT_EQ(svc.GetUndoPath().at(1), second);

    svc.Undo();
    svc.Execute(std::make_unique<NoOpCommand>());
    EXPECT_NE(svc.GetUndoPath().at(1), second) << "an id is never reused";
}

TEST_F(UndoRedoServiceTests, TrimmingTheHistoryDropsTheOldestIds)
{
    UndoRedoService svc(UndoRedoService::Config{2});
    svc.Execute(std::make_unique<NoOpCommand>());
    svc.Execute(std::make_unique<NoOpCommand>());
    const std::uint64_t second = svc.GetUndoPath().at(1);
    svc.Execute(std::make_unique<NoOpCommand>());

    ASSERT_EQ(svc.GetUndoCount(), 2u);
    EXPECT_EQ(svc.GetUndoPath().at(0), second);
    EXPECT_GT(svc.GetUndoPath().at(1), second);
}

namespace
{
// The allocations of one more edit in a history that is full at `limit` steps.
std::uint64_t AllocationsOfAnEditAtTheLimit(std::size_t limit)
{
    UndoRedoService svc(UndoRedoService::Config{limit});
    for (std::size_t step = 0; step < limit + 2; ++step)
        svc.Execute(std::make_unique<NoOpCommand>());
    auto command = std::make_unique<NoOpCommand>();
    const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
    svc.Execute(std::move(command));
    return scope.Count();
}
} // namespace

// An edit in a full history removes the oldest step and does no work for each step that stays.
TEST_F(UndoRedoServiceTests, AnEditInAFullHistoryAllocatesTheSameAtEachLimit)
{
    AllocationsOfAnEditAtTheLimit(4); // the first call allocates what a process allocates once
    EXPECT_EQ(AllocationsOfAnEditAtTheLimit(1024), AllocationsOfAnEditAtTheLimit(4));
}

// The editor asks these for each change of a component and for each change of the history.
TEST_F(UndoRedoServiceTests, TheNewestStepAndTheNextRedoAreKnownWithoutAWalk)
{
    UndoRedoService svc;
    EXPECT_EQ(svc.GetNewestStepId(), 0u) << "an empty history has no step";
    for (int step = 0; step < 64; ++step)
        svc.Execute(std::make_unique<NoOpCommand>());
    const std::uint64_t newest = svc.GetCurrentNodeId();
    EXPECT_EQ(svc.GetNewestStepId(), newest);
    ASSERT_TRUE(svc.Checkout(svc.GetHistoryNodes().front().Id));
    {
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        EXPECT_EQ(svc.GetNewestStepId(), svc.GetHistoryNodes().front().Id);
        EXPECT_TRUE(svc.CanRedo());
        EXPECT_FALSE(svc.CanJoinTop()) << "a later step was made on this one";
        EXPECT_EQ(scope.Count(), 0u);
    }
    svc.Undo();
    EXPECT_EQ(svc.GetNewestStepId(), 0u) << "nothing to undo at the starting state";
    EXPECT_TRUE(svc.CanRedo());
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

namespace
{
// Shows `panel` as a Mount does. The panel then plans its rows when the history changed since the last plan.
void ShowRows(GameEngine::UndoHistoryPanel& panel)
{
    panel.OnMountVisibilityChanged(true);
}

std::string HistoryRowId(std::uint64_t id)
{
    return "HistoryNode" + std::to_string(id);
}

// The number of rows the panel's list has, in view or not; -1 when the panel has no list.
int HistoryRowCount(GameEngine::UndoHistoryPanel& panel)
{
    auto* list = dynamic_cast<GameEngine::ListView*>(panel.FindById(GameEngine::HashStringId("HistoryList")));
    return list ? list->GetItemCount() : -1;
}

// Every row of `undo`'s history, bound as the panel's list binds the rows in view, without a layout. Each row shows
// another step first, as a row does after a scroll, so a part that stays from that step fails the test that reads it.
class HistoryRows final : public GameEngine::UIElement
{
public:
    explicit HistoryRows(UndoRedoService& undo) : m_Undo(undo) { Show(); }

    void Show()
    {
        using GameEngine::Editor::HistoryRow;
        const std::vector<GameEngine::Editor::HistoryRowPlan> plans = GameEngine::Editor::PlanHistoryRows(m_Undo);
        while (GetChildren().size() > plans.size())
            RemoveChild(GetChildren().back().get());
        while (GetChildren().size() < plans.size())
            AddChild(std::make_unique<HistoryRow>([this](std::uint64_t id) { m_Undo.Checkout(id); }));
        for (std::size_t row = 0; row < plans.size(); ++row)
        {
            auto& element = static_cast<HistoryRow&>(*GetChildren()[row]);
            element.Show(plans[plans.size() - 1 - row], m_Undo);
            element.Show(plans[row], m_Undo);
        }
    }

    // The button that shows the step of row `row`.
    GameEngine::UIElement& Step(std::size_t row) const { return *GetChildren()[row]->GetChildren().front(); }

    std::vector<std::string> StepIds() const
    {
        std::vector<std::string> ids;
        for (std::size_t row = 0; row < GetChildren().size(); ++row)
            ids.push_back(Step(row).GetId());
        return ids;
    }

private:
    UndoRedoService& m_Undo;
};
} // namespace

namespace
{
// Clicks a history row inside event dispatch, as the editor's pointer does.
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
            if (part->HasClass("history-node-mark") && !part->HasClass("hidden"))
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
            if (part->HasClass("history-node-mark") && !part->HasClass("hidden"))
                return static_cast<int>(lane);
    return -1;
}

// The classes of each shown line and mark of a row's gutter, one column after the other.
std::string ShownGutter(GameEngine::UIElement& row)
{
    std::string shown;
    for (const auto& lane : FindHistoryBranches(row)->GetChildren())
    {
        shown += "|";
        for (const auto& part : lane->GetChildren())
        {
            if (part->HasClass("hidden"))
                continue;
            std::vector<std::string> classes = part->GetClasses();
            std::sort(classes.begin(), classes.end());
            for (const std::string& name : classes)
                shown += " " + name;
        }
    }
    return shown;
}

// The lines and the mark that a column of the gutter shows.
std::size_t ShownPartCount(const GameEngine::UIElement& lane)
{
    std::size_t shown = 0;
    for (const auto& part : lane.GetChildren())
        shown += !part->HasClass("hidden");
    return shown;
}
}

TEST_F(UndoRedoServiceTests, HistoryPanelKeepsLongLinearChainsInOneLane)
{
    using namespace GameEngine;
    UndoRedoService undo;
    constexpr int kChainLength = 128;
    for (int action = 0; action < kChainLength; ++action)
        undo.Execute(std::make_unique<NoOpCommand>());
    HistoryRows rows(undo);
    ASSERT_EQ(rows.GetChildren().size(), kChainLength + 1u);
    for (std::size_t index = 0; index < rows.GetChildren().size(); ++index)
    {
        UIElement* row = &rows.Step(index);
        auto* button = dynamic_cast<Button*>(row);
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

// A document resolves a reference by the revision that a step reached, not by the end of the Checkout.
TEST_F(UndoRedoServiceTests, EachReplayedStepNamesTheRevisionThatItReached)
{
    using namespace GameEngine;
    UndoRedoService undo;
    for (int step = 0; step < 3; ++step)
        undo.Execute(std::make_unique<NoOpCommand>()); // 1, 2, 3
    EXPECT_EQ(undo.GetNewestNodeId(), 3u);
    std::vector<UndoRedoService::NodeId> reached;
    const EventSubscription replayed =
        undo.StepReplayed().Subscribe([&] { reached.push_back(undo.GetCurrentNodeId()); });
    ASSERT_TRUE(undo.Checkout(1));
    EXPECT_EQ(undo.GetNewestNodeId(), 3u);
    ASSERT_TRUE(undo.Checkout(3));
    EXPECT_EQ(reached, (std::vector<UndoRedoService::NodeId>{2, 1, 2, 3}));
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
    HistoryRows rows(undo);
    const std::vector<std::string> expectedOrder = {"HistoryNode0", "HistoryNode1", "HistoryNode2", "HistoryNode3",
                                                    "HistoryNode4", "HistoryNode5", "HistoryNode6"};
    EXPECT_EQ(rows.StepIds(), expectedOrder);

    // Step 1 forks to 2 and 6, step 2 forks to 3 and 4: a first child continues its parent's column,
    // and each later branch takes the next free column, so 6 is in column 1 and 4 in column 2.
    const std::pair<std::uint64_t, int> expectedColumns[] = {{1, 0}, {2, 0}, {3, 0}, {4, 2}, {5, 2}, {6, 1}};
    for (const auto& [id, column] : expectedColumns)
    {
        UIElement* row = rows.FindById(HashStringId("HistoryNode" + std::to_string(id)));
        ASSERT_NE(row, nullptr);
        EXPECT_EQ(MarkColumn(*row), column) << "step id " << id;
    }
    // Row 3 carries the lines of both pending branches down columns 1 and 2.
    UIElement* nested = rows.FindById(HashStringId("HistoryNode3"));
    ASSERT_NE(nested, nullptr);
    auto* nestedBranches = FindHistoryBranches(*nested);
    ASSERT_NE(nestedBranches, nullptr);
    ASSERT_EQ(nestedBranches->GetChildren().size(), 3u);
    EXPECT_EQ(ShownPartCount(*nestedBranches->GetChildren()[1]), 2u);
    EXPECT_EQ(ShownPartCount(*nestedBranches->GetChildren()[2]), 2u);
    // Row 2's connector to step 4 crosses step 6's line in column 1: the line has a gap there, and the
    // connector stays solid, because a dashed line means a pending step.
    UIElement* fork = rows.FindById(HashStringId("HistoryNode2"));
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
    HistoryRows rows(undo);
    auto* first = dynamic_cast<Button*>(rows.FindById(HashStringId("HistoryNode1")));
    ASSERT_NE(first, nullptr);
    ClickRowInDispatch(*first);
    rows.Show();
    EXPECT_EQ(undo.GetCurrentNodeId(), 1u);
    UIElement* current = rows.FindById(HashStringId("HistoryNode1"));
    ASSERT_NE(current, nullptr);
    EXPECT_TRUE(current->HasClass("history-current"));
    auto* badge = dynamic_cast<Label*>(rows.FindById(HashStringId("HistoryCurrent")));
    ASSERT_NE(badge, nullptr);
    EXPECT_EQ(badge->GetText(), "Current");
    EXPECT_EQ(badge->GetParent(), current);
    UIElement* other = rows.FindById(HashStringId("HistoryNode2"));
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
    HistoryRows rows(undo);
    auto* first = rows.FindById(HashStringId("HistoryNode1"));
    auto* second = rows.FindById(HashStringId("HistoryNode2"));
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

// A selection of files whose names hold Hebrew letters and a CJK letter, which no single-byte Windows code page
// holds together: the history row names them in UTF-8. Without UTF-8 as the active code page, a conversion through
// the code page throws, and the click that made the selection ends the Editor.
TEST_F(UndoRedoServiceTests, HistoryNamesSelectedFilesOutsideTheCodePageInUtf8)
{
    using GameEngine::PathFromUtf8;
    using GameEngine::Editor::HistoryValueFormatter;
    // The folder: four Hebrew letters. The file: a CJK letter and four Hebrew letters.
    const std::filesystem::path folder = std::filesystem::path("Assets") / PathFromUtf8("\xD7\x90\xD7\x91\xD7\x92\xD7\x93");
    const std::filesystem::path file = folder / PathFromUtf8("\xE4\xB8\xAD\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D.css");
    const std::vector<std::filesystem::path> one{folder};
    const std::vector<std::filesystem::path> two{file, folder};
    EXPECT_EQ(HistoryValueFormatter::FileNames(one), "\xD7\x90\xD7\x91\xD7\x92\xD7\x93");
    EXPECT_EQ(HistoryValueFormatter::FileNames(two), "\xE4\xB8\xAD\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D.css and 1 more");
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
    HistoryRows rows(undo);
    auto edit = undo.BeginInteractiveEdit("Move", target);
    edit.Preview([world, entity] { world->GetComponentForWrite<Transform>(entity)->Translate(2, 0, 0); });
    rows.Show();
    UIElement* pending = rows.FindById(HashStringId("HistoryPending"));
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
    rows.Show();
    EXPECT_EQ(rows.FindById(HashStringId("HistoryPending")), nullptr);
    auto* revision = rows.FindById(HashStringId("HistoryNode1"));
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

    // In the editor a held drag previews inside pointer dispatch: the panel queues its row build and
    // has the pending row directly after the current step once the queue drains.
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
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
    EXPECT_EQ(HistoryRowCount(panel), 3);
    rows.Show();
    EXPECT_EQ(rows.StepIds(), (std::vector<std::string>{"HistoryNode0", "HistoryNode1", "HistoryPending"}));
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
    HistoryRows rows(undo);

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
    rows.Show();
    auto* firstRow = rows.FindById(HashStringId("HistoryNode" + std::to_string(undo.GetCurrentNodeId())));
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
    rows.Show();
    auto* secondRow = rows.FindById(HashStringId("HistoryNode" + std::to_string(undo.GetCurrentNodeId())));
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
    EXPECT_EQ(HistoryRowCount(panel), 1) << "the starting state";
    UIElement::SetInEventDispatch(true);
    mount->SwapTargetForActivation(&panel);
    UIElement::SetInEventDispatch(false);
    ui.DrainDeferredActionsOnce();
    EXPECT_EQ(panel.GetOwnerManager(), &ui);
    EXPECT_EQ(HistoryRowCount(panel), 2) << "the starting state and the edit";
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
    EXPECT_EQ(HistoryRowCount(panel), 3);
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
    EXPECT_EQ(HistoryRowCount(panel), 1);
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
    EXPECT_EQ(HistoryRowCount(panel), 2) << "the panel has the rows from before the edit";
    // The build that the panel queued before it was hidden never ran, and a later change still gets one.
    undo.Execute(std::make_unique<NoOpCommand>());
    ui.DrainDeferredActionsOnce();
    EXPECT_EQ(HistoryRowCount(panel), 3);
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
std::unique_ptr<GameEngine::Editor::IEditorCommand> MakeIntSnapshotCommand(int& target, int before, int after)
{
    UndoRedoService::SnapshotTarget::Snapshot beforeBytes;
    UndoRedoService::SnapshotTarget::Snapshot afterBytes;
    CaptureSelectionTestInteger(&before, beforeBytes);
    CaptureSelectionTestInteger(&after, afterBytes);
    return std::make_unique<GameEngine::Editor::HistorySnapshotCommand>(
        "Int Write", SelectionTestIntegerTarget(target), std::move(beforeBytes), std::move(afterBytes));
}
} // namespace

// Selection-only steps, compounds, and replays crossing only selection steps do not invoke BeforeMutation.
TEST(UndoRedoSelectionSteps, PureSelectionStepsAndReplaysDoNotInvokeBeforeMutation)
{
    UndoRedoService history;
    int beforeMutationCalls = 0;
    history.SetBeforeMutation([&beforeMutationCalls]() { ++beforeMutationCalls; });

    SelectionPanel panel;
    SelectInPanel(history, panel, {1});
    EXPECT_EQ(beforeMutationCalls, 0);

    SelectInPanel(history, panel, {2});
    const UndoRedoService::NodeId joinedNode = history.GetCurrentNodeId();
    EXPECT_EQ(beforeMutationCalls, 0);

    // Join a second selection step onto the top selection revision (CommitJoiningTop).
    panel.Selection = {3};
    GameEngine::Editor::CommitSelectionStep<SelectionPanel, std::vector<int>>(
        history, "Hierarchy Selection", panel, &ApplyPanelSelection, {2}, {3}, "1 items", joinedNode);
    EXPECT_EQ(history.GetCurrentNodeId(), joinedNode);
    EXPECT_TRUE(GameEngine::Editor::IsSelectionStepTypeName(history.FindHistoryNode(joinedNode)->GetTypeName()));
    EXPECT_EQ(beforeMutationCalls, 0);

    // Explicit compound containing only selection steps reports the selection type name.
    history.BeginCompound("Selection Group");
    SelectInPanel(history, panel, {5});
    SelectInPanel(history, panel, {6});
    history.EndCompound();
    const UndoRedoService::NodeId compoundSelectionNode = history.GetCurrentNodeId();
    EXPECT_TRUE(
        GameEngine::Editor::IsSelectionStepTypeName(history.FindHistoryNode(compoundSelectionNode)->GetTypeName()));
    EXPECT_EQ(beforeMutationCalls, 0);

    // Execute a SelectionStepCommand directly.
    history.Execute(std::make_unique<GameEngine::Editor::SelectionStepCommand<SelectionPanel, std::vector<int>>>(
        "Hierarchy Selection", UIElement::MakeWeakRef(&panel), &ApplyPanelSelection, std::vector<int>{6},
        std::vector<int>{4}, "1 items"));
    const UndoRedoService::NodeId executedNode = history.GetCurrentNodeId();
    EXPECT_EQ(beforeMutationCalls, 0);

    // No-op and unknown Checkout destinations do not invoke BeforeMutation.
    EXPECT_TRUE(history.Checkout(executedNode));
    EXPECT_FALSE(history.Checkout(executedNode + 999u));
    EXPECT_EQ(beforeMutationCalls, 0);

    // Undo and redo across pure selection steps, including joined and explicit selection-only compounds.
    history.Undo();
    EXPECT_EQ(panel.Selection, (std::vector<int>{6}));
    EXPECT_EQ(beforeMutationCalls, 0);

    history.Undo();
    EXPECT_EQ(panel.Selection, (std::vector<int>{3}));
    EXPECT_EQ(beforeMutationCalls, 0);

    history.Undo();
    EXPECT_EQ(panel.Selection, (std::vector<int>{1}));
    EXPECT_EQ(beforeMutationCalls, 0);

    history.Redo();
    EXPECT_EQ(panel.Selection, (std::vector<int>{3}));
    EXPECT_EQ(beforeMutationCalls, 0);

    // Branch with another selection step and Checkout across pure selection nodes.
    history.Undo();
    SelectInPanel(history, panel, {9});
    EXPECT_EQ(beforeMutationCalls, 0);

    ASSERT_TRUE(history.Checkout(executedNode));
    EXPECT_EQ(panel.Selection, (std::vector<int>{4}));
    EXPECT_EQ(beforeMutationCalls, 0);

    ASSERT_TRUE(history.Checkout(history.GetRootNodeId()));
    EXPECT_TRUE(panel.Selection.empty());
    EXPECT_EQ(beforeMutationCalls, 0);
}

// Document mutations and replays crossing any non-selection step (including mixed compounds) invoke BeforeMutation.
TEST(UndoRedoSelectionSteps, MutatingStepsAndReplaysCrossingAnyMutationInvokeBeforeMutation)
{
    UndoRedoService history;
    int beforeMutationCalls = 0;
    history.SetBeforeMutation([&beforeMutationCalls]() { ++beforeMutationCalls; });

    SelectionPanel panel;
    int value = 0;

    {
        auto edit = history.BeginInteractiveEdit("Edit Value", SelectionTestIntegerTarget(value));
        ASSERT_TRUE(static_cast<bool>(edit));
        EXPECT_EQ(beforeMutationCalls, 1);
        edit.Preview([&value]() { value = 10; });
        edit.Commit();
    }
    const UndoRedoService::NodeId editNode = history.GetCurrentNodeId();
    EXPECT_EQ(beforeMutationCalls, 1);

    // Joining a selection step onto a mutating step does not invoke BeforeMutation on join,
    // and the resulting mixed compound still reports "Compound" and invokes BeforeMutation on Undo and Redo.
    panel.Selection = {5};
    GameEngine::Editor::CommitSelectionStep<SelectionPanel, std::vector<int>>(
        history, "Hierarchy Selection", panel, &ApplyPanelSelection, {}, {5}, "1 items", editNode);
    EXPECT_EQ(history.GetCurrentNodeId(), editNode);
    EXPECT_STREQ(history.FindHistoryNode(editNode)->GetTypeName(), "Compound");
    EXPECT_EQ(beforeMutationCalls, 1);

    history.Undo();
    EXPECT_EQ(value, 0);
    EXPECT_TRUE(panel.Selection.empty());
    EXPECT_EQ(beforeMutationCalls, 2);

    history.Redo();
    EXPECT_EQ(value, 10);
    EXPECT_EQ(panel.Selection, (std::vector<int>{5}));
    EXPECT_EQ(beforeMutationCalls, 3);

    history.Execute(MakeIntSnapshotCommand(value, 10, 20));
    EXPECT_EQ(value, 20);
    EXPECT_EQ(beforeMutationCalls, 4);

    value = 30;
    history.CommitAlreadyApplied(MakeIntSnapshotCommand(value, 20, 30));
    EXPECT_EQ(beforeMutationCalls, 5);

    // A checkout that crosses a mutating step invokes BeforeMutation.
    SelectInPanel(history, panel, {8});
    const UndoRedoService::NodeId afterSelectionNode = history.GetCurrentNodeId();
    EXPECT_EQ(beforeMutationCalls, 5);

    ASSERT_TRUE(history.Checkout(editNode));
    EXPECT_EQ(value, 10);
    EXPECT_EQ(panel.Selection, (std::vector<int>{5}));
    EXPECT_EQ(beforeMutationCalls, 6);

    ASSERT_TRUE(history.Checkout(afterSelectionNode));
    EXPECT_EQ(value, 30);
    EXPECT_EQ(panel.Selection, (std::vector<int>{8}));
    EXPECT_EQ(beforeMutationCalls, 7);

    // Joining a non-selection step onto a selection step invokes BeforeMutation and turns the node into "Compound".
    value = 40;
    history.CommitJoiningTop(MakeIntSnapshotCommand(value, 30, 40));
    EXPECT_STREQ(history.FindHistoryNode(afterSelectionNode)->GetTypeName(), "Compound");
    EXPECT_EQ(beforeMutationCalls, 8);

    history.Undo();
    EXPECT_EQ(value, 30);
    EXPECT_EQ(panel.Selection, (std::vector<int>{5}));
    EXPECT_EQ(beforeMutationCalls, 9);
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
    HistoryRows rows(undo);
    undo.Undo();
    rows.Show();
    EXPECT_TRUE(undo.GetLastError().empty()) << undo.GetLastError();
    EXPECT_EQ(undo.GetCurrentNodeId(), undo.GetRootNodeId());
    UIElement* row = rows.FindById(HashStringId("HistoryNode1"));
    ASSERT_NE(row, nullptr);
    EXPECT_TRUE(row->HasClass("history-passed-over"));
    EXPECT_NE(row->GetTooltip().find("Undo and Redo move past this step without changing anything."), std::string::npos)
        << row->GetTooltip();
    auto* tag = dynamic_cast<Label*>(row->FindById(HashStringId("HistorySkipped")));
    ASSERT_NE(tag, nullptr) << "the row's title carries a mark the engine draws";
    EXPECT_EQ(tag->GetText(), "Skipped");
    UIElement* other = rows.FindById(HashStringId("HistoryNode0"));
    ASSERT_NE(other, nullptr);
    EXPECT_EQ(other->FindById(HashStringId("HistorySkipped")), nullptr);
}

namespace
{
// A step of a file that was deleted, and whose name another file has now.
class DeletedFileCommand final : public GameEngine::Editor::IEditorCommand
{
public:
    const char* GetName() const override { return "Roughness"; }
    void Do() override {}
    void Undo() override {}
    void Redo() override {}
    GameEngine::Editor::ReplayResult TryUndo() override { return GameEngine::Editor::ReplayResult::PassedOver; }
    std::string GetSkipReason() const override { return "in Wall.material: another file has its name now"; }
};
} // namespace

TEST_F(UndoRedoServiceTests, HistoryPanelSaysWhyAStepOfADeletedFileIsSkipped)
{
    using namespace GameEngine;
    UndoRedoService undo;
    undo.CommitAlreadyApplied(std::make_unique<DeletedFileCommand>());
    HistoryRows rows(undo);
    undo.Undo();
    rows.Show();
    const UIElement* row = rows.FindById(HashStringId("HistoryNode1"));
    ASSERT_NE(row, nullptr);
    EXPECT_TRUE(row->HasClass("history-passed-over"));
    EXPECT_NE(row->GetTooltip().find("Skipped in Wall.material: another file has its name now. Undo and Redo move past "
                                     "this step."),
              std::string::npos)
        << row->GetTooltip();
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
    ASSERT_EQ(HistoryRowCount(panel), 1) << "the starting state";
    undo.Execute(std::make_unique<NoOpCommand>());
    undo.Execute(std::make_unique<NoOpCommand>());
    EXPECT_EQ(HistoryRowCount(panel), 1);
    mount->SwapTargetForActivation(&panel);
    EXPECT_EQ(HistoryRowCount(panel), 3);
}

// The editor makes the panel at start and docks it only on request, so most sessions never show it.
TEST_F(UndoRedoServiceTests, AHistoryPanelThatWasNeverShownBuildsNoRow)
{
    using namespace GameEngine;
    UndoRedoService undo;
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    for (int step = 0; step < 3; ++step)
        undo.Execute(std::make_unique<NoOpCommand>());
    EXPECT_EQ(HistoryRowCount(panel), 0);
    ShowRows(panel);
    EXPECT_EQ(HistoryRowCount(panel), 4) << "the starting state and three steps";
}

TEST_F(UndoRedoServiceTests, AShownHistoryPanelBuildsItsRowsOnceForAllTheChangesBeforeAnUpdate)
{
    using namespace GameEngine;
    UndoRedoService undo;
    UndoHistoryPanel panel;
    UIManager ui{nullptr};
    auto root = std::make_unique<Mount>();
    Mount* mount = root.get();
    ui.SetRoot(std::move(root));
    panel.SetUndoRedoService(&undo);
    mount->SetTarget(&panel);
    ui.DrainDeferredActionsOnce();
    ASSERT_EQ(HistoryRowCount(panel), 1) << "the starting state";
    const std::size_t postedBefore = ui.GetDispatcher()->PendingCount();
    for (int step = 0; step < 3; ++step)
    {
        undo.BeginCompound("Edit");
        undo.CommitAlreadyApplied(std::make_unique<NoOpCommand>());
        undo.EndCompound();
    }
    EXPECT_EQ(HistoryRowCount(panel), 1) << "an edit builds no row by itself";
    EXPECT_EQ(ui.GetDispatcher()->PendingCount(), postedBefore + 1) << "one build waits for the update";
    ui.DrainDeferredActionsOnce();
    EXPECT_EQ(HistoryRowCount(panel), 4) << "the starting state and three steps";
    mount->SetTarget(nullptr);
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
    HistoryRows rows(undo);
    edit.Preview([&value] { value = 4; });
    rows.Show();
    const std::vector<std::string> expected = {"HistoryNode0", "HistoryNode1", "HistoryNode2", "HistoryPending",
                                               "HistoryNode3"};
    EXPECT_EQ(rows.StepIds(), expected);
    UIElement* pending = rows.FindById(HashStringId("HistoryPending"));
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
    HistoryRows rows(undo);
    ASSERT_EQ(rows.GetChildren().size(), 4u);
    std::vector<std::string> numbers;
    for (std::size_t index = 1; index < rows.GetChildren().size(); ++index)
    {
        auto* number = dynamic_cast<Label*>(rows.Step(index).FindById(HashStringId("HistoryIndex")));
        ASSERT_NE(number, nullptr);
        numbers.push_back(number->GetText());
        auto* title = dynamic_cast<Label*>(rows.Step(index).FindById(HashStringId("HistoryTitle")));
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
    HistoryRows rows(undo);
    UIElement* fork = rows.FindById(HashStringId("HistoryNode1"));
    UIElement* first = rows.FindById(HashStringId("HistoryNode2"));
    UIElement* continued = rows.FindById(HashStringId("HistoryNode3"));
    UIElement* second = rows.FindById(HashStringId("HistoryNode4"));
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
    UIElement* start = rows.FindById(HashStringId("HistoryNode0"));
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
    HistoryRows rows(undo);
    UIElement* selectionRow = rows.FindById(HashStringId("HistoryNode1"));
    UIElement* editRow = rows.FindById(HashStringId("HistoryNode2"));
    ASSERT_NE(selectionRow, nullptr);
    ASSERT_NE(editRow, nullptr);
    EXPECT_TRUE(selectionRow->HasClass("history-selection"));
    EXPECT_FALSE(editRow->HasClass("history-selection"));
}

TEST_F(UndoRedoServiceTests, HistoryPanelClearAsksBeforeItRemovesMoreThanOneStep)
{
    using namespace GameEngine;
    UndoRedoService undo;
    undo.Execute(std::make_unique<NoOpCommand>());
    undo.Execute(std::make_unique<NoOpCommand>());
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    ShowRows(panel);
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

TEST_F(UndoRedoServiceTests, HistoryPanelClearConfirmationIgnoresEnterAndNumPadEnter)
{
    using namespace GameEngine;
    UndoRedoService undo;
    undo.Execute(std::make_unique<NoOpCommand>());
    undo.Execute(std::make_unique<NoOpCommand>());

    UIManager ui{nullptr};
    auto owned = std::make_unique<UndoHistoryPanel>();
    UndoHistoryPanel* panel = owned.get();
    ui.SetRoot(std::move(owned));
    panel->SetUndoRedoService(&undo);
    ShowRows(*panel);

    auto* clear = dynamic_cast<Button*>(panel->FindById(HashStringId("HistoryClear")));
    ASSERT_NE(clear, nullptr);
    clear->TriggerClick();

    auto* confirm = dynamic_cast<ConfirmActionModal*>(panel->FindById(HashStringId("HistoryClearConfirm")));
    ASSERT_NE(confirm, nullptr);
    ASSERT_TRUE(confirm->IsVisible());
    ui.DrainDeferredActionsOnce();

    EXPECT_TRUE(ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0));
    EXPECT_TRUE(confirm->IsVisible());
    EXPECT_EQ(undo.GetHistoryNodes().size(), 2u);

    EXPECT_TRUE(ui.OnKey(Input::kKeyCode_NumPadEnter, Input::kKeyActionPress, 0));
    EXPECT_TRUE(confirm->IsVisible());
    EXPECT_EQ(undo.GetHistoryNodes().size(), 2u);

    EXPECT_TRUE(ui.OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0));
    EXPECT_FALSE(confirm->IsVisible());
    EXPECT_EQ(undo.GetHistoryNodes().size(), 2u);

    clear->TriggerClick();
    ASSERT_TRUE(confirm->IsVisible());
    ui.DrainDeferredActionsOnce();
    auto* confirmBtn = dynamic_cast<Button*>(confirm->FindById(HashStringId("confirm-action-confirm")));
    ASSERT_NE(confirmBtn, nullptr);
    confirmBtn->TriggerClick();
    EXPECT_FALSE(confirm->IsVisible());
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

// The panel with the editor's sheets in a small view, laid out on the shared device, so its list has the rows in view.
class LaidOutHistoryPanel
{
public:
    LaidOutHistoryPanel(GameEngine::Rendering::IDevice* device, UndoRedoService& undo) : m_Ui(device)
    {
        using namespace GameEngine;
        constexpr std::uint32_t kWidth = 400;
        constexpr std::uint32_t kHeight = 300;
        m_Ui.SetLayoutSizeOverride(kWidth, kHeight);
        AddHistoryPanelSheets(m_Ui);
        auto mount = std::make_unique<Mount>();
        m_Mount = mount.get();
        for (UIElement* element : {static_cast<UIElement*>(m_Mount), static_cast<UIElement*>(&m_Panel)})
            element->Style().Set(Style::Width, StyleLength::Px(kWidth)).Set(Style::Height, StyleLength::Px(kHeight));
        m_Ui.SetRoot(std::move(mount));
        m_Panel.SetUndoRedoService(&undo);
        m_Mount->SetTarget(&m_Panel);
        Settle();
    }
    ~LaidOutHistoryPanel() { m_Mount->SetTarget(nullptr); }

    void Settle()
    {
        constexpr int kFrames = 6;
        constexpr float kFrameSeconds = 1.0f / 60.0f;
        for (int frame = 0; frame < kFrames; ++frame)
            m_Ui.Update(kFrameSeconds, /*interactive=*/true);
    }

    GameEngine::UIManager& Ui() { return m_Ui; }
    GameEngine::Mount& Host() { return *m_Mount; }
    GameEngine::UndoHistoryPanel& Panel() { return m_Panel; }
    GameEngine::ListView& List()
    {
        return *dynamic_cast<GameEngine::ListView*>(m_Panel.FindById(GameEngine::HashStringId("HistoryList")));
    }
    // The place that the list gives row `index`; null when the row is out of view.
    GameEngine::UIElement* Cell(int index) { return List().GetCellForIndex(index); }
    // The button that shows the step of row `index`; null when the row is out of view.
    GameEngine::Button* Step(int index)
    {
        GameEngine::UIElement* cell = Cell(index);
        return cell ? dynamic_cast<GameEngine::Button*>(cell->GetChildren().front()->GetChildren().front().get())
                    : nullptr;
    }
    // True when the list shows the whole row. The row's place is read in the space of the list's content.
    bool IsRowInView(int index)
    {
        constexpr float kTolerance = 0.5f;
        const GameEngine::UIElement* cell = Cell(index);
        if (!cell)
            return false;
        const float rowTop = cell->GetLayoutY() - cell->GetParent()->GetLayoutY();
        const float viewTop = List().GetScrollOffset();
        return rowTop >= viewTop - kTolerance &&
               rowTop + cell->GetLayoutHeight() <= viewTop + List().GetViewportHeight() + kTolerance;
    }

private:
    GameEngine::UIManager m_Ui;
    GameEngine::Mount* m_Mount = nullptr;
    GameEngine::UndoHistoryPanel m_Panel;
};

std::size_t CountWithClass(const GameEngine::UIElement& root, const char* className)
{
    std::size_t count = root.HasClass(className);
    for (const auto& child : root.GetChildren())
        count += CountWithClass(*child, className);
    return count;
}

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

constexpr const char* kNoDevice = "no Vulkan device: the panel cannot lay out its list";
} // namespace

TEST_F(UndoRedoServiceTests, HistoryPanelScrollsTheCurrentStepIntoView)
{
    using namespace GameEngine;
    UndoRedoService undo;
    constexpr int kSteps = 40;
    for (int step = 0; step < kSteps; ++step)
        undo.Execute(std::make_unique<NoOpCommand>());
    const SharedDeviceReleaseRetirement retireReleases;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << kNoDevice;
    LaidOutHistoryPanel shown(device, undo);
    ASSERT_GT(shown.List().GetTotalContentHeight(), shown.List().GetViewportHeight() * 2.0f)
        << "the list must overflow its view";
    EXPECT_TRUE(shown.IsRowInView(kSteps)) << "scroll " << shown.List().GetScrollOffset();

    ASSERT_TRUE(undo.Checkout(1));
    shown.Settle();
    EXPECT_TRUE(shown.IsRowInView(1)) << "scroll " << shown.List().GetScrollOffset();

    // The panel scrolls to the current step once for a change of the history, and then leaves the scroll to the user.
    shown.List().SetScrollOffset(shown.List().GetViewportHeight());
    shown.Settle();
    EXPECT_FALSE(shown.IsRowInView(1));
}

// The second Undo changes no row in view and nothing in the header, so nothing but the scroll asks for a layout.
TEST_F(UndoRedoServiceTests, HistoryPanelScrollsToTheCurrentStepWhenNoRowInViewChanges)
{
    using namespace GameEngine;
    UndoRedoService undo;
    constexpr int kSteps = 100;
    for (int step = 0; step < kSteps; ++step)
        undo.Execute(std::make_unique<NoOpCommand>());
    const SharedDeviceReleaseRetirement retireReleases;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << kNoDevice;
    LaidOutHistoryPanel shown(device, undo);
    undo.Undo();
    shown.Settle();
    shown.List().SetScrollOffset(0.0f);
    shown.Settle();
    ASSERT_FALSE(shown.IsRowInView(kSteps - 2));
    undo.Undo();
    shown.Settle();
    EXPECT_TRUE(shown.IsRowInView(kSteps - 2)) << "scroll " << shown.List().GetScrollOffset();
}

TEST_F(UndoRedoServiceTests, HistoryPanelPagesFromTheCurrentStep)
{
    using namespace GameEngine;
    UndoRedoService undo;
    constexpr int kSteps = 100;
    for (int step = 0; step < kSteps; ++step)
        undo.Execute(std::make_unique<NoOpCommand>());
    const SharedDeviceReleaseRetirement retireReleases;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << kNoDevice;
    LaidOutHistoryPanel shown(device, undo);
    const float before = shown.List().GetScrollOffset();
    ASSERT_GT(before, shown.List().GetViewportHeight() * 2.0f);
    shown.Ui().SetFocusById(HistoryRowId(kSteps));
    shown.Settle();
    shown.Ui().OnKey(Input::kKeyCode_PageUp, Input::kKeyActionPress, 0);
    shown.Settle();
    EXPECT_LT(shown.List().GetScrollOffset(), before) << "Page Up moves the list";
    EXPECT_GT(shown.List().GetScrollOffset(), before - shown.List().GetViewportHeight());
    EXPECT_EQ(undo.GetCurrentNodeId(), static_cast<std::uint64_t>(kSteps));
}

TEST_F(UndoRedoServiceTests, HistoryPanelDropsAPressWhoseRowGetsAnotherStep)
{
    using namespace GameEngine;
    UndoRedoService undo;
    for (int step = 0; step < 3; ++step)
        undo.Execute(std::make_unique<NoOpCommand>());
    ASSERT_TRUE(undo.Checkout(1));
    const SharedDeviceReleaseRetirement retireReleases;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << kNoDevice;
    LaidOutHistoryPanel shown(device, undo);
    Button* pressed = shown.Step(3);
    ASSERT_NE(pressed, nullptr);
    UIEvent pointer{};
    pointer.X = pressed->GetLayoutX() + pressed->GetLayoutWidth() * 0.5f;
    pointer.Y = pressed->GetLayoutY() + pressed->GetLayoutHeight() * 0.5f;
    pointer.Target = pressed;
    pointer.CurrentTarget = pressed;
    pointer.Id = kEventMouseDown;
    pressed->DispatchEvent(pointer);
    ASSERT_TRUE(pressed->HasClass("pressed"));

    // An edit from elsewhere puts the pending row before step 2, so each later row shows the step before its own.
    int value = 0;
    bool refuse = false;
    auto edit = undo.BeginInteractiveEdit("Value", RefusableIntegerTarget(value, refuse));
    edit.Preview([&value] { value = 4; });
    shown.Settle();
    ASSERT_EQ(shown.Step(3), pressed);
    ASSERT_EQ(pressed->GetId(), HistoryRowId(2));
    pointer.Id = kEventMouseUp;
    pressed->DispatchEvent(pointer);
    EXPECT_EQ(undo.GetCurrentNodeId(), 1u) << "the release went to a step that was not pressed";
    edit.Cancel();
}

TEST_F(UndoRedoServiceTests, HistoryPanelKeepsTheLinesOfABranchAfterAScroll)
{
    using namespace GameEngine;
    UndoRedoService undo;
    constexpr int kFirstLine = 40;
    constexpr int kSecondLine = 40;
    for (int step = 0; step < kFirstLine; ++step)
        undo.Execute(std::make_unique<NoOpCommand>());
    ASSERT_TRUE(undo.Checkout(2));
    for (int step = 0; step < kSecondLine; ++step)
        undo.Execute(std::make_unique<NoOpCommand>());
    const SharedDeviceReleaseRetirement retireReleases;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << kNoDevice;
    LaidOutHistoryPanel shown(device, undo);
    const HistoryRows expected(undo);
    for (const float part : {0.0f, 0.3f, 0.5f, 0.0f})
    {
        shown.List().SetScrollOffset(shown.List().GetTotalContentHeight() * part);
        shown.Settle();
        int rows = 0;
        for (int index = 0; index < shown.List().GetItemCount(); ++index)
        {
            Button* step = shown.Step(index);
            if (!step)
                continue;
            ++rows;
            EXPECT_EQ(ShownGutter(*step), ShownGutter(expected.Step(static_cast<std::size_t>(index))))
                << "row " << index << " at " << part;
        }
        EXPECT_GT(rows, 0) << part;
    }
}

TEST_F(UndoRedoServiceTests, HistoryPanelMakesElementsOnlyForTheRowsInView)
{
    using namespace GameEngine;
    UndoRedoService undo;
    constexpr int kSteps = 300;
    for (int step = 0; step < kSteps; ++step)
        undo.Execute(std::make_unique<NoOpCommand>());
    const SharedDeviceReleaseRetirement retireReleases;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << kNoDevice;
    LaidOutHistoryPanel shown(device, undo);
    constexpr std::size_t kMostRows = 40; // The view holds 12 rows; the list keeps some more for a scroll.
    const std::size_t rows = CountWithClass(shown.Panel(), "history-revision");
    EXPECT_GT(rows, 0u);
    EXPECT_LE(rows, kMostRows);
    undo.Execute(std::make_unique<NoOpCommand>());
    shown.Settle();
    EXPECT_EQ(CountWithClass(shown.Panel(), "history-revision"), rows) << "an edit made a row element";
    ASSERT_NE(shown.Step(kSteps + 1), nullptr);
    EXPECT_TRUE(shown.Step(kSteps + 1)->HasClass("history-current"));
}

TEST_F(UndoRedoServiceTests, HistoryPanelShowsTheStepsAtTheScrolledPlaceAndGoesToAClickedOne)
{
    using namespace GameEngine;
    UndoRedoService undo;
    constexpr int kSteps = 100;
    for (int step = 0; step < kSteps; ++step)
        undo.Execute(std::make_unique<NoOpCommand>());
    const SharedDeviceReleaseRetirement retireReleases;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << kNoDevice;
    LaidOutHistoryPanel shown(device, undo);
    ListView& list = shown.List();
    constexpr int kClicked = 50;
    constexpr float kRowHeight = 28.0f;
    list.SetScrollOffset(list.GetTotalContentHeight() * 0.5f - list.GetViewportHeight() * 0.5f);
    shown.Settle();
    int rows = 0;
    for (int index = 0; index <= kSteps; ++index)
    {
        const Button* step = shown.Step(index);
        if (!step)
            continue;
        ++rows;
        EXPECT_EQ(step->GetId(), "HistoryNode" + std::to_string(index));
    }
    EXPECT_GE(rows, static_cast<int>(list.GetViewportHeight() / kRowHeight));
    Button* clicked = shown.Step(kClicked);
    ASSERT_NE(clicked, nullptr);
    ClickRowInDispatch(*clicked);
    EXPECT_EQ(undo.GetCurrentNodeId(), static_cast<std::uint64_t>(kClicked));
    shown.Settle();
    ASSERT_NE(shown.Step(kClicked), nullptr);
    EXPECT_TRUE(shown.Step(kClicked)->HasClass("history-current"));
    ASSERT_NE(shown.Step(kClicked + 1), nullptr);
    EXPECT_NE(shown.Step(kClicked + 1)->FindById(HashStringId("HistoryRedoNext")), nullptr);
}

TEST_F(UndoRedoServiceTests, HistoryPanelHintsAtTheFirstStepWhileTheHistoryIsEmpty)
{
    using namespace GameEngine;
    UndoRedoService undo;
    const SharedDeviceReleaseRetirement retireReleases;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << kNoDevice;
    LaidOutHistoryPanel shown(device, undo);
    ASSERT_NE(shown.Step(0), nullptr);
    auto* title = dynamic_cast<Label*>(shown.Step(0)->FindById(HashStringId("HistoryTitle")));
    ASSERT_NE(title, nullptr);
    EXPECT_EQ(title->GetText(), "Starting state");
    UIElement* hint = shown.Panel().FindById(HashStringId("HistoryEmpty"));
    ASSERT_NE(hint, nullptr) << "an empty history says what appears here";
    EXPECT_GE(shown.Cell(0)->GetLayoutHeight(), shown.Step(0)->GetLayoutHeight() + hint->GetLayoutHeight());
    undo.Execute(std::make_unique<NoOpCommand>());
    shown.Settle();
    EXPECT_EQ(shown.Panel().FindById(HashStringId("HistoryEmpty")), nullptr);
    EXPECT_TRUE(hint->HasClass("hidden"));
    EXPECT_EQ(shown.Cell(0)->GetLayoutHeight(), shown.Step(0)->GetLayoutHeight());
}

TEST_F(UndoRedoServiceTests, HistoryPanelShowsAFailedUndoAsANoticeBetweenTheCurrentStepAndTheNext)
{
    using namespace GameEngine;
    UndoRedoService undo;
    int value = 0;
    bool refuse = false;
    RecordIntegerStep(undo, value, refuse, 5);
    RecordIntegerStep(undo, value, refuse, 6);
    undo.Undo();
    const SharedDeviceReleaseRetirement retireReleases;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << kNoDevice;
    LaidOutHistoryPanel shown(device, undo);
    refuse = true;
    undo.Undo();
    ASSERT_FALSE(undo.GetLastError().empty());
    ASSERT_EQ(value, 5);
    shown.Settle();
    UIElement* notice = shown.Panel().FindById(HashStringId("HistoryError"));
    ASSERT_NE(notice, nullptr);
    EXPECT_TRUE(notice->HasClass("inspector-notice-error"));
    ASSERT_NE(shown.Step(1), nullptr);
    ASSERT_NE(shown.Step(2), nullptr);
    EXPECT_GE(notice->GetLayoutY(), shown.Step(1)->GetLayoutY() + shown.Step(1)->GetLayoutHeight());
    EXPECT_GT(notice->GetLayoutHeight(), 0.0f);
    EXPECT_GE(shown.Step(2)->GetLayoutY(), notice->GetLayoutY() + notice->GetLayoutHeight());

    refuse = false;
    undo.Undo();
    shown.Settle();
    EXPECT_EQ(shown.Panel().FindById(HashStringId("HistoryError")), nullptr);
    EXPECT_TRUE(notice->HasClass("hidden"));
    EXPECT_EQ(shown.Step(2)->GetLayoutY(), shown.Step(1)->GetLayoutY() + shown.Step(1)->GetLayoutHeight());
}

// The heights that the panel starts with are those of the default font. Another font gives rows of other heights.
TEST_F(UndoRedoServiceTests, HistoryPanelGivesEachRowThePlaceThatItsTextNeeds)
{
    using namespace GameEngine;
    UndoRedoService undo;
    SelectionPanel selection;
    SelectInPanel(undo, selection, {1});               // 1
    undo.Execute(std::make_unique<NoOpCommand>());     // 2
    undo.Execute(std::make_unique<TwoFieldCommand>()); // 3
    constexpr int kSteps = 3;
    const SharedDeviceReleaseRetirement retireReleases;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << kNoDevice;
    LaidOutHistoryPanel shown(device, undo);
    for (const char* css : {"", ".history-revision-label { font-size: 24px; } .history-change-details { font-size: 24px; }"})
    {
        Stylesheet sheet{};
        ASSERT_TRUE(UIParsing::CSSParser::ParseStylesFromString(css, sheet));
        sheet.SourceName = "larger-text";
        shown.Ui().AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));
        shown.Settle();
        for (int index = 0; index <= kSteps; ++index)
        {
            ASSERT_NE(shown.Step(index), nullptr) << index;
            EXPECT_EQ(shown.Cell(index)->GetLayoutHeight(), std::floor(shown.Step(index)->GetLayoutHeight()))
                << "row " << index << " with the sheet \"" << css << '"';
        }
    }
    EXPECT_GT(shown.Step(3)->GetLayoutHeight(), shown.Step(2)->GetLayoutHeight()) << "a line of detail";
}

TEST_F(UndoRedoServiceTests, HistoryPanelShowsAChangeThatItsListGotJustBeforeTheTabWasHidden)
{
    using namespace GameEngine;
    UndoRedoService undo;
    undo.Execute(std::make_unique<NoOpCommand>());
    const SharedDeviceReleaseRetirement retireReleases;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << kNoDevice;
    LaidOutHistoryPanel shown(device, undo);
    ASSERT_EQ(shown.Step(2), nullptr);
    undo.Execute(std::make_unique<NoOpCommand>());
    shown.Ui().DrainDeferredActionsOnce();
    UIElement inspector;
    shown.Host().SwapTargetForActivation(&inspector);
    shown.Settle();
    shown.Host().SwapTargetForActivation(&shown.Panel());
    shown.Settle();
    ASSERT_NE(shown.Step(2), nullptr) << "the list shows the rows from before the change";
    EXPECT_TRUE(shown.Step(2)->HasClass("history-current"));
}

namespace
{
// The id of the row that carries the Redo tag; empty when no row carries it.
std::string RowMarkedForRedo(HistoryRows& rows)
{
    GameEngine::UIElement* tag = rows.FindById(GameEngine::HashStringId("HistoryRedoNext"));
    return tag && tag->GetParent() ? std::string(tag->GetParent()->GetId()) : std::string{};
}

// The number the row of step `id` shows; "missing" when there is no such row.
std::string RowNumber(HistoryRows& rows, std::uint64_t id)
{
    GameEngine::UIElement* row = rows.FindById(GameEngine::HashStringId(HistoryRowId(id)));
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
    ASSERT_EQ(undo.GetRedoPath().at(0), 3u);
    HistoryRows rows(undo);
    EXPECT_EQ(RowMarkedForRedo(rows), HistoryRowId(undo.GetRedoPath().at(0)));
    UIElement* redoRow = rows.FindById(HashStringId(HistoryRowId(3)));
    UIElement* straightRow = rows.FindById(HashStringId(HistoryRowId(2)));
    ASSERT_NE(redoRow, nullptr);
    ASSERT_NE(straightRow, nullptr);
    EXPECT_TRUE(redoRow->HasClass("history-next"));
    EXPECT_FALSE(straightRow->HasClass("history-next"));
    UndoHistoryPanel panel;
    panel.SetUndoRedoService(&undo);
    ShowRows(panel);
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
    HistoryRows rows(undo);
    const std::pair<std::uint64_t, const char*> expected[] = {
        {0, "history-applied"}, {1, "history-applied"}, {2, "history-other"},
        {3, "history-other"},   {4, "history-next"},    {5, "history-next"},
    };
    constexpr const char* kStates[] = {"history-applied", "history-next", "history-other"};
    for (const auto& [id, state] : expected)
    {
        UIElement* row = rows.FindById(HashStringId(HistoryRowId(id)));
        ASSERT_NE(row, nullptr) << id;
        for (const char* candidate : kStates)
            EXPECT_EQ(row->HasClass(candidate), std::strcmp(candidate, state) == 0) << "step " << id << " " << candidate;
    }
    // An applied selection row keeps its quiet title and is not drawn as one that is undone.
    UIElement* selectionRow = rows.FindById(HashStringId(HistoryRowId(1)));
    EXPECT_TRUE(selectionRow->HasClass("history-selection"));
    EXPECT_EQ(RowMarkedForRedo(rows), HistoryRowId(4));
    // Rows of another branch have the quietest title. A row that Redo applies after the next one has a
    // title quieter than an applied row and than the row Redo applies next. Numbers and details keep
    // their gray, so they keep 4.5:1 on the panel.
    const std::pair<std::uint64_t, const char*> fades[] = {
        {0, nullptr}, {1, nullptr}, {2, "history-faded"}, {3, "history-faded"}, {4, nullptr}, {5, "history-faded-redo"},
    };
    constexpr const char* kFades[] = {"history-faded", "history-faded-redo"};
    for (const auto& [id, fade] : fades)
    {
        UIElement* row = rows.FindById(HashStringId(HistoryRowId(id)));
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
bool RowTitleIsNotFaded(HistoryRows& rows, std::uint64_t id)
{
    GameEngine::UIElement* row = rows.FindById(GameEngine::HashStringId(HistoryRowId(id)));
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
    HistoryRows rows(undo);
    for (const std::uint64_t id : {2u, 3u})
    {
        UIElement* row = rows.FindById(HashStringId(HistoryRowId(id)));
        ASSERT_NE(row, nullptr) << id;
        ASSERT_TRUE(row->HasClass("history-passed-over")) << id;
        ASSERT_TRUE(row->HasClass("history-next")) << id;
        EXPECT_TRUE(RowTitleIsNotFaded(rows, id)) << "step " << id << " on the redo chain";
    }

    undo.Execute(std::make_unique<NoOpCommand>()); // 4: steps 2 and 3 are now another branch
    undo.Undo();
    rows.Show();
    for (const std::uint64_t id : {2u, 3u})
    {
        ASSERT_TRUE(rows.FindById(HashStringId(HistoryRowId(id)))->HasClass("history-other")) << id;
        EXPECT_TRUE(RowTitleIsNotFaded(rows, id)) << "step " << id << " on another branch";
    }
}

TEST_F(UndoRedoServiceTests, HistoryPanelMovesTheRedoMarkWithUndoRedoAndARowClick)
{
    using namespace GameEngine;
    UndoRedoService undo;
    for (int step = 0; step < 3; ++step)
        undo.Execute(std::make_unique<NoOpCommand>());
    HistoryRows rows(undo);
    EXPECT_EQ(RowMarkedForRedo(rows), "") << "nothing to redo at the newest step";
    undo.Undo();
    rows.Show();
    EXPECT_EQ(RowMarkedForRedo(rows), HistoryRowId(3));
    undo.Undo();
    rows.Show();
    EXPECT_EQ(RowMarkedForRedo(rows), HistoryRowId(2));
    undo.Redo();
    rows.Show();
    EXPECT_EQ(RowMarkedForRedo(rows), HistoryRowId(3));
    auto* first = dynamic_cast<Button*>(rows.FindById(HashStringId(HistoryRowId(1))));
    ASSERT_NE(first, nullptr);
    ClickRowInDispatch(*first);
    rows.Show();
    ASSERT_EQ(undo.GetCurrentNodeId(), 1u);
    EXPECT_EQ(RowMarkedForRedo(rows), HistoryRowId(undo.GetRedoPath().at(0)));
    EXPECT_EQ(RowMarkedForRedo(rows), HistoryRowId(2));
}

TEST_F(UndoRedoServiceTests, HistoryPanelKeepsAStepsNumberWhenAnEarlierBranchGrows)
{
    using namespace GameEngine;
    UndoRedoService undo;
    undo.Execute(std::make_unique<NoOpCommand>()); // 1: the fork
    undo.Execute(std::make_unique<NoOpCommand>()); // 2: the first branch
    undo.Undo();
    undo.Execute(std::make_unique<NoOpCommand>()); // 3: the second branch, shown below the first
    HistoryRows rows(undo);
    const std::string before = RowNumber(rows, 3);
    ASSERT_TRUE(undo.Checkout(2));
    undo.Execute(std::make_unique<NoOpCommand>()); // 4: grows the first branch, above step 3's row
    rows.Show();
    EXPECT_EQ(RowNumber(rows, 3), before);
    EXPECT_EQ(RowNumber(rows, 4), "4");
}

namespace
{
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
        "Reparent Entities", &world, nullptr, moved, std::move(states)));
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
    HistoryRows rows(undo);
    UIElement* row = rows.FindById(HashStringId("HistoryNode1"));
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
    LaidOutHistoryPanel shown(device, undo);
    UIElement* fork = shown.Step(2);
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
        else if (!part->HasClass("hidden") &&
                 (part->HasClass("history-line-left") || part->HasClass("history-line-right")))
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
        GTEST_SKIP() << kNoDevice;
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
    ShowRows(panel);
    auto* clear = dynamic_cast<Button*>(panel.FindById(HashStringId("HistoryClear")));
    ASSERT_NE(clear, nullptr);
    EXPECT_FALSE(clear->IsEnabled());
    EXPECT_EQ(clear->GetTooltip(), "Nothing to clear.");
    undo.Execute(std::make_unique<NoOpCommand>());
    ShowRows(panel);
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
