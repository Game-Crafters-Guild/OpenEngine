#pragma once

// The GPUScene row of one drawn world instance and its per-view submissions: what every writer of world rows
// (RenderExtractionSystem's lanes, the far rows of FarDrawGroups) builds a row and its records with, so rows
// written by two writers from the same inputs hold the same bytes.

#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "ECS/ChangeFilter.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/RenderLayerMask.h"
#include "Types/Types.h"

#include <span>
#include <vector>

namespace GameEngine::Rendering
{
struct GPUFarSphere;
struct GPUInstance;
struct ViewDesc;
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{

/// GPUInstance flag bits (layout: GPUInstanceDepthClass.h). A row casts when its Shadow Casting is not Off and its
/// LocalBounds (when it has one) casts; Shadows Only sets bit 7 with bit 0 and clears bit 6; the Scene View eye sets
/// only bit 8, which only its culls drop; a transmissive material sets bit 11 and a double-sided one bit 12. The
/// world's 16-bit key fills bits 16 to 31.
uint32 ComputeInstanceFlags(Components::ShadowCasting shadowCasting, bool boundsCastShadows, bool receiveShadows,
                            Rendering::MaterialDepthClass depthClass, bool doubleSided, bool sortedTransparent,
                            bool transmissive, bool giEmitter, bool editorHidden, bool shadowDynamic, uint64 worldId);

/// Builds the row of an instance with sector-local `matrix` in sector (sectorX, sectorY, sectorZ); `prevMatrix` is last
/// frame's matrix in this sector (`matrix` with no history). The bounds are local; without bounds the sphere is the
/// translation with radius 1. `poseReach` is the mesh's PoseReachOf in local metres (0 for a rigid mesh).
void BuildGpuInstancePayload(Rendering::GPUInstance& instance, const Mathematics::Matrix4x4& matrix,
                             const Mathematics::Matrix4x4& prevMatrix, bool hasBounds,
                             const Mathematics::Vector3& boundsCenter, float localBoundsRadius, uint32 mshIdx,
                             uint32 matIdx, uint32 flags, float lodBias, float poseReach, uint32 skinPaletteOffset,
                             uint32 runtimeId,
                             int32 sectorX, int32 sectorY, int32 sectorZ, Rendering::RenderLayerMask renderLayers);

/// The far sphere of a row with sector-local `matrix`: the sphere of `localCenter` and `localRadius` in the row's frame,
/// moved as BuildGpuInstancePayload moves a row's bounds, so a part on its root's frame and the root's far row hold the
/// same bytes. `lodBias` is the far decision's bias.
Rendering::GPUFarSphere MakeFarSphere(const Mathematics::Matrix4x4& matrix, const Mathematics::Vector3& localCenter,
                                      float localRadius, float lodBias);

/// The matrix `drawn` that a row drew with last frame in sector `lastSector`, expressed in sector `sector`; `drawn`
/// itself when the sector did not change. The motion-vector source of a rebuilt row.
Mathematics::Matrix4x4 PreviousMatrixInSector(const Mathematics::Matrix4x4& drawn, const Mathematics::Vector3Int& lastSector,
                                              const Mathematics::Vector3Int& sector);

/// Whether `view` draws the world `worldId`: a view of that world, or of every world (world id 0).
bool ViewDrawsWorld(const Rendering::ViewDesc& view, uint64 worldId);

/// An ordered hash of the views of `views` that draw world `worldId`: each view's id, world and active layers, then
/// their count. With `persistentOnly` the OnDemand views (probe captures, mirrors) are left out. A change of the hash is
/// a change of the views that a world's submissions name.
uint64 HashWorldViews(std::span<const Rendering::ViewDesc> views, uint64 worldId, bool persistentOnly);

/// `entity`'s component C when it has one and it is switched on; null otherwise.
template <typename C>
const C* EnabledComponent(const ECS::World& world, ECS::EntityHandle entity)
{
    const C* component = world.GetComponent<C>(entity);
    return component && world.IsComponentEnabled(entity, ECS::GetComponentTypeId<C>()) ? component : nullptr;
}

/// True when a chunk with component C took a write grant since `gate`. The gate takes `entrySampledVersion`, the
/// world's system version read before the caller's reads, so a write in the same run is seen by the next call.
template <typename C>
bool ColumnChangedSince(ECS::World& world, ECS::ChangeGate& gate, uint64 entrySampledVersion)
{
    const bool fired = world.Query<ECS::Read<C>>().template ColumnChangedSince<C>(gate);
    gate.LastRunVersion = entrySampledVersion;
    return fired;
}

/// Calls `visit.template operator()<C>()` for each component C whose holder's row changes each frame through a channel
/// that no change probe sees (a skin palette, an animation, morph weights): the extraction fast lane keeps such a holder
/// in its AnimatedRowSubset, which reads the holder's components again when one of these inputs can have changed.
template <typename Visit>
void ForEachRefreshedEachFrameComponent(Visit&& visit)
{
    visit.template operator()<Components::SkinnedMeshRenderer>();
    visit.template operator()<Components::SkeletonRef>();
    visit.template operator()<Components::AnimatorRef>();
    visit.template operator()<Components::MorphTargetWeights>();
}

/// Whether extraction prepares the row of `entity` again every frame (ForEachRefreshedEachFrameComponent).
bool IsRefreshedEachFrame(const ECS::World& world, ECS::EntityHandle entity);

/// Appends one record per view of `matchingViews` whose active layers meet `renderLayers`.
void EmitSubmissions(std::vector<WorldSubmissionRecord>& subs, const std::vector<const Rendering::ViewDesc*>& matchingViews,
                     MeshGPUHandle meshHandle, const Material* material, uint32 instanceIndex, uint32 flags,
                     Rendering::RenderLayerMask renderLayers);

} // namespace GameEngine::Engine::Renderer
