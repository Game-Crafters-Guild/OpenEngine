// The inspector's rebuild detection: a component that shows a section, added or removed, counts as a change;
// a hidden one or a new order does not; and a poll of an unchanged entity asks the heap for nothing.

#include <gtest/gtest.h>

#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsLarge.h"
#include "AIECS/Components/AiCells/AiCellsMedium.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiClock.h"
#include "AIECS/Components/AiGroup.h"
#include "AIECS/Components/AiPathTrace.h"
#include "AIECS/Components/AiStateTree.h"
#include "AIECS/Components/AiTrace.h"
#include "Components/Navigation/NavigationSource.h"
#include "Components/Rendering/DDGIVolume.h"
#include "Components/SpatialGridMover.h"
#include "Components/Terrain/GroundStreamingSource.h"
#include "ECS/ECS.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "Inspectors/BuiltInInspectorRegistration.h"
#include "Inspectors/Physics/PhysicsBodyInspector.h"
#include "Memory/AllocationCountScope.h"
#include "Panels/Inspector/InspectorComponentSignature.h"
#include "PathfindingECS/Components/NavigationDebugSettings.h"
#include "PathfindingECS/Components/NavigationObstacle.h"
#include "PhysicsECS/Components/KinematicBody.h"
#include "PhysicsECS/Components/PhysicsBody.h"

#include <cstdint>
#include <utility>
#include <vector>

using GameEngine::ECS::ComponentTypeId;
using GameEngine::Editor::EditorComponentTraits;
using GameEngine::Editor::EditorComponentTraitsRegistry;
using GameEngine::Editor::InspectorComponentSignature;

namespace
{

constexpr ComponentTypeId kHiddenTypeId = 2;

bool HideTypeTwo(ComponentTypeId typeId)
{
    return typeId == kHiddenTypeId;
}

TEST(InspectorComponentSignatureTests, AShownComponentAddedOrRemovedIsSeenAndTheKeptListFollows)
{
    InspectorComponentSignature signature;
    EXPECT_TRUE(signature.Update(std::vector<ComponentTypeId>{3, 1}, HideTypeTwo));
    EXPECT_FALSE(signature.Update(std::vector<ComponentTypeId>{1, 3}, HideTypeTwo)) << "a new order";
    EXPECT_FALSE(signature.Update(std::vector<ComponentTypeId>{1, kHiddenTypeId, 3}, HideTypeTwo))
        << "a hidden component added";

    EXPECT_TRUE(signature.Update(std::vector<ComponentTypeId>{1, 3, 5}, HideTypeTwo)) << "a component added";
    EXPECT_FALSE(signature.Update(std::vector<ComponentTypeId>{5, 3, 1}, HideTypeTwo));
    EXPECT_TRUE(signature.Update(std::vector<ComponentTypeId>{1, 5}, HideTypeTwo)) << "a component removed";
    EXPECT_FALSE(signature.Update(std::vector<ComponentTypeId>{1, 5}, HideTypeTwo));

    EXPECT_TRUE(signature.Update({}, HideTypeTwo)) << "the entity is gone";
    EXPECT_FALSE(signature.Update({}, HideTypeTwo));
}

// The editor polls the inspected entity ten times a second.
TEST(InspectorComponentSignatureTests, ASecondPollOfAnUnchangedEntityAsksForNoMemory)
{
    const std::vector<ComponentTypeId> components{7, 3, kHiddenTypeId, 5, 1};
    InspectorComponentSignature signature;
    EXPECT_TRUE(signature.Update(components, HideTypeTwo));

    std::uint64_t requests = 0;
    bool changed = true;
    {
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        changed = signature.Update(components, HideTypeTwo);
        requests = scope.Count();
    }
    EXPECT_FALSE(changed);
    EXPECT_EQ(requests, 0u) << "a poll that finds the same components";
}

// The poll asks the hide answer for each component of the entity. A tooltip longer than a string's inline
// buffer makes a copy of the traits ask the heap.
TEST(InspectorComponentSignatureTests, TheHideAnswerCopiesNoTraits)
{
    constexpr ComponentTypeId kHiddenWithTraits = 0xE2C0;
    constexpr ComponentTypeId kShownWithTraits = 0xE2C1;
    constexpr ComponentTypeId kWithoutTraits = 0xE2C2;
    constexpr const char* kLongTooltip =
        "A tooltip longer than the inline buffer of a string on every standard library, so a copy asks the heap.";

    EditorComponentTraits hidden;
    hidden.HideInInspector = true;
    hidden.InspectorTooltip = kLongTooltip;
    EditorComponentTraitsRegistry::Get().Register(kHiddenWithTraits, std::move(hidden));
    EditorComponentTraits shown;
    shown.InspectorTooltip = kLongTooltip;
    EditorComponentTraitsRegistry::Get().Register(kShownWithTraits, std::move(shown));

    const EditorComponentTraitsRegistry& registry = EditorComponentTraitsRegistry::Get();
    std::uint64_t requests = 0;
    bool hidesHidden = false;
    bool hidesShown = true;
    bool hidesUnregistered = true;
    {
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        hidesHidden = registry.HidesInInspector(kHiddenWithTraits);
        hidesShown = registry.HidesInInspector(kShownWithTraits);
        hidesUnregistered = registry.HidesInInspector(kWithoutTraits);
        requests = scope.Count();
    }
    EXPECT_TRUE(hidesHidden);
    EXPECT_FALSE(hidesShown) << "0xE2C1 has traits that do not hide it";
    EXPECT_FALSE(hidesUnregistered);
    EXPECT_EQ(requests, 0u) << "three hide answers";
}

// AI cell buffers are runtime program storage, not user-authored inspector fields, so built-in traits
// hide them while keeping user-facing built-in components shown.
TEST(InspectorComponentSignatureTests, AiCellComponentsAreHiddenInTheInspector)
{
    GameEngine::RegisterBuiltInComponentTraits();

    const EditorComponentTraitsRegistry& registry = EditorComponentTraitsRegistry::Get();
    const ComponentTypeId smallId = GameEngine::ECS::GetComponentTypeId<GameEngine::Components::AiCellsSmall>();
    const ComponentTypeId mediumId = GameEngine::ECS::GetComponentTypeId<GameEngine::Components::AiCellsMedium>();
    const ComponentTypeId largeId = GameEngine::ECS::GetComponentTypeId<GameEngine::Components::AiCellsLarge>();

    EXPECT_TRUE(registry.HidesInInspector(smallId)) << "AiCellsSmall";
    EXPECT_TRUE(registry.HidesInInspector(mediumId)) << "AiCellsMedium";
    EXPECT_TRUE(registry.HidesInInspector(largeId)) << "AiCellsLarge";

    const ComponentTypeId moverId =
        GameEngine::ECS::GetComponentTypeId<GameEngine::Components::SpatialGridMover>();
    const ComponentTypeId navSourceId =
        GameEngine::ECS::GetComponentTypeId<GameEngine::Components::NavigationSource>();
    const ComponentTypeId groundStreamingId =
        GameEngine::ECS::GetComponentTypeId<GameEngine::Components::GroundStreamingSource>();
    const ComponentTypeId ddgiVolumeId =
        GameEngine::ECS::GetComponentTypeId<GameEngine::Components::DDGIVolume>();

    EXPECT_FALSE(registry.HidesInInspector(moverId)) << "SpatialGridMover";
    EXPECT_FALSE(registry.HidesInInspector(navSourceId)) << "NavigationSource";
    EXPECT_FALSE(registry.HidesInInspector(groundStreamingId)) << "GroundStreamingSource";
    EXPECT_FALSE(registry.HidesInInspector(ddgiVolumeId)) << "DDGIVolume";

    const auto isHidden = [](ComponentTypeId id)
    { return EditorComponentTraitsRegistry::Get().HidesInInspector(id); };
    InspectorComponentSignature signature;
    EXPECT_TRUE(signature.Update(std::vector<ComponentTypeId>{moverId}, isHidden));
    EXPECT_FALSE(signature.Update(std::vector<ComponentTypeId>{moverId, smallId}, isHidden))
        << "adding AiCellsSmall";
    EXPECT_FALSE(signature.Update(std::vector<ComponentTypeId>{moverId, mediumId}, isHidden))
        << "replacing with AiCellsMedium";
    EXPECT_FALSE(signature.Update(std::vector<ComponentTypeId>{moverId, largeId}, isHidden))
        << "replacing with AiCellsLarge";
    EXPECT_FALSE(signature.Update(std::vector<ComponentTypeId>{moverId, smallId, mediumId, largeId}, isHidden))
        << "adding all three AI cell buffers";
    EXPECT_FALSE(signature.Update(std::vector<ComponentTypeId>{moverId}, isHidden))
        << "removing all three AI cell buffers";
}

// Runtime AI state-tree and decision trace buffers are system-managed, not user-authored inspector fields,
// so built-in traits hide them while keeping author-facing AI, navigation, and built-in components shown.
TEST(InspectorComponentSignatureTests, RuntimeAiComponentsAreHiddenInTheInspector)
{
    GameEngine::RegisterBuiltInComponentTraits();

    const EditorComponentTraitsRegistry& registry = EditorComponentTraitsRegistry::Get();
    const ComponentTypeId stateTreeId =
        GameEngine::ECS::GetComponentTypeId<GameEngine::Components::AiStateTree>();
    const ComponentTypeId traceId = GameEngine::ECS::GetComponentTypeId<GameEngine::Components::AiTrace>();
    const ComponentTypeId pathTraceId =
        GameEngine::ECS::GetComponentTypeId<GameEngine::Components::AiPathTrace>();

    EXPECT_TRUE(registry.HidesInInspector(stateTreeId)) << "AiStateTree";
    EXPECT_TRUE(registry.HidesInInspector(traceId)) << "AiTrace";
    EXPECT_TRUE(registry.HidesInInspector(pathTraceId)) << "AiPathTrace";

    const ComponentTypeId aiAgentId = GameEngine::ECS::GetComponentTypeId<GameEngine::Components::AiAgent>();
    const ComponentTypeId aiGroupId = GameEngine::ECS::GetComponentTypeId<GameEngine::Components::AiGroup>();
    const ComponentTypeId aiClockId = GameEngine::ECS::GetComponentTypeId<GameEngine::Components::AiClock>();
    const ComponentTypeId navObstacleId =
        GameEngine::ECS::GetComponentTypeId<GameEngine::Components::NavigationObstacle>();
    const ComponentTypeId navDebugId =
        GameEngine::ECS::GetComponentTypeId<GameEngine::Components::NavigationDebugSettings>();
    const ComponentTypeId moverId =
        GameEngine::ECS::GetComponentTypeId<GameEngine::Components::SpatialGridMover>();
    const ComponentTypeId navSourceId =
        GameEngine::ECS::GetComponentTypeId<GameEngine::Components::NavigationSource>();
    const ComponentTypeId groundStreamingId =
        GameEngine::ECS::GetComponentTypeId<GameEngine::Components::GroundStreamingSource>();
    const ComponentTypeId ddgiVolumeId =
        GameEngine::ECS::GetComponentTypeId<GameEngine::Components::DDGIVolume>();

    EXPECT_FALSE(registry.HidesInInspector(aiAgentId)) << "AiAgent";
    EXPECT_FALSE(registry.HidesInInspector(aiGroupId)) << "AiGroup";
    EXPECT_FALSE(registry.HidesInInspector(aiClockId)) << "AiClock";
    EXPECT_FALSE(registry.HidesInInspector(navObstacleId)) << "NavigationObstacle";
    EXPECT_FALSE(registry.HidesInInspector(navDebugId)) << "NavigationDebugSettings";
    EXPECT_FALSE(registry.HidesInInspector(moverId)) << "SpatialGridMover";
    EXPECT_FALSE(registry.HidesInInspector(navSourceId)) << "NavigationSource";
    EXPECT_FALSE(registry.HidesInInspector(groundStreamingId)) << "GroundStreamingSource";
    EXPECT_FALSE(registry.HidesInInspector(ddgiVolumeId)) << "DDGIVolume";

    const auto isHidden = [](ComponentTypeId id)
    { return EditorComponentTraitsRegistry::Get().HidesInInspector(id); };
    InspectorComponentSignature signature;
    EXPECT_TRUE(signature.Update(std::vector<ComponentTypeId>{aiAgentId}, isHidden));
    EXPECT_FALSE(signature.Update(std::vector<ComponentTypeId>{aiAgentId, stateTreeId}, isHidden))
        << "adding AiStateTree";
    EXPECT_FALSE(signature.Update(std::vector<ComponentTypeId>{aiAgentId, traceId}, isHidden))
        << "replacing with AiTrace";
    EXPECT_FALSE(signature.Update(std::vector<ComponentTypeId>{aiAgentId, pathTraceId}, isHidden))
        << "replacing with AiPathTrace";
    EXPECT_FALSE(
        signature.Update(std::vector<ComponentTypeId>{aiAgentId, stateTreeId, traceId, pathTraceId}, isHidden))
        << "adding all three runtime AI components";
    EXPECT_FALSE(signature.Update(std::vector<ComponentTypeId>{aiAgentId}, isHidden))
        << "removing all three runtime AI components";
}

// KinematicBody is a derived tag written by PhysicsInitSystem from PhysicsBody::motionType, so the
// physics body inspector registration hides it while keeping PhysicsBody shown.
TEST(InspectorComponentSignatureTests, KinematicBodyIsHiddenInTheInspector)
{
    GameEngine::RegisterPhysicsBodyInspector();

    const EditorComponentTraitsRegistry& registry = EditorComponentTraitsRegistry::Get();
    const ComponentTypeId kinematicBodyId =
        GameEngine::ECS::GetComponentTypeId<GameEngine::Components::KinematicBody>();
    const ComponentTypeId physicsBodyId =
        GameEngine::ECS::GetComponentTypeId<GameEngine::Components::PhysicsBody>();

    EXPECT_TRUE(registry.HidesInInspector(kinematicBodyId)) << "KinematicBody";
    EXPECT_FALSE(registry.HidesInInspector(physicsBodyId)) << "PhysicsBody";

    const auto isHidden = [](ComponentTypeId id)
    { return EditorComponentTraitsRegistry::Get().HidesInInspector(id); };
    InspectorComponentSignature signature;
    EXPECT_TRUE(signature.Update(std::vector<ComponentTypeId>{physicsBodyId}, isHidden));
    EXPECT_FALSE(signature.Update(std::vector<ComponentTypeId>{physicsBodyId, kinematicBodyId}, isHidden))
        << "adding KinematicBody";
    EXPECT_FALSE(signature.Update(std::vector<ComponentTypeId>{physicsBodyId}, isHidden))
        << "removing KinematicBody";
}

} // namespace
