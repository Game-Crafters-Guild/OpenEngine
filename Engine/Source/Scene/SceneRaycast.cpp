#include "Scene/SceneRaycast.h"

#include "AssetCore/AssetEvents.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "ECS/Components.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Ray.h"
#include "Mathematics/Vector4.h"
#include "MeshPicking/MeshBvh.h"
#include "MeshPicking/PickTypes.h"
#include "Scene/MeshBvhCache.h"
#include "Scene/SceneRaycastHost.h"
#include "Scene/SceneTlas.h"
#include "Scene/TerrainPicking.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <mutex>

namespace GameEngine::Scene
{

namespace
{

using Mathematics::Vector3;

using Mathematics::WorldRay;

// Produce the renderer's model GUID and a validity flag (some renderers
// haven't been assigned a model yet).
bool ExtractGuid(const Components::MeshRenderer& mr, GUID& outGuid)
{
    if (mr.modelAssetGuid.IsNull())
        return false;
    outGuid = mr.modelAssetGuid.ToGuid();
    return true;
}

// Resolve the CPU mesh data for a renderer. For built-in primitives the
// geometry comes from PrimitiveGenerator::CachedMeshByGuid; for asset-backed
// renderers we fetch the ModelAsset out of AssetManager (no force-load:
// silently skip if not yet resident). Returns nullptr on miss.
const Mesh* ResolveCpuMesh(const GUID& guid,
                           uint32 submesh,
                           PickableKind& outKind)
{
    if (const Mesh* prim = Engine::Renderer::PrimitiveGenerator::CachedMeshByGuid(guid))
    {
        outKind = PickableKind::Primitive;
        return prim;
    }

    auto& assetManager = EngineCore::GetInstance().GetAssetManager();
    auto asset = assetManager.GetAsset(guid);
    if (!asset)
        return nullptr;
    auto* modelAsset = dynamic_cast<ModelAsset*>(asset.get());
    if (!modelAsset || !modelAsset->IsLoaded())
        return nullptr;
    if (submesh >= modelAsset->GetMeshCount())
        return nullptr;

    outKind = PickableKind::Mesh;
    return &modelAsset->GetMesh(submesh);
}

const Mesh* ResolveRegisteredCpuMesh(const Components::MeshRenderer& mr, PickableKind& outKind)
{
    const Rendering::MeshGPURegistry* meshRegistry = EngineCore::GetInstance().GetMeshRegistry();
    if (!meshRegistry)
        return nullptr;

    const Rendering::MeshGPUEntry* entry =
        Engine::Renderer::FindRendererMeshEntry(*meshRegistry, mr);
    if (!entry || !entry->cpuMesh)
        return nullptr;

    outKind = PickableKind::Mesh;
    return entry->cpuMesh.get();
}

// World-space triangle normal at the hit: the local face normal through the inverse transpose of
// the world matrix's upper 3x3, renormalized, so it stays perpendicular to the face under
// non-uniform scale. `inverseWorld` is the inverse of the entity's matrix; its translation is not read.
Vector3 ComputeWorldNormal(const Mesh& mesh,
                           uint32 triangleIndex,
                           const Mathematics::Matrix4x4& inverseWorld)
{
    if (triangleIndex == ~0u)
        return Vector3(0.0f, 1.0f, 0.0f);
    const uint32 base = triangleIndex * 3u;
    if (base + 2u >= mesh.Indices.size())
        return Vector3(0.0f, 1.0f, 0.0f);
    const uint32 i0 = mesh.Indices[base + 0];
    const uint32 i1 = mesh.Indices[base + 1];
    const uint32 i2 = mesh.Indices[base + 2];
    if (i0 >= mesh.Vertices.size() || i1 >= mesh.Vertices.size() || i2 >= mesh.Vertices.size())
        return Vector3(0.0f, 1.0f, 0.0f);

    const auto& a = mesh.Vertices[i0].Position;
    const auto& b = mesh.Vertices[i1].Position;
    const auto& c = mesh.Vertices[i2].Position;
    const Vector3 v0(a[0], a[1], a[2]);
    const Vector3 v1(b[0], b[1], b[2]);
    const Vector3 v2(c[0], c[1], c[2]);
    const Vector3 nLocal = Vector3::Cross(v1 - v0, v2 - v0).Normalize();

    // w = 0 keeps the translation out; only the upper 3x3 of the transpose reaches xyz.
    const Mathematics::Vector4 transformed = Mathematics::Transpose(inverseWorld).Transform(
        Mathematics::Vector4(nLocal.x, nLocal.y, nLocal.z, 0.0f));
    const Vector3 worldNormal(transformed.x, transformed.y, transformed.z);
    const float32 len = worldNormal.Length();
    if (len > 1e-6f)
        return worldNormal * (1.0f / len);
    return Vector3(0.0f, 1.0f, 0.0f);
}

Vector3 ComputeAabbHitNormal(const Mathematics::AABB& box, const Vector3& point)
{
    struct Candidate
    {
        float32 Distance;
        Vector3 Normal;
    };

    const Candidate candidates[] = {
        {std::fabs(point.x - box.min.x), Vector3(-1.0f, 0.0f, 0.0f)},
        {std::fabs(point.x - box.max.x), Vector3( 1.0f, 0.0f, 0.0f)},
        {std::fabs(point.y - box.min.y), Vector3(0.0f, -1.0f, 0.0f)},
        {std::fabs(point.y - box.max.y), Vector3(0.0f,  1.0f, 0.0f)},
        {std::fabs(point.z - box.min.z), Vector3(0.0f, 0.0f, -1.0f)},
        {std::fabs(point.z - box.max.z), Vector3(0.0f, 0.0f,  1.0f)},
    };

    const Candidate* best = &candidates[0];
    for (const Candidate& candidate : candidates)
    {
        if (candidate.Distance < best->Distance)
            best = &candidate;
    }
    return best->Normal;
}

// `box` is the entity's box in the frame of the ray's origin.
void FillBoundsFallbackHit(const WorldRay& ray,
                           GameEngine::ECS::EntityHandle entity,
                           const Mathematics::AABB& box,
                           float32 boxEntry,
                           PickHit& outHit)
{
    if (boxEntry < 0.0f)
        boxEntry = 0.0f;

    const Vector3 hitFromOrigin = ray.Direction * boxEntry;

    outHit.Kind          = PickableKind::Bounds;
    outHit.Entity        = entity;
    outHit.SubmeshIndex  = 0u;
    outHit.TriangleIndex = ~0u;
    outHit.Barycentrics  = Vector3{};
    outHit.Point         = ray.Origin + hitFromOrigin;
    outHit.WorldNormal   = ComputeAabbHitNormal(box, hitFromOrigin);
    outHit.Distance      = boxEntry;
}

// Narrow-phase test of one entity: AABB cull, then the CPU mesh in local space by BVH or by each triangle. True and
// outHit filled on a hit; maxT bounds the ray length. isRecordedBox: bounds is the box that
// SceneTlas::SetRecordedBounds holds for a model that still loads.
bool TestEntityHit(const WorldRay& ray,
                   GameEngine::ECS::EntityHandle entity,
                   const Components::WorldTransform& worldXf,
                   const Components::MeshRenderer& mr,
                   const Components::LocalBounds* bounds,
                   bool isRecordedBox,
                   const PickOptions& options,
                   float32 maxT,
                   PickHit& outHit)
{
    if (!mr.RenderLayers.Intersects(options.LayerMask))
        return false;
    // A shadows-only mesh draws in no color pass: a ray passes through it, and the user selects it
    // in the Hierarchy.
    if (mr.shadowCasting == Components::ShadowCasting::ShadowsOnly)
        return false;

    const Mathematics::BoundingBox kDefault{};
    // The entity's matrix in the frame of the ray's origin: one subtraction in double. The box, the
    // inverse and the local ray then hold 32-bit values of the size of the ray's reach.
    const Mathematics::Matrix4x4 localToRay = worldXf.ToMatrix4x4(worldXf.GetPosition() - ray.Origin);
    const auto box = (bounds ? bounds->Box : kDefault).TransformToAABB(localToRay.Data());
    const Mathematics::Ray3D rayFromItsOrigin{Vector3{}, ray.Direction};
    float32 boxTMin = 0.0f, boxTMax = 0.0f;
    if (!Mathematics::IntersectRayAABB(rayFromItsOrigin, box, boxTMin, boxTMax))
        return false;
    const float32 boxEntry = (boxTMin >= 0.0f) ? boxTMin : 0.0f;
    if (boxEntry > maxT)
        return false;

    PickableKind kind = PickableKind::Mesh;
    const Mesh* meshPtr = nullptr;
    GUID guid{};
    if (ExtractGuid(mr, guid))
        meshPtr = ResolveCpuMesh(guid, mr.meshId, kind);
    if (!meshPtr)
        meshPtr = ResolveRegisteredCpuMesh(mr, kind);
    if (!meshPtr || meshPtr->Indices.empty() || meshPtr->Vertices.empty())
    {
        // A recorded box around the ray's origin would hide each mesh inside it. IntersectRayAABB gives 0 there.
        if (!options.IncludeBoundsFallback || (isRecordedBox && boxTMin <= 0.0f))
            return false;
        FillBoundsFallbackHit(ray, entity, box, boxEntry, outHit);
        outHit.MeshBvhPending = isRecordedBox;
        return true;
    }
    if (kind == PickableKind::Primitive && !options.IncludePrimitives)
        return false;
    if (kind == PickableKind::Mesh && !options.IncludeMeshes)
        return false;

    const Mathematics::Matrix4x4 rayToLocal = Mathematics::Inverse(localToRay);

    // The ray starts at the zero point of its own frame, so the direction's end is the direction.
    const Vector3 localOrigin = rayToLocal.TransformPoint(Vector3{});
    const Vector3 localDir    = rayToLocal.TransformPoint(ray.Direction) - localOrigin;

    MeshPicking::PickHit raw;
    bool hit = false;
    bool testedByBvh = false;
    const uint32 triCount = static_cast<uint32>(meshPtr->Indices.size() / 3u);
    if (triCount >= MeshPicking::kMeshAutoBvhThreshold)
    {
        const MeshBvhLookup lookup = options.WaitForMeshBvh
                                         ? MeshBvhLookup{MeshBvhCache::Instance().GetOrBuild(guid, mr.meshId, *meshPtr)}
                                         : MeshBvhCache::Instance().TryGet(guid, mr.meshId, *meshPtr);
        // Testing every triangle instead would cost the calling thread what the job saves it.
        if (lookup.Pending)
        {
            if (!options.IncludeBoundsFallback)
            {
                // No hit, and the caller learns the mesh may change its answer.
                outHit.MeshBvhPending = true;
                outHit.Distance = boxEntry;
                return false;
            }
            FillBoundsFallbackHit(ray, entity, box, boxEntry, outHit);
            outHit.MeshBvhPending = true;
            return true;
        }
        if (lookup.Bvh)
        {
            hit = lookup.Bvh->Raycast(localOrigin, localDir, raw);
            testedByBvh = true;
        }
    }
    // Every triangle is tested only for a mesh without a BVH: one below kMeshAutoBvhThreshold,
    // or one whose BVH came out empty or failed to build. A BVH's miss is final.
    if (!testedByBvh)
    {
        MeshPicking::MeshView view;
        view.Positions    = reinterpret_cast<const Vector3*>(&meshPtr->Vertices[0].Position[0]);
        view.VertexStride = sizeof(Vertex);
        view.VertexCount  = static_cast<uint32>(meshPtr->Vertices.size());
        view.IndexCount   = static_cast<uint32>(meshPtr->Indices.size());
        view.Indices      = meshPtr->Indices.data();
        hit = MeshPicking::RayMesh(view, localOrigin, localDir, raw);
    }
    if (!hit || raw.Distance > maxT)
        return false;

    outHit.Kind          = kind;
    outHit.Entity        = entity;
    outHit.SubmeshIndex  = mr.meshId;
    outHit.TriangleIndex = raw.TriangleIndex;
    outHit.Barycentrics  = raw.Barycentrics;
    outHit.Point         = ray.Origin + ray.Direction * raw.Distance;
    outHit.WorldNormal   = ComputeWorldNormal(*meshPtr, raw.TriangleIndex, rayToLocal);
    outHit.Distance      = raw.Distance;
    return true;
}

// Whether the ray passes through `entity` as generated output (PickOptions::IncludeGenerated).
bool IsLeftOutAsGenerated(const ECS::World& world, ECS::EntityHandle entity, const PickOptions& options)
{
    return !options.IncludeGenerated && world.HasComponent<Components::RuntimeOnlyEntity>(entity);
}

// Whether `bounds`, from SceneTlas::RayBounds, is a recorded box: a bound entity has LocalBounds of its own.
bool IsRecordedBox(const ECS::World& world, ECS::EntityHandle entity, const Components::LocalBounds* bounds)
{
    return bounds && !world.HasComponent<Components::LocalBounds>(entity);
}

bool IsSkipped(GameEngine::ECS::World& world, GameEngine::ECS::EntityHandle entity,
               const HostRaycastInputs& host)
{
    return host.SkipEntity && host.SkipEntity(world, entity);
}

bool RaycastSingleEntity(const WorldRay& ray,
                         GameEngine::ECS::EntityHandle entity,
                         GameEngine::ECS::World& world,
                         float32 maxT,
                         const PickOptions& options,
                         const HostRaycastInputs& host,
                         PickHit& outHit)
{
    if (!world.IsValid(entity))
        return false;
    const auto* worldXf = world.GetComponent<Components::WorldTransform>(entity);
    const auto* mr      = world.GetComponent<Components::MeshRenderer>(entity);
    const auto* bounds  = GetSceneTlas(world).RayBounds(world, entity);
    if (!worldXf || !mr || IsSkipped(world, entity, host) || IsLeftOutAsGenerated(world, entity, options))
        return false;
    return TestEntityHit(ray, entity, *worldXf, *mr, bounds, IsRecordedBox(world, entity, bounds), options, maxT,
                         outHit);
}

bool IsIgnored(ECS::EntityHandle entity, const PickOptions& options)
{
    for (ECS::EntityHandle ignored : options.IgnoreEntities)
    {
        if (ignored == entity)
            return true;
    }
    return false;
}

// Raycast one entity through a mesh handed over as data (HostRaycastInputs::ExtraMeshes): the same
// narrow phase as a renderer's, with the layer and ignore rules.
bool RaycastExtraMesh(const WorldRay& ray,
                      ECS::World& world,
                      float32 maxT,
                      const PickOptions& options,
                      const RaycastMesh& mesh,
                      PickHit& outHit)
{
    if (!world.IsValid(mesh.Entity) || !options.LayerMask.Intersects(mesh.RenderLayers) ||
        !mesh.Mesh.IsValid() || IsIgnored(mesh.Entity, options) || IsLeftOutAsGenerated(world, mesh.Entity, options))
        return false;
    const auto* worldXf = world.GetComponent<Components::WorldTransform>(mesh.Entity);
    if (!worldXf)
        return false;
    const auto* bounds = world.GetComponent<Components::LocalBounds>(mesh.Entity);

    Components::MeshRenderer synthetic{};
    synthetic.meshGpuHandleId = mesh.Mesh.id;
    synthetic.RenderLayers = mesh.RenderLayers;
    synthetic.modelAssetGuid.Set(mesh.ModelAsset);

    return TestEntityHit(ray, mesh.Entity, *worldXf, synthetic, bounds, /*isRecordedBox=*/false, options, maxT, outHit);
}

// Restricted-entity variant over the extra meshes: the first entry for the entity that hits.
bool RaycastRestrictedExtraMesh(const WorldRay& ray,
                                ECS::World& world,
                                float32 maxT,
                                const PickOptions& options,
                                const HostRaycastInputs& host,
                                PickHit& outHit)
{
    for (const RaycastMesh& mesh : host.ExtraMeshes)
    {
        if (mesh.Entity == options.RestrictToEntity &&
            RaycastExtraMesh(ray, world, maxT, options, mesh, outHit))
            return true;
    }
    return false;
}

// Lazy: register an AssetEvent callback the first time a ray is cast, so
// hot-reloading or destroying a model invalidates its cached BVH. Lazy
// because the cache is empty until a ray is cast, and EngineCore is
// alive by then.
//
// Uses dispatcher-pointer comparison (not std::call_once) so a recreated
// AssetManager (test harness, project reload) gets the callback re-attached
// on its new dispatcher. The previous registration is implicitly cleaned up
// by the old dispatcher's destruction.
//
// Note on event timing: AssetModified fires on the file-watcher thread BEFORE
// AssetManager::CheckForReloads mutates the asset on the main thread. We
// invalidate eagerly; if a pick races between the invalidate and the actual
// reload, it rebuilds from old vertex data. AssetReloaded then fires after
// the mutation and we invalidate again. Worst case: one wasted build per
// reload. Acceptable.
void EnsureAssetReloadHookRegistered()
{
    static std::atomic<const AssetEventDispatcher*> s_LastDispatcher{nullptr};
    static std::mutex s_RegMutex;

    auto& assetMgr   = EngineCore::GetInstance().GetAssetManager();
    auto& dispatcher = assetMgr.GetEventDispatcher();
    if (s_LastDispatcher.load(std::memory_order_acquire) == &dispatcher)
        return;

    std::lock_guard lock(s_RegMutex);
    if (s_LastDispatcher.load(std::memory_order_relaxed) == &dispatcher)
        return;

    dispatcher.AddCallback([](const AssetEvent& ev)
    {
        if (ev.Type != AssetType::Model || ev.AssetGuid.IsNull())
            return;
        switch (ev.EventType)
        {
            case AssetEventType::AssetModified:
            case AssetEventType::AssetReloaded:
            case AssetEventType::AssetDestroyed:
                // Forward AssetPath so the destroy handler can resolve the
                // disk cache directory after the GUID is erased from m_Assets.
                MeshBvhCache::Instance().InvalidateAsset(ev.AssetGuid, ev.AssetPath);
                break;
            default:
                break;
        }
    });
    s_LastDispatcher.store(&dispatcher, std::memory_order_release);
}

// A terrain surface hit as a scene pick. Terrain carries no triangle identity, so the mesh-only
// fields stay at their "not applicable" defaults. The point and the distance are the terrain
// pick's (TerrainPickHit).
PickHit MakeTerrainPick(const TerrainPickHit& terrainHit)
{
    PickHit hit{};
    hit.Kind          = PickableKind::Terrain;
    hit.Entity        = terrainHit.Entity;
    hit.SubmeshIndex  = 0u;
    hit.TriangleIndex = ~0u;
    hit.Barycentrics  = Vector3{};
    hit.Point         = terrainHit.Point;
    hit.WorldNormal   = terrainHit.WorldNormal;
    hit.Distance      = terrainHit.Distance;
    hit.CoarseHeight  = terrainHit.CoarseHeight;
    return hit;
}

// The TLAS walk's options for a scene raycast: its reach, layers, disabled rule and ignore list.
TraverseRayOptions MakeTraverseOptions(const PickOptions& options, float32 maxDistance)
{
    TraverseRayOptions traverseOptions;
    traverseOptions.MaxDistance     = maxDistance;
    traverseOptions.LayerMask       = options.LayerMask;
    traverseOptions.IncludeDisabled = options.IncludeDisabled;
    traverseOptions.IgnoreEntities  = options.IgnoreEntities;
    return traverseOptions;
}

// Tests the renderer of one TLAS leaf. False for an entity with no world transform or renderer and
// for one the options or the host skip; else TestEntityHit at the leaf's world transform.
bool TestTlasLeaf(const WorldRay& ray,
                  GameEngine::ECS::World& world,
                  const SceneTlas& tlas,
                  const TlasInstance& instance,
                  const PickOptions& options,
                  const HostRaycastInputs& host,
                  float32 maxT,
                  PickHit& outHit)
{
    if (IsLeftOutAsGenerated(world, instance.Entity, options))
        return false;
    const auto* worldTransform = world.GetComponent<Components::WorldTransform>(instance.Entity);
    const auto* renderer       = world.GetComponent<Components::MeshRenderer>(instance.Entity);
    if (!worldTransform || !renderer || IsSkipped(world, instance.Entity, host))
        return false;
    const auto* bounds = tlas.RayBounds(world, instance.Entity);
    return TestEntityHit(ray, instance.Entity, *worldTransform, *renderer, bounds,
                         IsRecordedBox(world, instance.Entity, bounds), options, maxT, outHit);
}

// Relative tolerance under which a mesh hit and a terrain hit count as one distance: 1 mm at
// 100 m, a few float32 steps of the distance.
constexpr float32 kSurfaceTieTolerance = 1.0e-5f;

// Whether a terrain hit lies in front of a mesh hit. At the same distance the mesh answers: a mesh
// laid flush on the ground (a road, a floor plate) is what the author put on top of it.
bool TerrainInFront(float32 terrainDistance, float32 meshDistance)
{
    return terrainDistance < meshDistance - kSurfaceTieTolerance * std::max(meshDistance, 1.0f);
}

// The nearest hit so far, and the nearest box entry of a mesh that gave no hit because its BVH
// is pending, which matters only when nothing nearer was hit. BestT is the ray's farthest distance until a hit.
struct NearestHit
{
    float32 BestT = 0.0f;
    float32 NearestPendingT = std::numeric_limits<float32>::infinity();
    PickResult Result{};

    // Whether a hit at `t` would be the answer. The farthest distance itself counts, and of two hits at one
    // distance the first stays.
    bool Improves(float32 t) const { return Result.Hit ? t < BestT : t <= BestT; }

    void Consider(bool hit, const PickHit& candidate)
    {
        if (hit)
        {
            if (!Improves(candidate.Distance))
                return;
            BestT       = candidate.Distance;
            Result.Hit  = true;
            Result.Best = candidate;
        }
        else if (candidate.MeshBvhPending)
            NearestPendingT = std::min(NearestPendingT, candidate.Distance);
    }

    PickResult Finish()
    {
        Result.MeshBvhPending = Improves(NearestPendingT);
        return Result;
    }
};

}

PickResult RaycastSceneForHost(const Mathematics::WorldRay& ray,
                               GameEngine::ECS::World& world,
                               const PickOptions& options,
                               const HostRaycastInputs& host)
{
    GE_CPU_PROFILE_SCOPE("SceneRaycast.RaycastScene");
    // The walk splits the origin into a sector; an origin that the split cannot hold gives no hit.
    if (!ray.Origin.IsInSectorRange())
        return PickResult{};
    EnsureAssetReloadHookRegistered();

    NearestHit nearest;
    nearest.BestT = std::min(options.MaxDistance, std::numeric_limits<float32>::max());

    // Restricted-entity path: single mesh, no terrain, no broad scan.
    if (world.IsValid(options.RestrictToEntity))
    {
        PickHit hit{};
        const bool hitRenderer = RaycastSingleEntity(ray, options.RestrictToEntity, world, nearest.BestT,
                                                     options, host, hit);
        nearest.Consider(hitRenderer, hit);
        if (!hitRenderer)
        {
            PickHit extraHit{};
            nearest.Consider(
                RaycastRestrictedExtraMesh(ray, world, nearest.BestT, options, host, extraHit), extraHit);
        }
        return nearest.Finish();
    }

    // Mesh broad phase: the TLAS walk; TestEntityHit runs once per leaf.
    if (options.IncludeMeshes || options.IncludePrimitives)
    {
        auto& tlas = GetSceneTlas(world);
        if (options.WaitForSceneTlas)
            tlas.WaitCurrent(world); // blocks after a change, or for one pending cost rebuild

        // Leaves come in entry-t order, measured from the ray's exact origin as the hit distances
        // are. Once a hit at the next leaf's entry t is no better than the best one, no further leaf can
        // yield a better hit.
        auto considerLeaf = [&ray, &world, &tlas, &options, &host, &nearest](
                                const TlasInstance& instance, float32 tEnter, float32 /*tExit*/) -> bool {
            if (!nearest.Improves(tEnter))
                return false;
            PickHit hit;
            const bool hitLeaf = TestTlasLeaf(ray, world, tlas, instance, options, host, nearest.BestT, hit);
            nearest.Consider(hitLeaf, hit);
            return true;
        };
        tlas.TraverseRay(ray, MakeTraverseOptions(options, nearest.BestT), considerLeaf);
    }

    if (options.IncludeMeshes)
    {
        for (const RaycastMesh& mesh : host.ExtraMeshes)
        {
            PickHit hit{};
            nearest.Consider(RaycastExtraMesh(ray, world, nearest.BestT, options, mesh, hit), hit);
        }
    }

    if (options.IncludeTerrain)
    {
        TerrainPickHit terrainHit;
        if (RaycastTerrain(ray, world, nearest.BestT, options.TerrainHeights, terrainHit) &&
            (!nearest.Result.Hit || TerrainInFront(terrainHit.Distance, nearest.BestT)))
        {
            nearest.BestT = terrainHit.Distance;
            nearest.Result.Hit  = true;
            nearest.Result.Best = MakeTerrainPick(terrainHit);
        }
    }

    return nearest.Finish();
}

bool RaycastSceneAllForHost(const Mathematics::WorldRay& ray,
                            GameEngine::ECS::World& world,
                            std::vector<PickHit>& outHits,
                            const PickOptions& options,
                            const HostRaycastInputs& host)
{
    GE_CPU_PROFILE_SCOPE("SceneRaycast.RaycastSceneAll");
    outHits.clear();
    // The walk splits the origin into a sector; an origin that the split cannot hold gives no hit.
    if (!ray.Origin.IsInSectorRange())
        return false;
    EnsureAssetReloadHookRegistered();

    bool meshPending = false;

    const float32 maxT = std::min(options.MaxDistance, std::numeric_limits<float32>::max());

    if (options.IncludeMeshes || options.IncludePrimitives)
    {
        auto& tlas = GetSceneTlas(world);
        if (options.WaitForSceneTlas)
            tlas.WaitCurrent(world);

        // Every leaf is visited: the walk collects all hits along the ray.
        auto collectLeaf = [&ray, &world, &tlas, &options, &host, &outHits, &meshPending, maxT](
                               const TlasInstance& instance, float32 /*tEnter*/, float32 /*tExit*/) -> bool {
            PickHit hit;
            if (TestTlasLeaf(ray, world, tlas, instance, options, host, maxT, hit))
                outHits.push_back(hit);
            else
                meshPending |= hit.MeshBvhPending;
            return true;
        };
        tlas.TraverseRay(ray, MakeTraverseOptions(options, maxT), collectLeaf);
    }

    if (options.IncludeMeshes)
    {
        for (const RaycastMesh& mesh : host.ExtraMeshes)
        {
            PickHit hit{};
            if (RaycastExtraMesh(ray, world, maxT, options, mesh, hit))
                outHits.push_back(hit);
            else
                meshPending |= hit.MeshBvhPending;
        }
    }

    std::sort(outHits.begin(), outHits.end(), [](const PickHit& a, const PickHit& b) {
        return a.Distance < b.Distance;
    });

    // Terrain is one surface, so it contributes at most its nearest hit, enough for the
    // click-through stack to step past it onto whatever the ray reaches behind. It goes behind
    // every mesh hit it does not lie in front of: the tie rule of RaycastScene.
    if (options.IncludeTerrain)
    {
        TerrainPickHit terrainHit;
        if (RaycastTerrain(ray, world, maxT, options.TerrainHeights, terrainHit))
        {
            const auto firstBehind = std::find_if(outHits.begin(), outHits.end(),
                                                  [&terrainHit](const PickHit& hit) {
                                                      return TerrainInFront(terrainHit.Distance, hit.Distance);
                                                  });
            outHits.insert(firstBehind, MakeTerrainPick(terrainHit));
        }
    }
    return meshPending;
}

PickResult RaycastScene(const Mathematics::WorldRay& ray,
                        GameEngine::ECS::World& world,
                        const PickOptions& options)
{
    return RaycastSceneForHost(ray, world, options, HostRaycastInputs{});
}

bool RaycastSceneAll(const Mathematics::WorldRay& ray,
                     GameEngine::ECS::World& world,
                     std::vector<PickHit>& outHits,
                     const PickOptions& options)
{
    return RaycastSceneAllForHost(ray, world, outHits, options, HostRaycastInputs{});
}

}
