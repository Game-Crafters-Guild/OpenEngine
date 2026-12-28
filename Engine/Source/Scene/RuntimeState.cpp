#include "Scene/RuntimeState.h"

#include "AIECS/Components/AiGroup.h"
#include "Components/Animation/Animator.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "ECS/Component/ComponentRegistry.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "TerrainECS/TerrainRenderPublication.h"

#include <algorithm>
#include <cstring>
#include <type_traits>

namespace GameEngine::Scene
{
namespace
{
template <typename... TComponents>
struct ComponentTypes
{
};

using TypesWithRuntimeState =
    ComponentTypes<Components::AiGroup, Components::Animator, Components::CharacterController,
                   Components::MorphTargetWeights, Components::NavigationSurface, Components::PhysicsBody,
                   Components::SplineComponent, Components::Terrain>;

template <typename T>
bool TakeAs(ECS::ComponentTypeId typeId, std::span<std::uint8_t> values, std::span<const std::uint8_t> owner)
{
    static_assert(std::is_trivially_copyable_v<T>);
    if (typeId != ECS::GetComponentTypeId<T>())
        return false;
    if (values.size() != sizeof(T) || (!owner.empty() && owner.size() != sizeof(T)))
        return true;
    T taken;
    T own{};
    std::memcpy(&taken, values.data(), sizeof(T));
    if (!owner.empty())
        std::memcpy(&own, owner.data(), sizeof(T));
    TakeRuntimeState(taken, own);
    std::memcpy(values.data(), &taken, sizeof(T));
    return true;
}

template <typename... TComponents>
bool IsOneOf(ComponentTypes<TComponents...>, ECS::ComponentTypeId typeId)
{
    return ((typeId == ECS::GetComponentTypeId<TComponents>()) || ...);
}

template <typename... TComponents>
void TakeAsOneOf(ComponentTypes<TComponents...>, ECS::ComponentTypeId typeId, std::span<std::uint8_t> values,
                 std::span<const std::uint8_t> owner)
{
    (void)(TakeAs<TComponents>(typeId, values, owner) || ...);
}
} // namespace

void TakeRuntimeState(Components::AiGroup& values, const Components::AiGroup& owner)
{
    values.Knowledge = owner.Knowledge;
}

// The system makes a new player when the graph of the values is not the one of the player.
void TakeRuntimeState(Components::Animator& values, const Components::Animator& owner)
{
    values.graphRuntimeId = owner.graphRuntimeId;
    values.graphInstanceGuid = owner.graphInstanceGuid;
    values.graphPaused = owner.graphPaused;
    values.eventCollectorId = owner.eventCollectorId;
    values.pendingGraphParamCount = owner.pendingGraphParamCount;
    std::ranges::copy(owner.pendingGraphParams, values.pendingGraphParams);
}

void TakeRuntimeState(Components::CharacterController& values, const Components::CharacterController& owner)
{
    values.character = owner.character;
    values.createdMotor = owner.createdMotor;
    values.grounded = owner.grounded;
    values.groundNormalX = owner.groundNormalX;
    values.groundNormalY = owner.groundNormalY;
    values.groundNormalZ = owner.groundNormalZ;
    values.refusedBecausePhysicsBody = owner.refusedBecausePhysicsBody;
    values.animationDisplacementX = owner.animationDisplacementX;
    values.animationDisplacementY = owner.animationDisplacementY;
    values.animationDisplacementZ = owner.animationDisplacementZ;
    values.animationDisplacementSeconds = owner.animationDisplacementSeconds;
    values.hasAnimationDisplacement = owner.hasAnimationDisplacement;
    values.animationTurn = owner.animationTurn;
    values.animationTurnSeconds = owner.animationTurnSeconds;
    values.PreviousPhysicsTransform = owner.PreviousPhysicsTransform;
    values.HasPreviousPhysicsTransform = owner.HasPreviousPhysicsTransform;
    values.WritebackRecord = owner.WritebackRecord;
    // CharacterControllerSystem destroys `character` and makes one from the values.
    values.initialized = false;
}

void TakeRuntimeState(Components::MorphTargetWeights& values, const Components::MorphTargetWeights& owner)
{
    values.sourceMeshId = owner.sourceMeshId;
    values.sourceMeshGpuHandleId = owner.sourceMeshGpuHandleId;
    values.runtimeMeshGpuHandleId = owner.runtimeMeshGpuHandleId;
    std::ranges::copy(owner.sourceModelGuid, values.sourceModelGuid);
    std::ranges::copy(owner.runtimeModelGuid, values.runtimeModelGuid);
}

void TakeRuntimeState(Components::NavigationSurface& values, const Components::NavigationSurface& owner)
{
    values.NavMapIndex = owner.NavMapIndex;
    values.NavMapGeneration = owner.NavMapGeneration;
    values.OwnerWorldId = owner.OwnerWorldId;
    values.BakeRequested = owner.BakeRequested;
    values.BakePhase = owner.BakePhase;
    values.BakeFailure = owner.BakeFailure;
    values.BakeWait = owner.BakeWait;
    values.SettingsChanged = owner.SettingsChanged;
    values.MapHoldsBake = owner.MapHoldsBake;
    values.BakedMode = owner.BakedMode;
    values.BakeDone = owner.BakeDone;
    values.BakeTotal = owner.BakeTotal;
    values.BakedWalkable = owner.BakedWalkable;
    values.BakedBytes = owner.BakedBytes;
    values.BakeVersion = owner.BakeVersion;
    values.StaleTiles = owner.StaleTiles;
    values.TilesDirty = owner.TilesDirty;
    values.TilesBaking = owner.TilesBaking;
    values.TilesBuilt = owner.TilesBuilt;
    values.BlockingTileX = owner.BlockingTileX;
    values.BlockingTileZ = owner.BlockingTileZ;
    values.BlockingPoint = owner.BlockingPoint;
    values.BlockingModel = owner.BlockingModel;
}

void TakeRuntimeState(Components::PhysicsBody& values, const Components::PhysicsBody& owner)
{
    values.shape = owner.shape;
    values.body = owner.body;
    values.childShapeCount = owner.childShapeCount;
    std::ranges::copy(owner.childShapes, values.childShapes);
    values.prevPhysicsTransform = owner.prevPhysicsTransform;
    values.hasPrevPhysicsTransform = owner.hasPrevPhysicsTransform;
    values.MovingStepVersion = owner.MovingStepVersion;
    values.WritebackRecord = owner.WritebackRecord;
    // PhysicsInitSystem destroys the body and the shapes above and builds a body from the values.
    values.initialized = false;
}

void TakeRuntimeState(Components::SplineComponent& values, const Components::SplineComponent& owner)
{
    values.SplineDataIndex = owner.SplineDataIndex;
    values.SplineDataGeneration = owner.SplineDataGeneration;
}

void TakeRuntimeState(Components::Terrain& values, const Components::Terrain& owner)
{
    TerrainECS::TakeTerrainRuntimeState(values, owner);
}

bool HasRuntimeState(ECS::ComponentTypeId typeId)
{
    return IsOneOf(TypesWithRuntimeState{}, typeId);
}

void TakeRuntimeState(ECS::ComponentTypeId typeId, std::span<std::uint8_t> values, std::span<const std::uint8_t> owner)
{
    TakeAsOneOf(TypesWithRuntimeState{}, typeId, values, owner);
}

} // namespace GameEngine::Scene
