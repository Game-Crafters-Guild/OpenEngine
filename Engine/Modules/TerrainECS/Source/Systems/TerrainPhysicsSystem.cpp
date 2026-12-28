#include "TerrainECS/Systems/TerrainPhysicsSystem.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainRenderPublication.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/HeightPageStoreLoader.h"
#include "TerrainECS/TerrainSizingPlan.h"
#include "TerrainECS/Planet/PlanetChart.h"
#include "Ground/TerrainPendingGround.h"
#include "Planet/PlanetPageBodyFill.h"
#include "TerrainECS/Components/TerrainPageCollider.h"
#include "TerrainECS/Components/TerrainPlanetPageCollider.h"
#include "Components/Terrain/Terrain.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "ECS/ECS.h"
#include "ECS/WorldTemplateImplementations.inl"
#include "ECS/ECSTemplates.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "PhysicsECS/HeightFieldDataProvider.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Components/HeightFieldColliderShape.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"
#include "Types/FlatSet.h"

#include <algorithm>
#include <atomic>
#include <compare>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine::TerrainECS
{

// One planet page body fill on the job pool: what it was started for, its input and its samples. The
// job writes Samples and Filled, then releases Done; the main thread reads them after it acquires Done.
struct PlanetPageFill
{
    ECS::EntityHandle Planet;
    uint64 Epoch = 0;
    PageStreaming::PageAddress Page;
    uint64 LayerVersion = 0;
    // The body the samples refill; an invalid entity makes a new body.
    ECS::EntityHandle Body;
    TerrainService::PagePhysicsHandle Slot;

    PlanetPageBodyInput Input;
    std::vector<float32> Samples;
    bool Filled = false;
    std::atomic<bool> Done{false};

    // The job body. It frees the page copies once the samples are written.
    void Run()
    {
        GE_CPU_PROFILE_SCOPE("Terrain.PlanetBodyFill");
        Filled = FillPlanetPageBody(Input, Samples);
        Input.Pages = {};
        Done.store(true, std::memory_order_release);
    }
};

// The page colliders the sweep tears down, with the page slots to release after their bodies.
struct PageColliderOrphans
{
    std::vector<ECS::EntityHandle> Entities;
    /// The built bodies that take over the entities' ground, in entity order: entity i's grounds end at
    /// GroundEnds[i] and start where entity i - 1's end.
    std::vector<ECS::EntityHandle> Grounds;
    std::vector<uint32> GroundEnds;
    std::vector<TerrainService::PagePhysicsHandle> Slots;
};

// A planet page body the sweep keeps, sorted by its page key.
struct PlanetBodyRecord
{
    uint64 Key = 0;
    ECS::EntityHandle Entity;
    Components::TerrainPlanetPageCollider Tag;
};

// The planet page bodies the sweep found: the ones it keeps, and the ones it tears down with their slots.
struct PlanetBodySweep
{
    std::vector<PlanetBodyRecord> Current;
    std::vector<PlanetBodyRecord> Previous; ///< from an older stream, on a window page
    std::vector<PlanetBodyRecord> BuiltCurrent; ///< the current bodies with a built backend body
    PageColliderOrphans Orphans;

    void Clear()
    {
        Current.clear();
        Previous.clear();
        BuiltCurrent.clear();
        Orphans.Entities.clear();
        Orphans.Grounds.clear();
        Orphans.GroundEnds.clear();
        Orphans.Slots.clear();
    }
};

// The planet pass's containers, kept across frames and cleared at each use, so a steady frame
// allocates nothing.
struct PlanetColliderScratch
{
    std::vector<uint64> WindowKeys;
    PlanetBodySweep Sweep;
    std::vector<PageStreaming::PageAddress> Reads; // one body's pages: its reach test and its fill each clear it first
    std::vector<PageStreaming::PageFaceRect> FaceRects;
};

namespace
{

// Adds `entity` and its page slot to the teardown. Its grounds are the ones pushed to orphans.Grounds since
// the last entity was added.
void AddOrphanEntity(PageColliderOrphans& orphans, ECS::EntityHandle entity, TerrainService::PagePhysicsHandle slot)
{
    orphans.Entities.push_back(entity);
    orphans.GroundEnds.push_back(static_cast<uint32>(orphans.Grounds.size()));
    orphans.Slots.push_back(slot);
}

// Fills started in one frame, and fills in flight at once: bounds the page copies a camera jump makes.
constexpr size_t kPlanetFillsStartedPerFrame = 4;
constexpr size_t kPlanetFillsInFlight = 16;

// Identity transform translated to `position`.
Components::Transform MakeTranslation(const Mathematics::WorldPosition& position)
{
    Components::Transform t{}; // defaults to identity
    t.Position = position;
    return t;
}

Components::WorldTransform MakeWorldTranslation(const Mathematics::WorldPosition& position)
{
    Components::WorldTransform t{}; // defaults to identity
    t.Position = position;
    return t;
}

// A chart frame axis rounded once to the 32-bit basis that a body's transform stores.
glm::vec3 BasisColumn(const Mathematics::Vector3F64& axis)
{
    return glm::vec3(static_cast<Mathematics::Vector3>(axis));
}

// Basis whose columns are a planet chart's frame (TangentX, Up, TangentZ). Local X runs along
// TangentX, local Z along TangentZ and local Y (the heightfield's height axis) along Up.
Mathematics::Matrix3x3 ChartBasis(const PlanetChart& chart)
{
    Mathematics::Matrix3x3 basis;
    basis[0] = BasisColumn(chart.TangentX);
    basis[1] = BasisColumn(chart.Up);
    basis[2] = BasisColumn(chart.TangentZ);
    return basis;
}

// A planet level-0 page as one sortable value.
uint64 PlanetPageKey(const PageStreaming::PageAddress& page)
{
    return (static_cast<uint64>(page.Face) << 56u) | (static_cast<uint64>(page.Z) << 28u) | page.X;
}

uint64 PlanetPageKey(const Components::TerrainPlanetPageCollider& tag)
{
    return PlanetPageKey(PageStreaming::PageAddress{static_cast<uint8>(tag.Face), 0, tag.PageX, tag.PageZ});
}

bool ContainsKey(const std::vector<uint64>& sortedKeys, uint64 key)
{
    return std::binary_search(sortedKeys.begin(), sortedKeys.end(), key);
}

// Settles the dynamic bodies over the built footprint of the released heightfield `entity`: each `grounds`
// heightfield moves the bodies over it that its surface buries on top of it.
void SettleBodiesOverReleasedHeightField(const ECS::World& world, Physics::PhysicsWorld& physicsWorld,
                                         ECS::EntityHandle entity, std::span<const ECS::EntityHandle> grounds)
{
    const auto* shape = world.GetComponent<Components::HeightFieldColliderShape>(entity);
    const auto* worldTransform = world.GetComponent<Components::WorldTransform>(entity);
    if (!shape || !worldTransform || shape->builtSampleCount < 2u)
        return;
    const int32 last = static_cast<int32>(shape->builtSampleCount - 1u);
    const Physics::WorldBox box = PhysicsECS::HeightFieldRegionWorldBox(
        *worldTransform, *shape, shape->builtSampleCount, 0,
        0, last, last, shape->builtMinHeight, shape->builtMaxHeight);
    // The grounds' samples come from the provider. They can be newer than the grounds' bodies.
    const PhysicsECS::HeightFieldDataProvider provider = PhysicsECS::GetHeightFieldDataProvider();
    for (const ECS::EntityHandle ground : grounds)
    {
        const auto* groundShape = world.GetComponent<Components::HeightFieldColliderShape>(ground);
        const auto* groundTransform = world.GetComponent<Components::WorldTransform>(ground);
        const PhysicsECS::HeightFieldData groundData =
            groundShape && groundTransform && provider
                ? provider(groundShape->dataHandle, groundShape->dataGeneration, groundShape->lastBuiltVersion)
                : PhysicsECS::HeightFieldData{};
        if (groundData.samples)
            PhysicsECS::SettleBodiesOnHeightField(
                physicsWorld, *groundTransform, *groundShape,
                std::span(groundData.samples, static_cast<size_t>(groundData.sampleCount) * groundData.sampleCount),
                groundData.sampleCount, box);
    }
}

// Frees the entity's backend body now, which wakes the bodies asleep on it, and settles the bodies over it on each
// of `grounds`. The entity stays live until the next flush, so its runtime handles are cleared here: nothing
// reads the freed body before the removal, and the OnRemove<PhysicsBody> hook finds them cleared.
void ReleaseColliderBody(ECS::World& world, ECS::EntityHandle entity, std::span<const ECS::EntityHandle> grounds = {})
{
    auto* physicsWorld = PhysicsECS::PhysicsWorldService::TryGet();
    auto* body = world.GetComponentForWrite<Components::PhysicsBody>(entity);
    if (!physicsWorld || !body || !body->initialized)
        return;
    if (body->body.IsValid())
    {
        physicsWorld->DestroyBody(body->body);
        SettleBodiesOverReleasedHeightField(world, *physicsWorld, entity, grounds);
    }
    PhysicsECS::ReleasePhysicsBody(*body);
}

// Points the collider at the terrain's current data and dimensions and clears its
// build cursors: the version cursors force PhysicsInit's rebuild path, and a zero
// built sample count refuses its in-place update, whose baked scale would be stale.
void ResyncTerrainCollider(ECS::World& world, ECS::EntityHandle entity)
{
    const auto* terrain = world.GetComponent<Components::Terrain>(entity);
    auto* shape = world.GetComponentForWrite<Components::HeightFieldColliderShape>(entity);
    if (!terrain || !shape)
        return;
    shape->dataHandle = terrain->TerrainDataHandle;
    shape->dataGeneration = terrain->TerrainDataGeneration;
    shape->sizeX = terrain->SizeX;
    shape->sizeZ = terrain->SizeZ;
    shape->heightScale = terrain->HeightScale;
    shape->lastBuiltVersion = 0;
    shape->builtSampleCount = 0;
    shape->inPlaceFailedVersion = 0;
    Logger::Log::Info("TerrainPhysicsSystem: terrain {} changed its data or dimensions; rebuilding its collider",
                      entity.ToString());
}

// A static heightfield collider entity placed by `transform` (its center) over `sizeX` x `sizeZ` meters, its samples
// resolved through `dataHandle`. CreateEntity allocates the handle immediately; the AddComponent calls
// are deferred. The engine's per-frame ProcessCommands flush runs at the START of the next frame, before
// any system (Engine.cpp), so PhysicsInit sees the fully-formed collider entity on frame N+1, one frame
// after provisioning. (Tests flush explicitly via world.ProcessCommands().) Engine-created runtime
// state, rebuilt from the terrain on load: RuntimeOnlyEntity keeps it out of every scene file, or a
// save during Play would write a ghost collider entity per body.
ECS::EntityHandle CreateTerrainColliderEntity(ECS::World& world, const Components::Transform& transform,
                                              const Components::WorldTransform& worldTransform, uint32 dataHandle,
                                              uint32 dataGeneration, float32 sizeX, float32 sizeZ, float32 heightScale)
{
    ECS::EntityHandle e = world.CreateEntity();
    world.AddComponent(e, transform);
    world.AddComponent(e, worldTransform);

    Components::PhysicsBody body{};
    body.motionType = Physics::MotionType::Static;
    body.mass = 0.0f;
    body.gravityScale = 0.0f;
    body.allowSleep = true;
    world.AddComponent(e, body);

    Components::PhysicsCollider collider{};
    collider.layer = Physics::Layers::Static;
    world.AddComponent(e, collider);

    Components::HeightFieldColliderShape shape{};
    shape.dataHandle = dataHandle;
    shape.dataGeneration = dataGeneration;
    shape.sizeX = sizeX;
    shape.sizeZ = sizeZ;
    shape.heightScale = heightScale;
    world.AddComponent(e, shape);
    world.AddComponent(e, Components::RuntimeOnlyEntity{});
    return e;
}

// A level-0 page as one sortable value.
uint64 PageKey(uint32 pageX, uint32 pageZ)
{
    return (static_cast<uint64>(pageZ) << 32u) | pageX;
}

// A page collider of its terrain's current stream, by its page key.
struct CurrentPageCollider
{
    uint64 Key = 0;
    ECS::EntityHandle Entity;
    bool Built = false; ///< it has a built body
};

bool CurrentKeyLess(const CurrentPageCollider& a, const CurrentPageCollider& b)
{
    return a.Key < b.Key;
}

bool CurrentKeyEqual(const CurrentPageCollider& a, const CurrentPageCollider& b)
{
    return a.Key == b.Key;
}

bool CurrentKeyBelow(const CurrentPageCollider& collider, uint64 key)
{
    return collider.Key < key;
}

// A paged planar terrain (the first entity of its tiled handle) with its window pages.
struct PagedTerrain
{
    ECS::EntityHandle Entity;
    TiledTerrainHandle Tiled;
    SurfaceHeightQuery Query;
    std::span<const PageStreaming::PageAddress> Window;
    /// The current colliders that keep their page, sorted by key: filled only for a hand-over.
    std::vector<CurrentPageCollider> Current;
};

// A window page of a paged terrain: the terrain's index in the update's paged terrains and the page's key,
// ordered by terrain, then by key.
struct WindowPageKey
{
    std::size_t Terrain = 0;
    uint64 Key = 0;

    auto operator<=>(const WindowPageKey&) const = default;
};

// A page collider whose samples come from an older stream of its terrain (a restart), with its world
// rectangle on X and Z: held until the current colliders under it are built (HandOverPageColliders).
struct PreviousPageCollider
{
    ECS::EntityHandle Entity;
    std::size_t Terrain = 0; ///< its terrain's index in the frame's paged terrains
    TerrainService::PagePhysicsHandle Slot;
    float64 MinX = 0.0;
    float64 MaxX = 0.0;
    float64 MinZ = 0.0;
    float64 MaxZ = 0.0;
};

// Adds the terrain and its window pages unless it is spherical, has no page source yet, or shares the tiled
// handle of one already added (a duplicated entity: the first one's colliders serve it). True when it has pages.
bool AddPagedTerrain(std::vector<PagedTerrain>& terrains, FlatSet<WindowPageKey>& windowPages,
                     TerrainService& service, ECS::EntityHandle entity, const Components::Terrain& terrain,
                     const Components::WorldTransform& transform)
{
    if (terrain.Domain == Components::TerrainDomain::Spherical)
        return false;
    const TiledTerrainHandle tiled{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration};
    for (const PagedTerrain& paged : terrains)
        if (paged.Tiled == tiled)
            return true;
    SurfaceHeightQuery query = service.SurfaceQuery(terrain, transform);
    if (!query.HasPageSource())
        return false;
    const std::size_t index = terrains.size();
    PagedTerrain& paged = terrains.emplace_back(PagedTerrain{entity, tiled, std::move(query), {}, {}});
    paged.Window = service.FinestWindowPages(terrain);
    for (const PageStreaming::PageAddress& page : paged.Window)
        windowPages.Insert(WindowPageKey{index, PageKey(page.X, page.Z)});
    return true;
}

std::size_t FindPagedTerrain(const std::vector<PagedTerrain>& terrains, uint32 index, uint32 generation)
{
    for (std::size_t terrain = 0; terrain < terrains.size(); ++terrain)
        if (terrains[terrain].Tiled.Index == index && terrains[terrain].Tiled.Generation == generation)
            return terrain;
    return terrains.size();
}

bool HasBuiltBody(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* body = world.GetComponent<Components::PhysicsBody>(entity);
    return body && body->body.IsValid();
}

// Records the collider of an older stream of terrain `terrain` for the hand-over, with the world rectangle
// of its heightfield (centered on its transform). False when it has no placed shape.
bool AddPreviousPageCollider(const ECS::World& world, ECS::EntityHandle entity, std::size_t terrain,
                             const Components::TerrainPageCollider& tag, std::vector<PreviousPageCollider>& previous)
{
    const auto* transform = world.GetComponent<Components::WorldTransform>(entity);
    const auto* shape = world.GetComponent<Components::HeightFieldColliderShape>(entity);
    if (!transform || !shape)
        return false;
    const Mathematics::WorldPosition center = transform->GetPosition();
    const float64 halfX = 0.5 * static_cast<float64>(shape->sizeX);
    const float64 halfZ = 0.5 * static_cast<float64>(shape->sizeZ);
    previous.push_back(PreviousPageCollider{entity,
                                            terrain,
                                            {tag.PhysicsHandleIndex, tag.PhysicsHandleGeneration},
                                            center.X - halfX,
                                            center.X + halfX,
                                            center.Z - halfZ,
                                            center.Z + halfZ});
    return true;
}

// A current page collider whose body is not built yet.
struct UnbuiltPageCollider
{
    ECS::EntityHandle Entity;
    std::size_t Terrain = 0; ///< its terrain's index in the update's paged terrains
    PageStreaming::PageAddress Page;
};

// Keeps a collider whose page is still in its terrain's window and whose samples come from the
// stream it reads now: it leaves the window list (not provisioned again) and takes the edits to its
// page as a region of its body. A collider of an older stream of a paged terrain with a built body
// waits for the hand-over; one with no built body gives no ground, so it goes at once. Any other
// collider is an orphan.
void SweepPageCollider(const ECS::World& world, TerrainService& service, const std::vector<PagedTerrain>& terrains,
                       FlatSet<WindowPageKey>& windowPages, std::vector<PreviousPageCollider>& previous,
                       std::vector<UnbuiltPageCollider>& unbuilt, PageColliderOrphans& orphans,
                       ECS::EntityHandle entity,
                       const Components::TerrainPageCollider& tag)
{
    const std::size_t terrain = FindPagedTerrain(terrains, tag.TiledIndex, tag.TiledGeneration);
    const PagedTerrain* paged = terrain < terrains.size() ? &terrains[terrain] : nullptr;
    const WindowPageKey windowPage{terrain, PageKey(tag.PageX, tag.PageZ)};
    const TerrainService::PageColliderData* data =
        service.ResolvePageCollider(tag.PhysicsHandleIndex, tag.PhysicsHandleGeneration);
    const bool current = paged && data && data->ReadAt.Epoch == paged->Query.PageStamp().Epoch;
    if (current && windowPages.Erase(windowPage))
    {
        service.RefreshPagePhysicsHandle(paged->Query, tag.PageX, tag.PageZ,
                                         {tag.PhysicsHandleIndex, tag.PhysicsHandleGeneration});
        if (!HasBuiltBody(world, entity))
            unbuilt.push_back({entity, terrain, PageStreaming::PageAddress{0, 0, tag.PageX, tag.PageZ}});
        return;
    }
    if (paged && data && !current && HasBuiltBody(world, entity) &&
        AddPreviousPageCollider(world, entity, terrain, tag, previous))
        return;
    AddOrphanEntity(orphans, entity, {tag.PhysicsHandleIndex, tag.PhysicsHandleGeneration});
}

// True when level-0 page `page` of `query`, clipped to the footprint, meets `collider` by more than half a
// lattice spacing on both axes: a page that only touches it at an edge does not.
bool PageMeetsCollider(const SurfaceHeightQuery& query, const PageStreaming::PageAddress& page,
                       const PreviousPageCollider& collider)
{
    constexpr float64 kOwned = static_cast<float64>(PageStreaming::kPageOwnedSamples);
    const float64 sizeX = kOwned * query.LatticeSpacingX();
    const float64 sizeZ = kOwned * query.LatticeSpacingZ();
    const float64 originX = query.FootprintOriginX();
    const float64 originZ = query.FootprintOriginZ();
    const float64 minX = originX + static_cast<float64>(page.X) * sizeX;
    const float64 minZ = originZ + static_cast<float64>(page.Z) * sizeZ;
    const float64 maxX = std::min(minX + sizeX, originX + static_cast<float64>(query.FootprintSizeX()));
    const float64 maxZ = std::min(minZ + sizeZ, originZ + static_cast<float64>(query.FootprintSizeZ()));
    const float64 overlapX = std::min(maxX, collider.MaxX) - std::max(minX, collider.MinX);
    const float64 overlapZ = std::min(maxZ, collider.MaxZ) - std::max(minZ, collider.MinZ);
    return overlapX > 0.5 * query.LatticeSpacingX() && overlapZ > 0.5 * query.LatticeSpacingZ();
}

// Adds the collider to its terrain's Current list when its samples come from the stream the terrain reads now.
void AddCurrentPageCollider(const ECS::World& world, const TerrainService& service, std::vector<PagedTerrain>& terrains,
                            ECS::EntityHandle entity, const Components::TerrainPageCollider& tag)
{
    const std::size_t terrain = FindPagedTerrain(terrains, tag.TiledIndex, tag.TiledGeneration);
    const TerrainService::PageColliderData* data =
        service.ResolvePageCollider(tag.PhysicsHandleIndex, tag.PhysicsHandleGeneration);
    if (terrain < terrains.size() && data && data->ReadAt.Epoch == terrains[terrain].Query.PageStamp().Epoch)
        terrains[terrain].Current.push_back(
            CurrentPageCollider{PageKey(tag.PageX, tag.PageZ), entity, HasBuiltBody(world, entity)});
}

// Fills each paged terrain's Current list: per page key, the current collider the sweep kept (the first
// one in the query's order; a second one of the same page is an orphan this frame).
void CollectCurrentPageColliders(ECS::World& world, const TerrainService& service, std::vector<PagedTerrain>& terrains)
{
    world.Query<ECS::Read<Components::TerrainPageCollider>>().IncludeDisabled().Each(
        [&world, &service, &terrains](ECS::EntityHandle entity, const Components::TerrainPageCollider& tag) {
            AddCurrentPageCollider(world, service, terrains, entity, tag);
        });
    for (PagedTerrain& paged : terrains)
    {
        std::stable_sort(paged.Current.begin(), paged.Current.end(), CurrentKeyLess);
        paged.Current.erase(std::unique(paged.Current.begin(), paged.Current.end(), CurrentKeyEqual),
                            paged.Current.end());
    }
}

// The hand-over after a restart (a new source, or new sample counts): a collider of the older stream stays
// while a current window page that it meets has no built collider, so no physics step lacks that ground.
// Then it goes, and the bodies over it settle on the current colliders under it, each over its own page.
// One that meets no current window page goes at once. With no older collider, it does nothing.
void HandOverPageColliders(ECS::World& world, const TerrainService& service, std::vector<PagedTerrain>& terrains,
                           const std::vector<PreviousPageCollider>& previous, PageColliderOrphans& orphans)
{
    if (previous.empty())
        return;
    CollectCurrentPageColliders(world, service, terrains);
    for (const PreviousPageCollider& collider : previous)
    {
        const PagedTerrain& paged = terrains[collider.Terrain];
        const std::size_t firstGround = orphans.Grounds.size();
        bool built = true;
        for (const PageStreaming::PageAddress& page : paged.Window)
        {
            if (!PageMeetsCollider(paged.Query, page, collider))
                continue;
            const uint64 key = PageKey(page.X, page.Z);
            const auto it = std::lower_bound(paged.Current.begin(), paged.Current.end(), key, CurrentKeyBelow);
            built = it != paged.Current.end() && it->Key == key && it->Built;
            if (!built)
                break;
            orphans.Grounds.push_back(it->Entity);
        }
        if (built)
            AddOrphanEntity(orphans, collider.Entity, collider.Slot);
        else
            orphans.Grounds.resize(firstGround);
    }
}

// What the heights of a planar terrain wait for that has no pages yet.
GroundWait WaitForHeights(TerrainService& service, const Components::Terrain& terrain)
{
    GroundWait wait{GroundWaitCause::Heights, /*IsUnderWay=*/!service.IsTiledTerrainBaseReady(terrain)};
    if (wait.IsUnderWay || terrain.BaseSource != Components::TerrainBaseSource::HeightmapAsset)
        return wait;
    wait.IsUnderWay = service.GetHeightPageStores().IsCooking(terrain.TerrainAssetGuid.ToGuid());
    const TiledTerrainData* tiled =
        service.GetTiledTerrainData(TiledTerrainHandle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration});
    wait.HasFailed = tiled != nullptr && tiled->HeightPagesFailed;
    return wait;
}

// Names the footprint of a planar terrain whose heights decode or cook. A terrain that is refused for its size never
// gets ground, so nothing waits for it.
void NameFootprintWithoutHeights(TerrainService& service, ECS::EntityHandle entity,
                                 const Components::Terrain& terrain, const Components::WorldTransform& transform,
                                 TerrainPendingGround& pendingGround)
{
    if (terrain.Domain == Components::TerrainDomain::Spherical || terrain.TerrainDataHandle != 0 ||
        terrain.TerrainDataGeneration != 0)
        return;
    // The first handle has index 0, so the generation counts too.
    const bool hasTiles = terrain.TiledTerrainHandle != 0 || terrain.TiledTerrainGeneration != 0;
    // Asked first: the question for the heights starts their decode.
    if (!hasTiles && IsPlanarTerrainSizeRefused(terrain.SizeX, terrain.SizeZ, terrain.SamplesPerMeter))
        return;
    const GroundWait wait = WaitForHeights(service, terrain);
    // A base that became ready after the extraction of this frame gets its tiles in the next one.
    const bool getsTiles = wait.IsUnderWay || pendingGround.WaitedForHeights(entity);
    if (!hasTiles && !getsTiles)
        return;
    pendingGround.AddFootprint(entity, terrain, transform, wait);
}

// What the collider `entity` waits for. Its body comes in the update that takes the built shape, so a shape with no
// body after that has nothing under way: the physics refused the body.
GroundWait WaitForBody(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* shape = world.GetComponent<Components::HeightFieldColliderShape>(entity);
    if (shape == nullptr)
        return GroundWait{GroundWaitCause::Body};
    return GroundWait{GroundWaitCause::Body, /*IsUnderWay=*/shape->lastBuiltVersion == 0u,
                      /*HasFailed=*/shape->buildFailedVersion != 0u};
}

// Whether the load of a page runs or waits for its turn. A failed load is tried again, but it can fail for ever.
bool IsLoading(const PageStreaming::PageLoadProgress& progress)
{
    return progress.State == PageStreaming::PageLoadState::UnderWay && progress.FailedLoads == 0u;
}

// What a page that has no collider waits for, or none when its source has no such page.
std::optional<GroundWait> WaitForPage(const PageStreaming::PageLoadProgress& progress)
{
    if (progress.State == PageStreaming::PageLoadState::Absent)
        return std::nullopt;
    if (progress.State == PageStreaming::PageLoadState::OnCpu)
        return GroundWait{GroundWaitCause::Body};
    return GroundWait{GroundWaitCause::Page, IsLoading(progress)};
}

// What a body page with no collider waits for: the pages in `reads`, which its heights come from, or its collider,
// which a fill makes. `isFilling`: a fill of the planet runs.
GroundWait WaitForPlanetPage(const TerrainPages& pages, ECS::EntityHandle planet,
                             std::span<const PageStreaming::PageAddress> reads, bool isFilling)
{
    bool hasAllPages = true;
    GroundWait wait{GroundWaitCause::Page};
    for (const PageStreaming::PageAddress& read : reads)
    {
        const PageStreaming::PageLoadProgress progress = pages.LoadProgress(planet, read);
        hasAllPages &= progress.State == PageStreaming::PageLoadState::OnCpu;
        wait.IsUnderWay |= IsLoading(progress);
    }
    return hasAllPages ? GroundWait{GroundWaitCause::Body, isFilling} : wait;
}

// Whether a built collider of an older stream still stands on the page.
bool HasGroundOfOlderStream(const PagedTerrain& paged, std::size_t terrain, const PageStreaming::PageAddress& page,
                            const std::vector<PreviousPageCollider>& previous)
{
    return std::ranges::any_of(
        previous, [&paged, terrain, &page](const PreviousPageCollider& collider)
        { return collider.Terrain == terrain && PageMeetsCollider(paged.Query, page, collider); });
}

// A terrain switched from Planar to Spherical keeps the planar heightfield collider the single-terrain
// branch put on the entity itself; shed it and its body, so a planet carries no stray planar body.
void ShedPlanarCollider(ECS::World& world, ECS::EntityHandle planet)
{
    if (!world.HasComponent<Components::HeightFieldColliderShape>(planet))
        return;
    ReleaseColliderBody(world, planet);
    world.RemoveComponent<Components::HeightFieldColliderShape>(planet);
    world.RemoveComponent<Components::PhysicsBody>(planet);
    world.RemoveComponent<Components::PhysicsCollider>(planet);
}

bool RecordKeyLess(const PlanetBodyRecord& a, const PlanetBodyRecord& b)
{
    return a.Key < b.Key;
}

bool RecordKeyEqual(const PlanetBodyRecord& a, const PlanetBodyRecord& b)
{
    return a.Key == b.Key;
}

bool RecordKeyBelow(const PlanetBodyRecord& record, uint64 key)
{
    return record.Key < key;
}

const PlanetBodyRecord* FindBody(const std::vector<PlanetBodyRecord>& sortedBodies, uint64 key)
{
    const auto it = std::lower_bound(sortedBodies.begin(), sortedBodies.end(), key, RecordKeyBelow);
    return it != sortedBodies.end() && it->Key == key ? &*it : nullptr;
}

// Adds `record`'s body to the teardown. `ground` is the built body that takes over its ground, if any.
void AddOrphan(PageColliderOrphans& orphans, const PlanetBodyRecord& record, ECS::EntityHandle ground = {})
{
    if (ground.IsValid())
        orphans.Grounds.push_back(ground);
    AddOrphanEntity(orphans, record.Entity, {record.Tag.PhysicsHandleIndex, record.Tag.PhysicsHandleGeneration});
}

// Sorts a body into the sweep. A body is an orphan when its planet is not the active planet with a CPU
// view, its slot is stale, or its page left every window. A body from an older stream is held for the
// hand-over (PlanetBodySweep::Previous).
void SweepPlanetBody(ECS::World& world, const TerrainService& service, ECS::EntityHandle planet,
                     const PlanetCpuView* view, const std::vector<uint64>& windowKeys, PlanetBodySweep& sweep,
                     ECS::EntityHandle entity, const Components::TerrainPlanetPageCollider& tag)
{
    const PlanetBodyRecord record{PlanetPageKey(tag), entity, tag};
    const bool owned = view && tag.TerrainEntity == planet;
    const bool slot = service.ResolvePageCollider(tag.PhysicsHandleIndex, tag.PhysicsHandleGeneration) != nullptr;
    if (!owned || !slot || !ContainsKey(windowKeys, record.Key))
    {
        AddOrphan(sweep.Orphans, record);
        return;
    }
    if (tag.Epoch != view->Epoch)
    {
        sweep.Previous.push_back(record);
        return;
    }
    sweep.Current.push_back(record);
    if (HasBuiltBody(world, entity))
        sweep.BuiltCurrent.push_back(record);
}

// The hand-over: an older stream's body goes once the current stream's body for its page is built (no
// frame without ground), and the bodies over it settle on the new surface. A second current body for one
// page goes too.
void HandOverPlanetBodies(PlanetBodySweep& sweep)
{
    std::sort(sweep.BuiltCurrent.begin(), sweep.BuiltCurrent.end(), RecordKeyLess);
    for (const PlanetBodyRecord& record : sweep.Previous)
        if (const PlanetBodyRecord* ground = FindBody(sweep.BuiltCurrent, record.Key))
            AddOrphan(sweep.Orphans, record, ground->Entity);
    std::sort(sweep.Current.begin(), sweep.Current.end(), RecordKeyLess);
    const auto firstDuplicate = std::unique(sweep.Current.begin(), sweep.Current.end(), RecordKeyEqual);
    for (auto it = firstDuplicate; it != sweep.Current.end(); ++it)
        AddOrphan(sweep.Orphans, *it);
    sweep.Current.erase(firstDuplicate, sweep.Current.end());
}

// Frees the orphans' bodies now and releases their slots; the entities are destroyed at the next flush.
void TearDownOrphans(ECS::World& world, TerrainService& service, const PageColliderOrphans& orphans)
{
    uint32 firstGround = 0;
    for (size_t i = 0; i < orphans.Entities.size(); ++i)
    {
        const std::span<const ECS::EntityHandle> grounds(orphans.Grounds.data() + firstGround,
                                                         orphans.GroundEnds[i] - firstGround);
        ReleaseColliderBody(world, orphans.Entities[i], grounds);
        world.DestroyEntity(orphans.Entities[i]);
        firstGround = orphans.GroundEnds[i];
    }
    for (const TerrainService::PagePhysicsHandle& slot : orphans.Slots)
        service.ReleasePagePhysicsHandle(slot.Index, slot.Generation);
}

// Creates the body entity of `fill`'s page on `slot`: a heightfield in the page's chart frame, centered
// on its plane rectangle. The samples are meters along the chart's Up, so the height scale is 1.
ECS::EntityHandle CreatePlanetPageBody(ECS::World& world, const Mathematics::WorldPosition& planetCenter,
                                       const PlanetCpuView& view, const PlanetPageFill& fill,
                                       TerrainService::PagePhysicsHandle slot)
{
    const PageStreaming::PageAddress& page = fill.Page;
    const PlanetChart chart = MakePlanetChartOfPage(view.Layout, view.ReferenceRadius, page.Face, page.X, page.Z);
    const PlanetPageBodyRect rect = PlanetPageBodyRectOf(view.Layout, view.ReferenceRadius, chart, page.X, page.Z);
    const float64 rectX = rect.MinX + 0.5 * rect.SizeX;
    const float64 rectZ = rect.MinZ + 0.5 * rect.SizeZ;
    // The planet center plus R Up plus the rectangle's center on the chart's tangents, in double.
    const Mathematics::WorldPosition center =
        planetCenter + (chart.Up * view.ReferenceRadius + chart.TangentX * rectX + chart.TangentZ * rectZ);
    Components::Transform transform{};
    transform.Basis = ChartBasis(chart);
    transform.Position = center;
    Components::WorldTransform worldTransform{};
    worldTransform.Basis = transform.Basis;
    worldTransform.Position = transform.Position;
    const ECS::EntityHandle entity =
        CreateTerrainColliderEntity(world, transform, worldTransform, slot.Index, slot.Generation,
                                    static_cast<float32>(rect.SizeX), static_cast<float32>(rect.SizeZ), 1.0f);
    Components::TerrainPlanetPageCollider tag{};
    tag.TerrainEntity = fill.Planet;
    tag.Face = page.Face;
    tag.PageX = page.X;
    tag.PageZ = page.Z;
    tag.PhysicsHandleIndex = slot.Index;
    tag.PhysicsHandleGeneration = slot.Generation;
    tag.Epoch = fill.Epoch;
    tag.LayerVersion = fill.LayerVersion;
    world.AddComponent(entity, tag);
    return entity;
}

// Lands a done fill: its samples refill its body, or make a new body for its page. A fill whose planet,
// stream or window moved on since it started, or that found a page missing, is dropped. Returns the new
// body's record; its Entity is invalid when the fill made no body.
PlanetBodyRecord LandPlanetFill(ECS::World& world, TerrainService& service, ECS::EntityHandle planet,
                                const Mathematics::WorldPosition& planetCenter, const PlanetCpuView& view,
                                const std::vector<uint64>& windowKeys, PlanetPageFill& fill)
{
    const uint64 key = PlanetPageKey(fill.Page);
    if (!fill.Filled || fill.Planet != planet || fill.Epoch != view.Epoch || !ContainsKey(windowKeys, key))
        return {};
    if (fill.Body.IsValid())
    {
        auto* tag = world.GetComponentForWrite<Components::TerrainPlanetPageCollider>(fill.Body);
        if (!tag || tag->PhysicsHandleIndex != fill.Slot.Index || tag->PhysicsHandleGeneration != fill.Slot.Generation)
            return {};
        service.RefillPlanetPagePhysicsHandle(fill.Slot, fill.Samples);
        tag->LayerVersion = fill.LayerVersion;
        return {};
    }
    const TerrainService::PagePhysicsHandle slot = service.AcquirePlanetPagePhysicsHandle(std::move(fill.Samples));
    if (slot.Index == 0)
        return {};
    PlanetBodyRecord record{key, {}, {}};
    record.Entity = CreatePlanetPageBody(world, planetCenter, view, fill, slot);
    record.Tag.PhysicsHandleIndex = slot.Index;
    record.Tag.PhysicsHandleGeneration = slot.Generation;
    record.Tag.LayerVersion = fill.LayerVersion;
    return record;
}

// Starts the fill of `page`'s body: copies the pages it reads (with the planet's page layer) and submits
// it on the job pool, or runs it here without a pool. `body` is the body it refills (null: a new body).
// Null when a page it reads is not on the CPU yet.
std::shared_ptr<PlanetPageFill> StartPlanetFill(ECS::World& world, const TerrainPages& pages, ECS::EntityHandle planet,
                                                const PlanetCpuView& view, const PageStreaming::PageAddress& page,
                                                const PlanetBodyRecord* body,
                                                std::vector<PageStreaming::PageAddress>& reads)
{
    reads.clear();
    AppendPlanetPageBodyReads(view.Layout, view.ReferenceRadius, page.Face, page.X, page.Z, reads);
    auto fill = std::make_shared<PlanetPageFill>();
    fill->Input.Pages.resize(reads.size());
    for (size_t i = 0; i < reads.size(); ++i)
    {
        fill->Input.Pages[i].Address = reads[i];
        if (!pages.PlanetPageHeights(planet, reads[i], fill->Input.Pages[i].Heights))
            return nullptr;
    }
    fill->Planet = planet;
    fill->Epoch = view.Epoch;
    fill->Page = page;
    fill->LayerVersion = view.LayerVersion;
    if (body)
    {
        fill->Body = body->Entity;
        fill->Slot = {body->Tag.PhysicsHandleIndex, body->Tag.PhysicsHandleGeneration};
    }
    fill->Input.Layout = view.Layout;
    fill->Input.ReferenceRadius = view.ReferenceRadius;
    fill->Input.Page = page;
    fill->Samples.resize(static_cast<size_t>(kFinestPageGridSamples) * kFinestPageGridSamples);
    if (JobSystem::WorkStealingThreadPool* pool = world.GetJobSystem())
        pool->Submit([fill]() { fill->Run(); });
    else
        fill->Run();
    return fill;
}

// True when `body`, the body of `page`, holds the planet's layer as it is now: at the view's version, or at an
// older one whose change reaches none of the pages its fill reads; that body then takes the view's version.
// The version is the entity's tag, or the record's while the tag of a body that landed this frame is deferred.
bool BodyHoldsCurrentLayer(ECS::World& world, const TerrainPages& pages, ECS::EntityHandle planet,
                           const PlanetCpuView& view, const PageStreaming::PageAddress& page,
                           const PlanetBodyRecord& body, std::vector<PageStreaming::PageAddress>& reads,
                           std::vector<PageStreaming::PageFaceRect>& faceRects)
{
    const auto* held = world.GetComponent<Components::TerrainPlanetPageCollider>(body.Entity);
    const uint64 version = held ? held->LayerVersion : body.Tag.LayerVersion;
    if (version == view.LayerVersion)
        return true;
    reads.clear();
    AppendPlanetPageBodyReads(view.Layout, view.ReferenceRadius, page.Face, page.X, page.Z, reads);
    if (pages.PlanetLayerChangeReaches(planet, version, reads, faceRects))
        return false;
    if (held)
        world.GetComponentForWrite<Components::TerrainPlanetPageCollider>(body.Entity)->LayerVersion = view.LayerVersion;
    return true;
}

} // namespace

// The tiled terrain pass's containers, kept across updates and cleared at each use, so a steady update
// allocates nothing. An entry's query and window are views that are valid only in the update that fills them.
struct PageColliderScratch
{
    std::vector<PagedTerrain> Terrains;
    FlatSet<WindowPageKey> WindowPages;
    std::vector<UnbuiltPageCollider> Unbuilt;
};

TerrainPhysicsSystem::TerrainPhysicsSystem()
    : m_PlanetScratch(std::make_unique<PlanetColliderScratch>())
    , m_PageScratch(std::make_unique<PageColliderScratch>())
    , m_PendingGround(std::make_unique<TerrainPendingGround>())
{
}

TerrainPhysicsSystem::~TerrainPhysicsSystem() = default;

void TerrainPhysicsSystem::ReportLoadingWork(SceneLoadTracker& tracker)
{
    m_PendingGround->ReportLoadingWork(tracker);
}

bool ColliderMatchesTerrain(const Components::HeightFieldColliderShape& shape, const Components::Terrain& terrain)
{
    return shape.dataHandle == terrain.TerrainDataHandle && shape.dataGeneration == terrain.TerrainDataGeneration &&
           shape.sizeX == terrain.SizeX && shape.sizeZ == terrain.SizeZ && shape.heightScale == terrain.HeightScale;
}

void TerrainPhysicsSystem::Update(ECS::World& world, float32 deltaTime)
{
    // Only provision components when the physics world exists (play mode).
    if (!PhysicsECS::PhysicsWorldService::IsInitialized())
        return;

    auto* terrainService = TerrainService::TryGet();
    if (!terrainService)
        return;

    if (m_TrackedWorld != world.GetWorldId() || m_TrackedReset != world.GetLifecycleResetGeneration())
    {
        m_PlanarColliders.clear();
        m_PlanetFills.clear();
        m_TrackedWorld = world.GetWorldId();
        m_TrackedReset = world.GetLifecycleResetGeneration();
    }
    if (!m_PendingGround->ReportsLoadingWork() && EngineCore::GetInstance().IsInitialized())
        ReportLoadingWork(EngineCore::GetInstance().GetSceneLoadTracker());
    m_PendingGround->Begin(world, deltaTime);
    std::vector<ECS::EntityHandle> staleColliders;

    // ---- Single (non-tiled) terrain provisioning ----
    // One HeightFieldColliderShape on the terrain entity itself; PhysicsInitSystem
    // builds the Jolt body via its heightfield gather block, and tears it down when
    // the body's entity is switched off.
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity,
                  const Components::Terrain& terrain,
                  const Components::WorldTransform& /*wt*/)
        {
            // A spherical (planet) terrain gets page bodies (below), not a planar heightfield
            // collider off the SizeX/SizeZ heightfield extraction still builds.
            if (terrain.Domain == Components::TerrainDomain::Spherical)
                return;

            // Tiled terrains are provisioned per page below (extraction clears
            // their single TerrainDataHandle, so this block finds no data).
            if (terrain.TiledTerrainHandle != 0 || terrain.TiledTerrainGeneration != 0)
                return;

            TerrainHandle handle{terrain.TerrainDataHandle, terrain.TerrainDataGeneration};
            auto* data = terrainService->GetTerrainData(handle);
            const bool dataReady = data && !data->Heightfield.IsEmpty() && data->HeightfieldVersion != 0;

            // A structural terrain change gives it a new data handle, and an edit can
            // change its extent or height scale; the collider follows once the new
            // data exists.
            if (const auto* shape = world.GetComponent<Components::HeightFieldColliderShape>(entity))
            {
                if (std::find(m_PlanarColliders.begin(), m_PlanarColliders.end(), entity) == m_PlanarColliders.end())
                    m_PlanarColliders.push_back(entity);
                if (dataReady && !ColliderMatchesTerrain(*shape, terrain))
                    staleColliders.push_back(entity);
                return;
            }
            if (!dataReady)
                return;

            // Add physics components (deferred to avoid archetype mutation during query).
            Components::PhysicsBody body{};
            body.motionType = Physics::MotionType::Static;
            body.mass = 0.0f;
            body.gravityScale = 0.0f;
            body.allowSleep = true;
            world.AddComponent(entity, body);

            Components::PhysicsCollider collider{};
            collider.layer = Physics::Layers::Static;
            world.AddComponent(entity, collider);

            Components::HeightFieldColliderShape shape{};
            shape.dataHandle = terrain.TerrainDataHandle;
            shape.dataGeneration = terrain.TerrainDataGeneration;
            shape.sizeX = terrain.SizeX;
            shape.sizeZ = terrain.SizeZ;
            shape.heightScale = terrain.HeightScale;
            world.AddComponent(entity, shape);
            m_PlanarColliders.push_back(entity);
        });

    for (ECS::EntityHandle entity : staleColliders)
        ResyncTerrainCollider(world, entity);
    RemoveOrphanedPlanarColliders(world);

    // ---- Paged terrain provisioning (design page-streaming D3): one collider entity per window page ----
    UpdatePageColliders(world, *terrainService);

    // ---- Streamed planet page bodies ----
    UpdatePlanetColliders(world, *terrainService);

    m_PendingGround->Publish(world);
}

void TerrainPhysicsSystem::UpdatePageColliders(ECS::World& world, TerrainService& service)
{
    std::vector<PagedTerrain>& terrains = m_PageScratch->Terrains;
    FlatSet<WindowPageKey>& windowPages = m_PageScratch->WindowPages;
    terrains.clear();
    windowPages.Clear();
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>().Each(
        [&](ECS::EntityHandle entity, const Components::Terrain& terrain, const Components::WorldTransform& transform) {
            if (!AddPagedTerrain(terrains, windowPages, service, entity, terrain, transform))
                NameFootprintWithoutHeights(service, entity, terrain, transform, *m_PendingGround);
        });

    // Every page collider this system owns, whatever its enable state: one switched off still claims
    // its page. A collider whose page left every window of its terrain or whose terrain is no longer
    // paged is torn down and its page slot released here (its OnRemove hook then finds the slot gone).
    // One whose samples were read from a stream since restarted (a new source) is torn down at its
    // hand-over.
    PageColliderOrphans orphans;
    std::vector<PreviousPageCollider> previous;
    std::vector<UnbuiltPageCollider>& unbuilt = m_PageScratch->Unbuilt;
    unbuilt.clear();
    world.Query<ECS::Read<Components::TerrainPageCollider>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle entity, const Components::TerrainPageCollider& tag) {
            SweepPageCollider(world, service, terrains, windowPages, previous, unbuilt, orphans, entity, tag);
        });
    HandOverPageColliders(world, service, terrains, previous, orphans);
    // The body is freed now, in the window PhysicsInit mutates bodies in and before the step; the
    // entity's destruction is deferred to the next flush (ReleaseColliderBody).
    TearDownOrphans(world, service, orphans);

    for (const UnbuiltPageCollider& collider : unbuilt)
    {
        const PagedTerrain& paged = terrains[collider.Terrain];
        // A collider that is switched off gets no body.
        if (ECS::Entity(&world, collider.Entity).IsEnabledInHierarchy() &&
            !HasGroundOfOlderStream(paged, collider.Terrain, collider.Page, previous))
            m_PendingGround->AddPage(paged.Entity, paged.Query, collider.Page,
                                     WaitForBody(world, collider.Entity));
    }

    // A window page without a collider gets one once it is on the CPU at level 0; the residency's
    // window fetch brings it (design D3), so a page still on its way is provisioned a later frame.
    // Its body is built on the job pool (PhysicsInitSystem) from the samples read here.
    constexpr float32 kOwned = static_cast<float32>(PageStreaming::kPageOwnedSamples);
    for (std::size_t terrain = 0; terrain < terrains.size(); ++terrain)
        for (const PageStreaming::PageAddress& page : terrains[terrain].Window)
        {
            const PagedTerrain& paged = terrains[terrain];
            if (!windowPages.Contains(WindowPageKey{terrain, PageKey(page.X, page.Z)}))
                continue;
            const std::optional<GroundWait> wait = WaitForPage(service.FinestPageLoadProgress(paged.Tiled, page));
            if (wait && !HasGroundOfOlderStream(paged, terrain, page, previous))
                m_PendingGround->AddPage(paged.Entity, paged.Query, page, *wait);
            const TerrainService::PagePhysicsHandle handle = service.AcquirePagePhysicsHandle(paged.Query, page.X, page.Z);
            if (handle.Index == 0)
                continue;
            const SurfaceHeightQuery& query = paged.Query;
            const float32 sizeX = kOwned * query.LatticeSpacingX();
            const float32 sizeZ = kOwned * query.LatticeSpacingZ();
            const Mathematics::WorldPosition center{
                query.FootprintOriginX() + (static_cast<float64>(page.X) + 0.5) * sizeX, query.OriginY(),
                query.FootprintOriginZ() + (static_cast<float64>(page.Z) + 0.5) * sizeZ};
            const ECS::EntityHandle entity =
                CreateTerrainColliderEntity(world, MakeTranslation(center), MakeWorldTranslation(center), handle.Index,
                                            handle.Generation, sizeX, sizeZ, query.HeightScale());
            Components::TerrainPageCollider tag{};
            tag.TiledIndex = paged.Tiled.Index;
            tag.TiledGeneration = paged.Tiled.Generation;
            tag.PageX = page.X;
            tag.PageZ = page.Z;
            tag.PhysicsHandleIndex = handle.Index;
            tag.PhysicsHandleGeneration = handle.Generation;
            world.AddComponent(entity, tag);
        }
}

void TerrainPhysicsSystem::RemoveOrphanedPlanarColliders(ECS::World& world)
{
    std::erase_if(m_PlanarColliders, [&](ECS::EntityHandle entity)
    {
        if (!world.IsValid(entity))
            return true;
        const auto* terrain = world.GetComponent<Components::Terrain>(entity);
        const bool planarData = terrain && terrain->Domain == Components::TerrainDomain::Planar &&
                                terrain->TiledTerrainHandle == 0 && terrain->TiledTerrainGeneration == 0 &&
                                (terrain->TerrainDataHandle != 0 || terrain->TerrainDataGeneration != 0);
        if (planarData)
            return false; // Still tracked while its provisioned components are in flight.
        if (!world.HasComponent<Components::HeightFieldColliderShape>(entity))
            return true;
        ReleaseColliderBody(world, entity);
        world.RemoveComponent<Components::HeightFieldColliderShape>(entity);
        world.RemoveComponent<Components::PhysicsCollider>(entity);
        world.RemoveComponent<Components::PhysicsBody>(entity);
        Logger::Log::Info("TerrainPhysicsSystem: entity {} no longer has planar terrain data; removed its collider",
                          entity.ToString());
        return true;
    });
}

void TerrainPhysicsSystem::UpdatePlanetColliders(ECS::World& world, TerrainService& service)
{
    GE_CPU_PROFILE_SCOPE("Terrain.PlanetColliders");
    const ActivePlanet active = FindActivePlanet(world);
    // Only the active planet gets page bodies, and none while it has no place in the world.
    const ECS::EntityHandle planet =
        world.HasComponent<Components::WorldTransform>(active.Entity) ? active.Entity : ECS::EntityHandle{};
    if (active.Count > 1 && !m_WarnedDuplicatePlanetClaim)
    {
        Logger::Log::Warning("TerrainPhysicsSystem: multiple spherical terrains; only the one that draws first "
                             "gets planet colliders");
        m_WarnedDuplicatePlanetClaim = true;
    }
    if (planet.IsValid())
        ShedPlanarCollider(world, planet);

    // The planet's CPU windows as its stream left them. With none, every planet page body is an orphan.
    const TerrainPages* pages = service.FindTerrainPages();
    PlanetCpuView view;
    const bool hasView = planet.IsValid() && pages && pages->FindPlanetCpuView(planet, view);
    std::vector<uint64>& windowKeys = m_PlanetScratch->WindowKeys;
    windowKeys.clear();
    if (hasView)
    {
        for (const PageStreaming::PageAddress& page : view.BodyPages)
            windowKeys.push_back(PlanetPageKey(page));
        std::sort(windowKeys.begin(), windowKeys.end());
    }

    // Every planet page body, whatever its enable state: one switched off still claims its page.
    PlanetBodySweep& sweep = m_PlanetScratch->Sweep;
    sweep.Clear();
    const PlanetCpuView* viewOrNull = hasView ? &view : nullptr;
    world.Query<ECS::Read<Components::TerrainPlanetPageCollider>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle entity, const Components::TerrainPlanetPageCollider& tag) {
            SweepPlanetBody(world, service, planet, viewOrNull, windowKeys, sweep, entity, tag);
        });
    HandOverPlanetBodies(sweep);
    TearDownOrphans(world, service, sweep.Orphans);
    if (!hasView)
    {
        m_PlanetFills.clear();
        return;
    }

    // Done fills land on the main thread: a refill writes its body's slot, a new fill makes a body.
    const Mathematics::WorldPosition planetCenter = world.GetComponent<Components::WorldTransform>(planet)->GetPosition();
    size_t kept = 0;
    for (std::shared_ptr<PlanetPageFill>& fill : m_PlanetFills)
    {
        if (!fill->Done.load(std::memory_order_acquire))
        {
            m_PlanetFills[kept++] = std::move(fill);
            continue;
        }
        const PlanetBodyRecord landed = LandPlanetFill(world, service, planet, planetCenter, view, windowKeys, *fill);
        if (landed.Entity.IsValid())
            sweep.Current.push_back(landed);
    }
    m_PlanetFills.resize(kept);
    std::sort(sweep.Current.begin(), sweep.Current.end(), RecordKeyLess);

    // A window page with no body on the current stream gets a fill, and so does a body whose pages a layer
    // change since its version reaches. Window order puts the pages under the cameras first.
    std::vector<PageStreaming::PageAddress>& reads = m_PlanetScratch->Reads;
    size_t started = 0;
    for (const PageStreaming::PageAddress& page : view.BodyPages)
    {
        const uint64 key = PlanetPageKey(page);
        if (std::any_of(m_PlanetFills.begin(), m_PlanetFills.end(),
                        [key](const std::shared_ptr<PlanetPageFill>& fill) { return PlanetPageKey(fill->Page) == key; }))
            continue;
        const PlanetBodyRecord* body = FindBody(sweep.Current, key);
        if (body && BodyHoldsCurrentLayer(world, *pages, planet, view, page, *body, reads, m_PlanetScratch->FaceRects))
            continue;
        if (started == kPlanetFillsStartedPerFrame || m_PlanetFills.size() == kPlanetFillsInFlight)
            continue;
        std::shared_ptr<PlanetPageFill> fill = StartPlanetFill(world, *pages, planet, view, page, body, reads);
        if (!fill)
            continue;
        m_PlanetFills.push_back(std::move(fill));
        ++started;
    }
    NamePendingPlanetPages(world, *pages, planet, view);
}

void TerrainPhysicsSystem::NamePendingPlanetPages(ECS::World& world, const TerrainPages& pages,
                                                  ECS::EntityHandle planet, const PlanetCpuView& view)
{
    const PlanetBodySweep& sweep = m_PlanetScratch->Sweep;
    std::vector<PageStreaming::PageAddress>& reads = m_PlanetScratch->Reads;
    for (const PageStreaming::PageAddress& page : view.BodyPages)
    {
        const uint64 key = PlanetPageKey(page);
        if (FindBody(sweep.BuiltCurrent, key) != nullptr ||
            std::ranges::any_of(sweep.Previous, [&world, key](const PlanetBodyRecord& record)
                                { return record.Key == key && HasBuiltBody(world, record.Entity); }))
            continue;
        GroundWait wait{GroundWaitCause::Body};
        if (const PlanetBodyRecord* body = FindBody(sweep.Current, key))
        {
            if (!ECS::Entity(&world, body->Entity).IsEnabledInHierarchy())
                continue;
            wait = WaitForBody(world, body->Entity);
        }
        else
        {
            reads.clear();
            AppendPlanetPageBodyReads(view.Layout, view.ReferenceRadius, page.Face, page.X, page.Z, reads);
            wait = WaitForPlanetPage(pages, planet, reads, /*isFilling=*/!m_PlanetFills.empty());
        }
        m_PendingGround->AddPlanetPage(planet, view, pages.PlanetSurfaceQuery(planet), page, wait);
    }
}

} // namespace GameEngine::TerrainECS
