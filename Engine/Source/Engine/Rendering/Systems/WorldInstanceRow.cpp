#include "WorldInstanceRow.h"

#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Common/MatrixUtils.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Rendering/Core/GPUScene.h"
#include "Types/Fnv1a.h"

namespace GameEngine::Engine::Renderer
{

uint32 ComputeInstanceFlags(Components::ShadowCasting shadowCasting, bool boundsCastShadows, bool receiveShadows,
                            Rendering::MaterialDepthClass depthClass, bool doubleSided, bool sortedTransparent,
                            bool transmissive, bool giEmitter, bool editorHidden, bool shadowDynamic, uint64 worldId)
{
    uint32 flags = 0u;
    if (doubleSided)
        flags |= Rendering::kInstanceFlagDoubleSided;
    if (shadowDynamic)
        flags |= Rendering::kInstanceFlagShadowDynamic;
    if (shadowCasting != Components::ShadowCasting::Off && boundsCastShadows)
        flags |= Rendering::kInstanceFlagCastsShadows;
    if (shadowCasting == Components::ShadowCasting::ShadowsOnly)
        flags |= Rendering::kInstanceFlagShadowsOnly;
    if (receiveShadows)
        flags |= Rendering::kInstanceFlagReceivesShadows;
    flags |= Rendering::DepthClassInstanceFlagBits(depthClass);
    if (sortedTransparent)
        flags |= Rendering::kInstanceFlagSortedTransparent;
    if (transmissive)
        flags |= Rendering::kInstanceFlagTransmissive;
    // Emission belongs to a drawn surface: a shadows-only proxy publishes no DDGI light.
    if (giEmitter && shadowCasting != Components::ShadowCasting::ShadowsOnly)
        flags |= Rendering::kInstanceFlagGIEmitter;
    if (editorHidden)
        flags |= Rendering::kInstanceFlagEditorHidden;
    const uint32 worldKey16 = Rendering::PackWorldKey16(worldId);
    flags |= (worldKey16 << 16);
    return flags;
}

// One body for every writer: the fast path's byte-parity with the full lane (lock T4, D9 shadow validator)
// requires the same float operations in the same order.
void BuildGpuInstancePayload(Rendering::GPUInstance& instance, const Mathematics::Matrix4x4& matrix,
                             const Mathematics::Matrix4x4& prevMatrix, bool hasBounds,
                             const Mathematics::Vector3& boundsCenter, float localBoundsRadius, uint32 mshIdx,
                             uint32 matIdx, uint32 flags, float lodBias, float poseReach, uint32 skinPaletteOffset,
                             uint32 runtimeId, int32 sectorX, int32 sectorY, int32 sectorZ, Rendering::RenderLayerMask renderLayers)
{
    instance = Rendering::GPUInstance{};
    instance.transform = matrix;
    instance.prevTransform = prevMatrix;
    bool mirrored = false;
    Mathematics::Vector4 normalColumn0;
    Rendering::MatrixUtils::ComputeNormalMatrixColumns(matrix.Data(), normalColumn0, instance.normalMatrixCol1,
                                                       instance.normalMatrixCol2, &mirrored);
    instance.normalMatrixCol0 = Mathematics::Vector3(normalColumn0.x, normalColumn0.y, normalColumn0.z);
    instance.normalMatrixCol1.w = poseReach;
    instance.renderLayerMask = renderLayers.Bits;
    // Camera-relative rendering: the transform column and boundingCenter are local
    // to the instance sector, packed into the reserved words. Each consumer
    // composes them against its own origin sector.
    Rendering::PackSector(sectorX, sectorY, sectorZ, instance.sectorPacked[0], instance.sectorPacked[1]);
    if (hasBounds)
    {
        const float* elements = matrix.Data();
        instance.boundingCenter = matrix.TransformPoint(boundsCenter);
        // The sphere has to contain the mesh under the WHOLE transform, which
        // is that transform's largest singular value — the same number as its
        // largest COLUMN only while the basis is perpendicular, and short of it
        // on a sheared one (MatrixUtils::LargestAxisScale).
        // Keep the full margin for shear and uneven scale. Below unit scale the GPU shrinks
        // the local envelope, so keep that margin as a precaution against a world-space declaration.
        // Recheck on transform-only updates without changing the cached material flags.
        bool uniform = false;
        const bool motion = (flags & Rendering::kInstanceFlagBoundedMotion) != 0u;
        const float scale = Rendering::MatrixUtils::LargestAxisScale(elements, motion ? &uniform : nullptr);
        instance.boundingRadius = localBoundsRadius * scale;
        if (motion && (!uniform || scale < 1.0f))
            flags &= ~Rendering::kInstanceFlagBoundedMotion;
    }
    else
    {
        instance.boundingCenter = Mathematics::Vector3(matrix[3][0], matrix[3][1], matrix[3][2]);
        instance.boundingRadius = 1.0f;
    }
    instance.meshIndex = mshIdx;
    instance.materialIndex = matIdx;
    instance.flags = flags;
    // Winding parity is a pure function of the world matrix (re-derived on every
    // build from the det sign above), so it is NOT stored in LastFlags: the
    // transform-version gate already forces a rebuild on any matrix change,
    // including a mirror toggle, and the fast path rebuilds from the WorldTransform.
    if (mirrored)
        instance.flags |= Rendering::kInstanceFlagMirrored;
    instance.lodBias = lodBias;
    instance.skinPaletteOffset = skinPaletteOffset;
    instance.runtimeId = runtimeId;
}

Rendering::GPUFarSphere MakeFarSphere(const Mathematics::Matrix4x4& matrix, const Mathematics::Vector3& localCenter,
                                      float localRadius, float lodBias)
{
    // The same operations as the bounds of BuildGpuInstancePayload, in the same order.
    Rendering::GPUFarSphere sphere;
    sphere.center = matrix.TransformPoint(localCenter);
    sphere.radius = localRadius * Rendering::MatrixUtils::LargestAxisScale(matrix.Data());
    sphere.lodBias = lodBias;
    return sphere;
}

Mathematics::Matrix4x4 PreviousMatrixInSector(const Mathematics::Matrix4x4& drawn, const Mathematics::Vector3Int& lastSector,
                                              const Mathematics::Vector3Int& sector)
{
    if (lastSector == sector)
        return drawn;
    return PremultiplyTranslationBySectorDelta(drawn, lastSector, sector);
}

bool IsRefreshedEachFrame(const ECS::World& world, ECS::EntityHandle entity)
{
    bool refreshed = false;
    ForEachRefreshedEachFrameComponent([&world, entity, &refreshed]<typename C>()
                                       { refreshed = refreshed || world.HasComponent<C>(entity); });
    return refreshed;
}

bool ViewDrawsWorld(const Rendering::ViewDesc& view, uint64 worldId)
{
    return view.worldId == 0 || view.worldId == worldId;
}

uint64 HashWorldViews(std::span<const Rendering::ViewDesc> views, uint64 worldId, bool persistentOnly)
{
    // Ordered: a reorder of the views changes the order of the submissions that name them.
    uint64 hash = Hashing::kFnv1a64OffsetBasis;
    uint32 count = 0;
    for (const Rendering::ViewDesc& view : views)
    {
        if (!ViewDrawsWorld(view, worldId) ||
            (persistentOnly && view.participation == Rendering::ViewParticipation::OnDemand))
            continue;
        hash = Hashing::Fnv1a64Value(hash, view.id);
        hash = Hashing::Fnv1a64Value(hash, view.worldId);
        hash = Hashing::Fnv1a64Value(hash, view.ActiveRenderLayerMask().Bits);
        ++count;
    }
    return Hashing::Fnv1a64Value(hash, count);
}

void EmitSubmissions(std::vector<WorldSubmissionRecord>& subs, const std::vector<const Rendering::ViewDesc*>& matchingViews,
                     MeshGPUHandle meshHandle, const Material* material, uint32 instanceIndex, uint32 flags,
                     Rendering::RenderLayerMask renderLayers)
{
    for (const Rendering::ViewDesc* view : matchingViews)
    {
        if (!renderLayers.Intersects(view->ActiveRenderLayerMask()))
            continue;
        WorldSubmissionRecord sub{};
        sub.viewId = view->id;
        sub.meshHandle = meshHandle;
        sub.material = material;
        sub.instanceIndex = instanceIndex;
        sub.renderLayerMask = renderLayers;
        sub.flags = flags;
        subs.push_back(sub);
    }
}

} // namespace GameEngine::Engine::Renderer
