#include "PhysicsECS/Systems/PhysicsInitSystem.h"

#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"

#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/CapsuleColliderShape.h"
#include "PhysicsECS/Components/PhysicsColliderOwner.h"
#include "PhysicsECS/Components/PlaneColliderShape.h"
#include "PhysicsECS/Components/SphereColliderShape.h"
#include "PhysicsECS/Components/HeightFieldColliderShape.h"
#include "PhysicsECS/Components/KinematicBody.h"
#include "PhysicsECS/Components/MeshColliderShape.h"
#include "PhysicsECS/HeightFieldDataProvider.h"
#include "ProceduralMeshCollidersInternal.h"

#include "Components/Transform.h"
#include "ECS/ChangeFilter.h"
#include "ECS/ECSTemplates.h"
#include "Physics/PhysicsShapes.h"

#include "JobSystem/CoalescedJobs.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace GameEngine::PhysicsECS
{
namespace
{
static GameEngine::Components::Transform TransformFromWorld(const GameEngine::Components::WorldTransform& wt)
{
    GameEngine::Components::Transform t;
    t.Position = wt.Position;
    t.Basis = wt.Basis;
    return t;
}

// A dirty region at most this fraction of the total sample grid takes the
// cheap in-place update (tier 1); anything larger pays the full rebuild.
constexpr float64 kInPlaceRegionMaxFraction = 0.25;

// True while the body owns a backend body or shape. Not the same as initialized:
// an edit that asks for a rebuild clears initialized and leaves the old body
// alive until the rebuild destroys it, so a body switched off in that window
// still has something to give back.
bool HoldsBackendObjects(const GameEngine::Components::PhysicsBody& body)
{
    return body.body.IsValid() || body.shape.IsValid() || body.childShapeCount > 0;
}

// True when the body has a live backend body and shape: the build pass leaves it alone
// unless a heightfield rebuild asks for it.
bool IsBodyBuilt(const Physics::PhysicsWorld& pw, const GameEngine::Components::PhysicsBody& body)
{
    return body.initialized && pw.IsBodyValid(body.body) && pw.IsShapeValid(body.shape);
}

struct BuiltCollider
{
    ECS::EntityHandle Owner{};              // body entity
    GameEngine::Components::Transform Local; // local-to-body
    GameEngine::Components::PhysicsCollider Collider{};
    Physics::ShapeDefinition ShapeDef{};
};

// Colliders of the bodies to build, by body entity, each list in gather order.
using CollidersByBody = FlatMap<ECS::EntityHandle, std::vector<BuiltCollider>>;

// The body a collider belongs to: its owner's body, or the collider entity itself.
ECS::EntityHandle ResolveBodyEntity(ECS::EntityHandle colliderEntity,
                                    const GameEngine::Components::PhysicsColliderOwner* owner)
{
    ECS::EntityHandle bodyEntity = owner ? owner->body : ECS::EntityHandle{};
    if (!bodyEntity.IsValid())
        bodyEntity = colliderEntity;
    return bodyEntity;
}

using ColliderOwnerQuery = ECS::Query<ECS::Read<GameEngine::Components::PhysicsColliderOwner>>;

BuiltCollider MakeBuiltCollider(ECS::EntityHandle colliderEntity,
                                const GameEngine::Components::PhysicsColliderOwner* owner,
                                const GameEngine::Components::Transform& local,
                                const GameEngine::Components::PhysicsCollider& collider,
                                Physics::ShapeDefinition shapeDef)
{
    BuiltCollider bc{};
    bc.Owner = ResolveBodyEntity(colliderEntity, owner);
    bc.Local = local;
    bc.Collider = collider;
    bc.ShapeDef = std::move(shapeDef);
    return bc;
}

// Gathers one simple-shape collider.
void AddCollider(std::vector<BuiltCollider>& gathered, ECS::EntityHandle colliderEntity,
                 const GameEngine::Components::PhysicsColliderOwner* owner,
                 const GameEngine::Components::Transform& local,
                 const GameEngine::Components::PhysicsCollider& collider, Physics::ShapeDefinition shapeDef)
{
    gathered.push_back(MakeBuiltCollider(colliderEntity, owner, local, collider, std::move(shapeDef)));
}

bool OwnerLess(const BuiltCollider& a, const BuiltCollider& b)
{
    return a.Owner < b.Owner;
}

// Moves the gathered colliders into their bodies' lists. The stable sort keeps each list in gather order,
// and the map fills in key order, so the whole fill costs one sort.
void GroupCollidersByBody(std::vector<BuiltCollider>& gathered, CollidersByBody& byBody)
{
    std::stable_sort(gathered.begin(), gathered.end(), OwnerLess);
    for (BuiltCollider& bc : gathered)
        byBody.GetOrInsert(bc.Owner).push_back(std::move(bc));
    gathered.clear();
}

// Gathers a triangle mesh collider when its body is not built or its data handle changed. Returns
// true when a changed handle must rebuild the body. A mesh needs a Static body: other motion types
// log one warning per handle and get no collider.
bool GatherMeshCollider(const Physics::PhysicsWorld& pw, ECS::EntityHandle entity,
                        const GameEngine::Components::Transform& local,
                        const GameEngine::Components::PhysicsCollider& collider,
                        GameEngine::Components::MeshColliderShape& shape,
                        const GameEngine::Components::PhysicsBody& body, std::vector<BuiltCollider>& meshColliders)
{
    const bool changed = shape.Mesh != shape.BuiltMesh;
    if (!changed && IsBodyBuilt(pw, body))
        return false;
    if (body.motionType != Physics::MotionType::Static)
    {
        if (changed)
            Logger::Log::Warning("[PhysicsECS] Mesh collider entity {} needs a Static physics body", entity.ToString());
        shape.BuiltMesh = shape.Mesh;
        return false;
    }
    const std::shared_ptr<const Physics::MeshShapeDef> mesh = ProceduralMeshColliders::Read(shape.Mesh);
    if (!mesh)
        return false;
    meshColliders.push_back(MakeBuiltCollider(entity, nullptr, local, collider, *mesh));
    shape.BuiltMesh = shape.Mesh;
    return changed;
}

// A heightfield collider rebuilt this update, the world box over its old and new surfaces, and the raw
// samples its new body is built from: the bodies over it settle on those, not on newer provider data.
struct RebuildWake
{
    ECS::EntityHandle Collider{};
    Physics::WorldBox Box{};
    std::vector<float32> Samples;
    uint32 SampleCount = 0;
};

// Identity of the heightfield source a build reads (everything except data version).
struct HeightFieldBuildSource
{
    uint32 DataHandle = 0;
    uint32 DataGeneration = 0;
    uint32 SampleCount = 0;
    float32 SizeX = 0.0f;
    float32 SizeZ = 0.0f;
    float32 HeightScale = 0.0f;

    bool operator==(const HeightFieldBuildSource&) const = default;
};

HeightFieldBuildSource MakeHeightFieldBuildSource(const GameEngine::Components::HeightFieldColliderShape& shape,
                                                  uint32 sampleCount)
{
    return {shape.dataHandle, shape.dataGeneration, sampleCount, shape.sizeX, shape.sizeZ, shape.heightScale};
}

// Finished heightfield build result: source identity, version, prepared shape, height bounds,
// and the sample copy the shape was built from.
struct BuiltHeightField
{
    HeightFieldBuildSource Source{};
    uint64 Version = 0;
    std::shared_ptr<const Physics::PreparedHeightFieldShape> Shape;
    float32 MinHeight = 0.0f;
    float32 MaxHeight = 0.0f;
    std::vector<float32> Samples;
};

using HeightFieldBuildJobs = JobSystem::CoalescedJobs<ECS::EntityHandle, BuiltHeightField>;

// Tracks a collider with an in-flight build so unvisited or re-targeted colliders abort their jobs.
struct ActiveHeightFieldBuild
{
    HeightFieldBuildSource Source{};
    bool Visited = false;
};

// The shape a heightfield collider's provider samples make: centered on the body, NxN samples over
// the collider's extent, a flat grid encoding the provider's height band.
Physics::HeightFieldShapeDef MakeHeightFieldShapeDef(const HeightFieldData& data,
                                                     const GameEngine::Components::HeightFieldColliderShape& shape)
{
    const uint32 sampleCount = data.sampleCount;
    Physics::HeightFieldShapeDef def;
    def.Samples.assign(data.samples, data.samples + static_cast<size_t>(sampleCount) * sampleCount);
    def.SampleCount = sampleCount;
    def.Offset = Physics::Vector3(-shape.sizeX * 0.5f, 0.0f, -shape.sizeZ * 0.5f);
    def.Scale = Physics::Vector3(shape.sizeX / static_cast<float32>(sampleCount - 1), shape.heightScale,
                                 shape.sizeZ / static_cast<float32>(sampleCount - 1));
    def.HeightBandMin = data.heightBandMin;
    def.HeightBandMax = data.heightBandMax;
    return def;
}

// Builds a heightfield shape and its sample bounds from an owned copy of the samples.
BuiltHeightField BuildHeightFieldShape(Physics::HeightFieldShapeDef def, HeightFieldBuildSource source,
                                       uint64 version, Physics::HeightFieldShapeBuilder builder,
                                       const std::atomic<bool>* abort = nullptr)
{
    BuiltHeightField built;
    built.Source = source;
    built.Version = version;
    float32 minHeight = std::numeric_limits<float32>::max();
    float32 maxHeight = std::numeric_limits<float32>::lowest();
    for (const float32 sample : def.Samples)
    {
        if (sample == Physics::kHeightFieldNoCollision)
            continue;
        minHeight = std::min(minHeight, sample);
        maxHeight = std::max(maxHeight, sample);
    }
    if (abort && abort->load(std::memory_order_relaxed))
        return built;
    built.Shape = builder(def);
    built.MinHeight = minHeight;
    built.MaxHeight = maxHeight;
    built.Samples = std::move(def.Samples);
    return built;
}

// Creates the worker job that builds one heightfield shape from an owned sample copy.
HeightFieldBuildJobs::Job MakeHeightFieldBuildJob(Physics::HeightFieldShapeDef shapeDef,
                                                  HeightFieldBuildSource source,
                                                  uint64 version,
                                                  Physics::HeightFieldShapeBuilder builder)
{
    return [shapeDef = std::move(shapeDef), source, version, builder](const std::atomic<bool>& abort) mutable {
        return BuildHeightFieldShape(std::move(shapeDef), source, version, builder, &abort);
    };
}

// Tier 1: updates a small dirty region of a built heightfield body in place and wakes bodies over it.
bool TryUpdateHeightFieldInPlace(Physics::PhysicsWorld& physicsWorld,
                                 const GameEngine::Components::WorldTransform& worldTransform,
                                 GameEngine::Components::HeightFieldColliderShape& shape,
                                 const GameEngine::Components::PhysicsBody& body,
                                 const HeightFieldData& heightFieldData)
{
    const uint32 sampleCount = heightFieldData.sampleCount;
    if (!heightFieldData.hasRegion || shape.builtSampleCount != sampleCount ||
        shape.inPlaceFailedVersion == heightFieldData.version)
        return false;

    const uint64 regionArea = static_cast<uint64>(heightFieldData.regionMaxX - heightFieldData.regionMinX) *
                              static_cast<uint64>(heightFieldData.regionMaxZ - heightFieldData.regionMinZ);
    const uint64 totalArea = static_cast<uint64>(sampleCount) * sampleCount;
    const bool inPlaceEligible = regionArea > 0 &&
        static_cast<float64>(regionArea) <= kInPlaceRegionMaxFraction * static_cast<float64>(totalArea);
    const bool inPlaceApplied = inPlaceEligible &&
        physicsWorld.UpdateHeightFieldRegion(body.body, body.shape,
                                             heightFieldData.samples, sampleCount,
                                             static_cast<uint32>(heightFieldData.regionMinX),
                                             static_cast<uint32>(heightFieldData.regionMinZ),
                                             static_cast<uint32>(heightFieldData.regionMaxX - heightFieldData.regionMinX),
                                             static_cast<uint32>(heightFieldData.regionMaxZ - heightFieldData.regionMinZ));
    if (inPlaceEligible && !inPlaceApplied)
        shape.inPlaceFailedVersion = heightFieldData.version;
    if (!inPlaceApplied)
        return false;

    shape.lastBuiltVersion = heightFieldData.version;

    // Span the built envelope and new samples so sleepers resting on lowered ground still wake.
    float32 regionMin = std::numeric_limits<float32>::max();
    float32 regionMax = std::numeric_limits<float32>::lowest();
    for (int32 sampleZ = heightFieldData.regionMinZ; sampleZ < heightFieldData.regionMaxZ; ++sampleZ)
        for (int32 sampleX = heightFieldData.regionMinX; sampleX < heightFieldData.regionMaxX; ++sampleX)
        {
            const float32 sample = heightFieldData.samples[static_cast<size_t>(sampleZ) * sampleCount + sampleX];
            if (sample == Physics::kHeightFieldNoCollision)
                continue;
            regionMin = std::min(regionMin, sample);
            regionMax = std::max(regionMax, sample);
        }
    const float32 wakeMin = std::min(regionMin, shape.builtMinHeight);
    const float32 wakeMax = std::max(regionMax, shape.builtMaxHeight);
    shape.builtMinHeight = wakeMin;
    shape.builtMaxHeight = wakeMax;

    physicsWorld.ActivateBodiesInAABB(HeightFieldRegionWorldBox(
        worldTransform, shape, sampleCount,
        heightFieldData.regionMinX, heightFieldData.regionMinZ,
        heightFieldData.regionMaxX, heightFieldData.regionMaxZ,
        wakeMin, wakeMax));
    return true;
}

// Consumes a landed heightfield build, queueing its collider and (for a rebuild) its body wake.
void ApplyLandedHeightField(ECS::EntityHandle entity,
                            const GameEngine::Components::PhysicsColliderOwner* owner,
                            const GameEngine::Components::Transform& local,
                            const GameEngine::Components::WorldTransform& worldTransform,
                            const GameEngine::Components::PhysicsCollider& collider,
                            GameEngine::Components::HeightFieldColliderShape& shape,
                            bool bodyBuilt,
                            BuiltHeightField&& landed,
                            std::vector<BuiltCollider>& heightFieldColliders,
                            FlatSet<ECS::EntityHandle>& rebuildBodies,
                            std::vector<RebuildWake>& rebuildWakes)
{
    const uint32 sampleCount = landed.Source.SampleCount;
    heightFieldColliders.push_back(MakeBuiltCollider(
        entity, owner, local, collider, Physics::PreparedHeightFieldShapeDef{std::move(landed.Shape)}));
    shape.lastBuiltVersion = landed.Version;
    shape.builtSampleCount = sampleCount;
    shape.inPlaceFailedVersion = 0;

    // The build pass leaves a valid body alone, so a replaced body is torn down and recreated here.
    if (bodyBuilt)
    {
        rebuildBodies.Insert(ResolveBodyEntity(entity, owner));
        rebuildWakes.push_back({entity,
                                HeightFieldRegionWorldBox(
                                    worldTransform, shape, sampleCount, 0, 0,
                                    static_cast<int32>(sampleCount - 1),
                                    static_cast<int32>(sampleCount - 1),
                                    std::min(landed.MinHeight, shape.builtMinHeight),
                                    std::max(landed.MaxHeight, shape.builtMaxHeight)),
                                std::move(landed.Samples),
                                sampleCount});
    }

    shape.builtMinHeight = landed.MinHeight;
    shape.builtMaxHeight = landed.MaxHeight;
}

// A body built this update and whether its backend body is kinematic.
struct BuiltBody
{
    ECS::EntityHandle entity{};
    bool kinematic = false;
};

// The KinematicBody tag follows the motion type of the backend body that was just built. The change is
// deferred, because other systems may run in the same wave; the world applies it at its next
// ProcessCommands.
void MarkKinematicBodies(ECS::World& world, const std::vector<BuiltBody>& builtBodies)
{
    for (const BuiltBody& built : builtBodies)
    {
        const bool tagged = world.HasComponent<GameEngine::Components::KinematicBody>(built.entity);
        if (built.kinematic && !tagged)
            world.AddComponent(built.entity, GameEngine::Components::KinematicBody{});
        else if (!built.kinematic && tagged)
            world.RemoveComponent<GameEngine::Components::KinematicBody>(built.entity);
    }
}

// Builds or rebuilds the backend shape and body for one entity from its gathered colliders.
void BuildBodyFromColliders(Physics::PhysicsWorld& physicsWorld,
                            const CollidersByBody& collidersByBody,
                            const FlatSet<ECS::EntityHandle>& rebuildBodies,
                            ECS::EntityHandle entity,
                            const GameEngine::Components::WorldTransform& worldTransform,
                            GameEngine::Components::PhysicsBody& body,
                            std::vector<BuiltBody>& builtBodies)
{
    const std::vector<BuiltCollider>* colliders = collidersByBody.Find(entity);
    if (!colliders || colliders->empty())
        return;

    // A forced rebuild uses only colliders gathered this update, skipping unchanged heightfield
    // and mesh colliders. Terrain provisioning gives each body one heightfield collider; a second,
    // unchanged one drops from the rebuilt body.
    const bool haveValidBody = body.initialized && physicsWorld.IsBodyValid(body.body);
    const bool haveValidShape = body.initialized && physicsWorld.IsShapeValid(body.shape);
    const bool forceRebuild = !rebuildBodies.Empty() && rebuildBodies.Contains(entity);
    if (haveValidBody && haveValidShape && !forceRebuild)
        return;

    // Destroy old body and shapes.
    if (body.body.IsValid())
    {
        physicsWorld.DestroyBody(body.body);
        body.body = {};
    }
    if (body.shape.IsValid())
    {
        physicsWorld.DestroyShape(body.shape);
        body.shape = {};
    }
    for (uint16 childIndex = 0; childIndex < body.childShapeCount; ++childIndex)
    {
        if (body.childShapes[childIndex].IsValid())
            physicsWorld.DestroyShape(body.childShapes[childIndex]);
        body.childShapes[childIndex] = {};
    }
    body.childShapeCount = 0;

    // Extract body pose and scale from world transform.
    const GameEngine::Components::Transform bodyTransform = TransformFromWorld(worldTransform);
    const auto bodyRotation = bodyTransform.GetRotation();
    const auto transformScale = bodyTransform.GetScale();
    const Physics::Vector3 bodyScale{transformScale.x, transformScale.y, transformScale.z};

    // Reduce collider state to body-level settings because the physics backend applies them per body.
    Physics::CollisionLayer effectiveLayer = (*colliders)[0].Collider.layer;
    Physics::CollisionGroup effectiveGroup = (*colliders)[0].Collider.collisionGroup;

    bool anyTrigger = false;
    bool anySolid = false;
    float32 effectiveFriction = body.material.friction;
    float32 effectiveRestitution = body.material.restitution;

    for (const BuiltCollider& builtCollider : *colliders)
    {
        if (builtCollider.Collider.layer != effectiveLayer)
        {
            Logger::Log::Warning(
                "[PhysicsECS] Body entity {} has colliders with mismatched layers ({} vs {}); using first",
                entity.ToString(),
                static_cast<int>(effectiveLayer),
                static_cast<int>(builtCollider.Collider.layer));
        }
        if (builtCollider.Collider.collisionGroup.groupId != effectiveGroup.groupId ||
            builtCollider.Collider.collisionGroup.subGroupId != effectiveGroup.subGroupId)
        {
            Logger::Log::Warning(
                "[PhysicsECS] Body entity {} has colliders with mismatched collision groups; using first",
                entity.ToString());
        }

        anyTrigger = anyTrigger || builtCollider.Collider.isTrigger;
        anySolid = anySolid || !builtCollider.Collider.isTrigger;

        const Physics::PhysicsMaterial material =
            builtCollider.Collider.overrideMaterial ? builtCollider.Collider.material : body.material;
        effectiveFriction = std::max(effectiveFriction, material.friction);
        effectiveRestitution = std::max(effectiveRestitution, material.restitution);
    }

    const bool sensor = anyTrigger && !anySolid;
    if (anyTrigger && anySolid)
    {
        Logger::Log::Warning(
            "[PhysicsECS] Body entity {} mixes trigger and solid colliders; treating body as solid (Jolt is body-level for sensors).",
            entity.ToString());
    }

    Physics::ShapeHandle rootShape{};

    if (colliders->size() == 1)
    {
        // Single collider: bake body scale into the shape directly.
        rootShape = physicsWorld.CreateShape((*colliders)[0].ShapeDef, bodyScale);
    }
    else
    {
        // Multiple colliders: build a compound shape.
        Physics::CompoundShapeDef compoundShape{};
        compoundShape.children.reserve(colliders->size());

        for (const BuiltCollider& builtCollider : *colliders)
        {
            if (body.childShapeCount >= GameEngine::Components::PhysicsBody::kMaxChildShapes)
                break;

            // Child local TRS relative to the body.
            const auto childPosition = builtCollider.Local.GetPosition() - GameEngine::Mathematics::WorldPosition{};
            const auto childRotation = builtCollider.Local.GetRotation();
            const auto childScale = builtCollider.Local.GetScale();

            // Parent (body) scale affects child translation in the transform hierarchy.
            const Physics::Vector3 childOffset(childPosition.x * transformScale.x,
                                               childPosition.y * transformScale.y,
                                               childPosition.z * transformScale.z);

            // Bake both body scale and child local scale into the child shape.
            const Physics::Vector3 childBakedScale(bodyScale.x * childScale.x,
                                                   bodyScale.y * childScale.y,
                                                   bodyScale.z * childScale.z);

            const Physics::ShapeHandle childShape = physicsWorld.CreateShape(builtCollider.ShapeDef, childBakedScale);
            if (!childShape.IsValid())
                continue;

            body.childShapes[body.childShapeCount++] = childShape;

            Physics::CompoundShapeChild compoundChild{};
            compoundChild.shape = childShape;
            compoundChild.position = childOffset;
            {
                const auto& childQuaternion = childRotation.GetGLM();
                compoundChild.rotation = Physics::Quaternion(childQuaternion.w, childQuaternion.x, childQuaternion.y,
                                                             childQuaternion.z);
            }
            compoundChild.bakedScale = Physics::Vector3(1.0f, 1.0f, 1.0f);
            compoundShape.children.push_back(compoundChild);
        }

        rootShape = physicsWorld.CreateShape(compoundShape, Physics::Vector3(1.0f, 1.0f, 1.0f));
    }

    if (!rootShape.IsValid())
    {
        body.initialized = false;
        return;
    }

    body.shape = rootShape;

    Physics::BodySettings bodySettings{};
    bodySettings.position = worldTransform.Position;
    {
        const auto& bodyQuaternion = bodyRotation.GetGLM();
        bodySettings.rotation = Physics::Quaternion(bodyQuaternion.w, bodyQuaternion.x, bodyQuaternion.y,
                                                    bodyQuaternion.z);
    }
    bodySettings.shape = body.shape;

    bodySettings.motionType = body.motionType;
    bodySettings.layer = effectiveLayer;
    bodySettings.collisionGroup = effectiveGroup;

    bodySettings.mass = body.mass;
    bodySettings.linearDamping = body.linearDamping;
    bodySettings.angularDamping = body.angularDamping;
    bodySettings.gravityScale = body.gravityScale;
    bodySettings.centerOfMassOffset =
        Physics::Vector3(body.centerOfMassOffsetX, body.centerOfMassOffsetY, body.centerOfMassOffsetZ);
    bodySettings.friction = effectiveFriction;
    bodySettings.restitution = effectiveRestitution;

    bodySettings.linearVelocity = Physics::Vector3(body.linearVelocityX, body.linearVelocityY, body.linearVelocityZ);
    bodySettings.angularVelocity =
        Physics::Vector3(body.angularVelocityX, body.angularVelocityY, body.angularVelocityZ);

    bodySettings.isSensor = sensor;
    bodySettings.allowSleep = body.allowSleep;
    bodySettings.startAwake = body.startAwake;
    bodySettings.continuousCollision = body.continuousCollision;
    // PhysicsECS reserves backend userData for ECS entity mapping.
    // Keep custom IDs or tags in ECS components and resolve them during event handling.
    bodySettings.userData = entity.Bits();

    body.body = physicsWorld.CreateBody(bodySettings);
    body.initialized = body.body.IsValid();
    if (body.initialized)
        builtBodies.push_back({entity, body.motionType == Physics::MotionType::Kinematic});
}

} // namespace

// The per-world frame containers, queries and heightfield builds in flight. A new ECS world,
// world reset, or physics world gets a new scratch, so its CoalescedJobs aborts earlier builds.
struct PhysicsInitSystem::WorldScratch
{
    WorldScratch(ECS::World& world, uint64 physicsWorldGeneration, uint64 worldResetGeneration)
        : WorldId(world.GetWorldId()), PhysicsWorldGeneration(physicsWorldGeneration),
          WorldResetGeneration(worldResetGeneration), Bodies(&world), ColliderOwners(&world)
    {
    }

    // True while no collider can have reached the bodies the last build pass left without one. A
    // collider reaches a body only through a structural change or a PhysicsColliderOwner write.
    // The heightfield gather runs first, so an unbuilt heightfield body still makes the frame build.
    bool CollidersUnchangedForBodiesWithoutCollider(std::size_t structuralVersion)
    {
        return !BodiesWithoutCollider.empty() && ECS::ChangeFilter::Enabled() &&
               structuralVersion == BodiesWithoutColliderStructuralVersion &&
               !ColliderOwners.ColumnChangedSince<GameEngine::Components::PhysicsColliderOwner>(
                   BodiesWithoutColliderGate);
    }

    // Processes one heightfield collider: applies any landed build, tries an in-place update,
    // or starts an asynchronous shape build on the job pool (or synchronously without a pool).
    void GatherHeightFieldCollider(Physics::PhysicsWorld& physicsWorld,
                                   JobSystem::WorkStealingThreadPool* pool,
                                   HeightFieldDataProvider provider,
                                   ECS::EntityHandle entity,
                                   const GameEngine::Components::Transform& local,
                                   const GameEngine::Components::WorldTransform& worldTransform,
                                   const GameEngine::Components::PhysicsCollider& collider,
                                   GameEngine::Components::HeightFieldColliderShape& shape,
                                   const GameEngine::Components::PhysicsBody& body,
                                   const GameEngine::Components::PhysicsColliderOwner* owner)
    {
        const HeightFieldData heightFieldData = provider(shape.dataHandle, shape.dataGeneration, shape.lastBuiltVersion);
        if (!heightFieldData.samples || heightFieldData.sampleCount < 4)
            return;

        const bool bodyBuilt = IsBodyBuilt(physicsWorld, body);
        const HeightFieldBuildSource source = MakeHeightFieldBuildSource(shape, heightFieldData.sampleCount);

        bool landedThisUpdate = false;
        if (BuiltHeightField* landed = LandedHeightFields.Find(entity))
        {
            if (landed->Source == source)
            {
                if (!landed->Shape)
                    return; // The build failed and logged why; the next update retries.
                ApplyLandedHeightField(entity, owner, local, worldTransform, collider, shape, bodyBuilt,
                                       std::move(*landed), HeightFieldColliders, RebuildBodies, RebuildWakes);
                landedThisUpdate = true;
            }
        }

        if ((bodyBuilt || landedThisUpdate) && shape.lastBuiltVersion == heightFieldData.version)
            return;

        // An in-place edit while a build is in flight moves the body past the build's version;
        // the landing then puts the older ground back.
        if (bodyBuilt && !landedThisUpdate && !HeightFieldBuilds.IsBusy(entity))
        {
            if (TryUpdateHeightFieldInPlace(physicsWorld, worldTransform, shape, body, heightFieldData))
                return;
        }

        // The builder is never null (PhysicsWorld::GetHeightFieldShapeBuilder); a failed build returns null.
        const Physics::HeightFieldShapeBuilder builder = physicsWorld.GetHeightFieldShapeBuilder();
        if (!pool)
        {
            if (HeightFieldBuilds.IsBusy(entity))
                HeightFieldBuilds.Abort(entity);
            ActiveHeightFields.Erase(entity);
            if (landedThisUpdate)
                return;
            BuiltHeightField built = BuildHeightFieldShape(MakeHeightFieldShapeDef(heightFieldData, shape), source,
                                                           heightFieldData.version, builder);
            if (built.Shape)
                ApplyLandedHeightField(entity, owner, local, worldTransform, collider, shape, bodyBuilt,
                                       std::move(built), HeightFieldColliders, RebuildBodies, RebuildWakes);
            return;
        }

        if (ActiveHeightFieldBuild* active = ActiveHeightFields.Find(entity))
        {
            if (active->Source == source)
            {
                active->Visited = true;
                return;
            }
            HeightFieldBuilds.Abort(entity);
            ActiveHeightFields.Erase(entity);
            return;
        }

        if (HeightFieldBuilds.IsBusy(entity))
            return;

        ActiveHeightFields.InsertOrAssign(entity, ActiveHeightFieldBuild{source, true});
        HeightFieldBuilds.Request(*pool, entity,
                                  [shapeDef = MakeHeightFieldShapeDef(heightFieldData, shape), source,
                                   version = heightFieldData.version, builder]() mutable {
                                      return MakeHeightFieldBuildJob(std::move(shapeDef), source, version, builder);
                                  });
    }

    uint64 WorldId = 0;
    uint64 PhysicsWorldGeneration = 0;
    uint64 WorldResetGeneration = 0;
    // One heightfield build per collider entity on CoalescedJobs.
    // The world's job pool outlives this scratch: AbortAll cancels through it.
    HeightFieldBuildJobs HeightFieldBuilds;
    FlatMap<ECS::EntityHandle, BuiltHeightField> LandedHeightFields;
    FlatMap<ECS::EntityHandle, ActiveHeightFieldBuild> ActiveHeightFields;
    // The simple-shape colliders gathered this frame, grouped into ByBody once every gather has run.
    std::vector<BuiltCollider> GatheredColliders;
    CollidersByBody ByBody;
    // Heightfield colliders gathered this frame. They follow the simple shapes in their
    // body's list, so they wait here until the simple gathers have run.
    std::vector<BuiltCollider> HeightFieldColliders;
    // Triangle mesh colliders gathered this frame. Like the heightfields, they follow the simple
    // shapes in their body's list.
    std::vector<BuiltCollider> MeshColliders;
    // Bodies that must be torn down and recreated even though they are still
    // valid — e.g. a heightfield whose source data version changed mid-sim.
    FlatSet<ECS::EntityHandle> RebuildBodies;
    // The heightfields rebuilt this frame with their footprints, settled once the bodies exist again.
    std::vector<RebuildWake> RebuildWakes;
    ECS::Query<ECS::Read<GameEngine::Components::WorldTransform>, ECS::Write<GameEngine::Components::PhysicsBody>> Bodies;
    // Bodies the last build pass found no collider for, sorted by id, with the structural version
    // and the column write gate at the start of that frame. A body the backend refused is not
    // here: a WorldTransform or PhysicsBody edit can fix it, so it is retried every frame.
    std::vector<ECS::EntityHandle> BodiesWithoutCollider;
    std::size_t BodiesWithoutColliderStructuralVersion = 0;
    ECS::ChangeGate BodiesWithoutColliderGate;
    ColliderOwnerQuery ColliderOwners;
};

PhysicsInitSystem::PhysicsInitSystem() = default;
PhysicsInitSystem::~PhysicsInitSystem() = default;

void PhysicsInitSystem::ReleaseDisabledBodies(ECS::World& world)
{
    // A missed window (the system was paused while the engine kept swapping)
    // lost its transitions: sweep every body that is off and still holds a backend body.
    if (m_SwapGuard.ConsumeAndCheckMissed(world.GetWorldId(), world.GetLifecycleSwapGeneration()))
    {
        auto q = world.Query<ECS::Write<GameEngine::Components::PhysicsBody>,
                             ECS::Optional<ECS::Disabled>,
                             ECS::Optional<ECS::DisabledInHierarchy>,
                             ECS::Optional<ECS::ComponentDisabled<GameEngine::Components::PhysicsBody>>>();
        q.IncludeDisabled();
        q.Each([](GameEngine::Components::PhysicsBody& body, const ECS::Disabled* disabled,
                  const ECS::DisabledInHierarchy* inactive,
                  const ECS::ComponentDisabled<GameEngine::Components::PhysicsBody>* bodyOff) {
            if (HoldsBackendObjects(body) && (disabled || inactive || bodyOff))
                ReleasePhysicsBody(body);
        });
        return;
    }

    for (ECS::EntityHandle e : world.GetDisabled<GameEngine::Components::PhysicsBody>())
    {
        if (auto* body = world.GetComponentForWrite<GameEngine::Components::PhysicsBody>(e);
            body && HoldsBackendObjects(*body))
            ReleasePhysicsBody(*body);
    }
}

void PhysicsInitSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    auto* pw = PhysicsWorldService::TryGet();
    if (!pw)
    {
        m_Scratch.reset();
        return;
    }

    ReleaseDisabledBodies(world);

    const uint64 physicsWorldGeneration = PhysicsWorldService::GetWorldGeneration();
    const uint64 worldResetGeneration = world.GetLifecycleResetGeneration();
    if (!m_Scratch || m_Scratch->WorldId != world.GetWorldId() ||
        m_Scratch->PhysicsWorldGeneration != physicsWorldGeneration ||
        m_Scratch->WorldResetGeneration != worldResetGeneration)
        m_Scratch = std::make_unique<WorldScratch>(world, physicsWorldGeneration, worldResetGeneration);
    auto& heightFieldBuilds = m_Scratch->HeightFieldBuilds;
    auto& landedHeightFields = m_Scratch->LandedHeightFields;
    auto& activeHeightFields = m_Scratch->ActiveHeightFields;
    auto& gathered = m_Scratch->GatheredColliders;
    auto& byBody = m_Scratch->ByBody;
    auto& heightFieldColliders = m_Scratch->HeightFieldColliders;
    auto& meshColliders = m_Scratch->MeshColliders;
    auto& rebuildBodies = m_Scratch->RebuildBodies;
    auto& rebuildWakes = m_Scratch->RebuildWakes;
    auto& bodiesWithoutCollider = m_Scratch->BodiesWithoutCollider;

    // Entry samples (ChangeGate contract): a write or structural change made while this frame
    // runs is seen by the next one.
    const std::size_t structuralVersion = world.GetStructuralChangeVersion();
    const uint64 columnVersion = world.GetGlobalSystemVersion();

    // Take every heightfield build that ended since the last update (with or without a result).
    landedHeightFields.Clear();
    if (heightFieldBuilds.TakeFinished([&landedHeightFields](const ECS::EntityHandle& entity,
                                                             BuiltHeightField&& built) {
            landedHeightFields.InsertOrAssign(entity, std::move(built));
        }) > 0)
    {
        activeHeightFields.EraseIf([&heightFieldBuilds](const ECS::EntityHandle& entity,
                                                        const ActiveHeightFieldBuild&) {
            return !heightFieldBuilds.IsBusy(entity);
        });
    }

    // Gather heightfield colliders (terrain); a collider built at the provider's version is skipped.
    // Small dirty regions update in place; larger or new shapes build on the job pool.
    if (const HeightFieldDataProvider provider = GetHeightFieldDataProvider())
    {
        WorldScratch& scratch = *m_Scratch;
        JobSystem::WorkStealingThreadPool* pool = world.GetJobSystem();
        auto heightFieldQuery = world.Query<ECS::Read<GameEngine::Components::Transform>,
                                            ECS::Read<GameEngine::Components::WorldTransform>,
                                            ECS::Read<GameEngine::Components::PhysicsCollider>,
                                            ECS::Write<GameEngine::Components::HeightFieldColliderShape>,
                                            ECS::Read<GameEngine::Components::PhysicsBody>,
                                            ECS::Optional<GameEngine::Components::PhysicsColliderOwner>>();
        // Disabled colliders, shapes or bodies are skipped so re-enabling rebuilds from current data.
        heightFieldQuery.Each([&scratch, pw, pool, provider](ECS::EntityHandle entity,
                                                             const GameEngine::Components::Transform& local,
                                                             const GameEngine::Components::WorldTransform& worldTransform,
                                                             const GameEngine::Components::PhysicsCollider& collider,
                                                             GameEngine::Components::HeightFieldColliderShape& shape,
                                                             const GameEngine::Components::PhysicsBody& body,
                                                             const GameEngine::Components::PhysicsColliderOwner* owner) {
            scratch.GatherHeightFieldCollider(*pw, pool, provider, entity, local, worldTransform, collider, shape,
                                              body, owner);
        });
    }

    // Abort any active build whose collider was not visited this update, then start waiting requests.
    landedHeightFields.Clear();
    activeHeightFields.EraseIf([&heightFieldBuilds](const ECS::EntityHandle& entity,
                                                    ActiveHeightFieldBuild& active) {
        if (std::exchange(active.Visited, false))
            return false;
        heightFieldBuilds.Abort(entity);
        return true;
    });
    heightFieldBuilds.StartWaitingRequests();

    // Gather triangle mesh colliders. The mesh collider entity is its own body.
    world.Query<ECS::Read<GameEngine::Components::Transform>, ECS::Read<GameEngine::Components::PhysicsCollider>,
                ECS::Write<GameEngine::Components::MeshColliderShape>, ECS::Read<GameEngine::Components::PhysicsBody>>()
        .Each([pw, &meshColliders, &rebuildBodies](ECS::EntityHandle e, const GameEngine::Components::Transform& local,
                                                   const GameEngine::Components::PhysicsCollider& collider,
                                                   GameEngine::Components::MeshColliderShape& shape,
                                                   const GameEngine::Components::PhysicsBody& body) {
            if (GatherMeshCollider(*pw, e, local, collider, shape, body, meshColliders))
                rebuildBodies.Insert(e);
        });

    // Only a body that is not built, or one a heightfield or mesh edit rebuilds, takes colliders from
    // the gathers below; with neither, the frame has nothing to build. A body the last build
    // pass found no collider for is not counted while no collider can have reached it.
    bool anyBodyToBuild = !heightFieldColliders.empty() || !meshColliders.empty() || !rebuildBodies.Empty();
    if (!anyBodyToBuild)
    {
        const bool skipWithoutCollider = m_Scratch->CollidersUnchangedForBodiesWithoutCollider(structuralVersion);
        m_Scratch->Bodies.Each([&anyBodyToBuild, pw, skipWithoutCollider, &bodiesWithoutCollider](
                                   ECS::EntityHandle e, const GameEngine::Components::WorldTransform&,
                                   const GameEngine::Components::PhysicsBody& body) {
            anyBodyToBuild = anyBodyToBuild ||
                (!IsBodyBuilt(*pw, body) &&
                 !(skipWithoutCollider &&
                   std::binary_search(bodiesWithoutCollider.begin(), bodiesWithoutCollider.end(), e)));
        });
    }
    if (!anyBodyToBuild)
        return;

    // Gather sphere colliders
    {
        auto q = world.Query<ECS::Read<GameEngine::Components::Transform>,
                             ECS::Read<GameEngine::Components::PhysicsCollider>,
                             ECS::Read<GameEngine::Components::SphereColliderShape>,
                             ECS::Optional<GameEngine::Components::PhysicsColliderOwner>>();
        q.Each([&gathered](ECS::EntityHandle e,
                         const GameEngine::Components::Transform& local,
                         const GameEngine::Components::PhysicsCollider& collider,
                         const GameEngine::Components::SphereColliderShape& shape,
                         const GameEngine::Components::PhysicsColliderOwner* owner) {
            AddCollider(gathered, e, owner, local, collider, Physics::SphereShapeDef{shape.radius});
        });
    }

    // Gather box colliders
    {
        auto q = world.Query<ECS::Read<GameEngine::Components::Transform>,
                             ECS::Read<GameEngine::Components::PhysicsCollider>,
                             ECS::Read<GameEngine::Components::BoxColliderShape>,
                             ECS::Optional<GameEngine::Components::PhysicsColliderOwner>>();
        q.Each([&gathered](ECS::EntityHandle e,
                         const GameEngine::Components::Transform& local,
                         const GameEngine::Components::PhysicsCollider& collider,
                         const GameEngine::Components::BoxColliderShape& shape,
                         const GameEngine::Components::PhysicsColliderOwner* owner) {
            const Physics::Vector3 halfExtents(shape.halfExtentsX, shape.halfExtentsY, shape.halfExtentsZ);
            AddCollider(gathered, e, owner, local, collider, Physics::BoxShapeDef{halfExtents});
        });
    }

    // Gather capsule colliders
    {
        auto q = world.Query<ECS::Read<GameEngine::Components::Transform>,
                             ECS::Read<GameEngine::Components::PhysicsCollider>,
                             ECS::Read<GameEngine::Components::CapsuleColliderShape>,
                             ECS::Optional<GameEngine::Components::PhysicsColliderOwner>>();
        q.Each([&gathered](ECS::EntityHandle e,
                         const GameEngine::Components::Transform& local,
                         const GameEngine::Components::PhysicsCollider& collider,
                         const GameEngine::Components::CapsuleColliderShape& shape,
                         const GameEngine::Components::PhysicsColliderOwner* owner) {
            Physics::CapsuleAxis axis = Physics::CapsuleAxis::Y;
            switch (shape.axis)
            {
            case 0:
                axis = Physics::CapsuleAxis::X;
                break;
            case 2:
                axis = Physics::CapsuleAxis::Z;
                break;
            case 1:
            default:
                axis = Physics::CapsuleAxis::Y;
                break;
            }
            AddCollider(gathered, e, owner, local, collider,
                        Physics::CapsuleShapeDef{shape.radius, shape.halfHeight, axis});
        });
    }

    // Gather plane colliders
    {
        auto q = world.Query<ECS::Read<GameEngine::Components::Transform>,
                             ECS::Read<GameEngine::Components::PhysicsCollider>,
                             ECS::Read<GameEngine::Components::PlaneColliderShape>,
                             ECS::Optional<GameEngine::Components::PhysicsColliderOwner>>();
        q.Each([&gathered](ECS::EntityHandle e,
                         const GameEngine::Components::Transform& local,
                         const GameEngine::Components::PhysicsCollider& collider,
                         const GameEngine::Components::PlaneColliderShape& shape,
                         const GameEngine::Components::PhysicsColliderOwner* owner) {
            AddCollider(gathered, e, owner, local, collider,
                        Physics::PlaneShapeDef{
                            Physics::Vector3(shape.normalX, shape.normalY, shape.normalZ),
                            shape.d,
                            shape.halfExtent,
                        });
        });
    }

    for (BuiltCollider& bc : heightFieldColliders)
        gathered.push_back(std::move(bc));
    for (BuiltCollider& bc : meshColliders)
        gathered.push_back(std::move(bc));
    GroupCollidersByBody(gathered, byBody);

    // Build bodies from gathered colliders.
    {
        // A disabled body is not visited: ReleaseDisabledBodies tore its backend
        // body down, and re-enabling it brings it back here like any new one.
        std::vector<BuiltBody> builtBodies;
        m_Scratch->Bodies.Each([pw, &byBody, &rebuildBodies, &builtBodies](
                                   ECS::EntityHandle entity,
                                   const GameEngine::Components::WorldTransform& worldTransform,
                                   GameEngine::Components::PhysicsBody& body) {
            BuildBodyFromColliders(*pw, byBody, rebuildBodies, entity, worldTransform, body, builtBodies);
        });
        MarkKinematicBodies(world, builtBodies);
    }

    // Settle the dynamic bodies over every heightfield footprint that was rebuilt this frame (the
    // bodies now exist again, so the wake sticks): a body the new surface buried moves on top of it.
    for (const RebuildWake& wake : rebuildWakes)
    {
        const auto* wt = world.GetComponent<GameEngine::Components::WorldTransform>(wake.Collider);
        const auto* shape = world.GetComponent<GameEngine::Components::HeightFieldColliderShape>(wake.Collider);
        if (wt && shape)
            SettleBodiesOnHeightField(*pw, *wt, *shape, wake.Samples, wake.SampleCount, wake.Box);
        else
            pw->ActivateBodiesInAABB(wake.Box);
    }

    bodiesWithoutCollider.clear();
    m_Scratch->Bodies.Each([pw, &byBody, &bodiesWithoutCollider](ECS::EntityHandle e,
                                                             const GameEngine::Components::WorldTransform&,
                                                             const GameEngine::Components::PhysicsBody& body) {
        if (!IsBodyBuilt(*pw, body) && !byBody.Contains(e))
            bodiesWithoutCollider.push_back(e);
    });
    std::sort(bodiesWithoutCollider.begin(), bodiesWithoutCollider.end());
    m_Scratch->BodiesWithoutColliderStructuralVersion = structuralVersion;
    m_Scratch->BodiesWithoutColliderGate.LastRunVersion = columnVersion;

    byBody.Clear();
    heightFieldColliders.clear();
    meshColliders.clear();
    rebuildBodies.Clear();
    rebuildWakes.clear();
}

} // namespace GameEngine::PhysicsECS
