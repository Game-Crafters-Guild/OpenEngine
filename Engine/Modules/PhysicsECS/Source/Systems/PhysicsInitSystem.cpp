#include "PhysicsECS/Systems/PhysicsInitSystem.h"

#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"

#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsEventBuffers.h"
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
#include "PhysicsPoseWriteback.h"
#include "ProceduralMeshCollidersInternal.h"

#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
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
#include <span>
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

// The body a collider belongs to: its owner's body, or the collider entity itself.
ECS::EntityHandle ResolveBodyEntity(ECS::EntityHandle colliderEntity,
                                    const GameEngine::Components::PhysicsColliderOwner* owner)
{
    ECS::EntityHandle bodyEntity = owner ? owner->body : ECS::EntityHandle{};
    if (!bodyEntity.IsValid())
        bodyEntity = colliderEntity;
    return bodyEntity;
}

// True when `sorted`, a list of bodies sorted by id, holds `body`.
bool HoldsBody(const std::vector<ECS::EntityHandle>& sorted, ECS::EntityHandle body)
{
    return std::binary_search(sorted.begin(), sorted.end(), body);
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

// Gathers the mesh collider of each row of one chunk. Returns true when a row's shape changed. The shapes are written
// under a read binding; the caller's batch stamp grants a changed chunk.
bool GatherMeshColliderChunk(const Physics::PhysicsWorld& pw, const ECS::EntityHandle* entities,
                             const GameEngine::Components::Transform* locals,
                             const GameEngine::Components::PhysicsCollider* colliders,
                             const GameEngine::Components::MeshColliderShape* shapes,
                             const GameEngine::Components::PhysicsBody* bodies, std::size_t count,
                             std::vector<BuiltCollider>& meshColliders, FlatSet<ECS::EntityHandle>& rebuildBodies)
{
    bool changed = false;
    for (std::size_t i = 0; i < count; ++i)
    {
        const GameEngine::Components::MeshColliderShape before = shapes[i];
        auto& written = const_cast<GameEngine::Components::MeshColliderShape&>(shapes[i]);
        if (GatherMeshCollider(pw, entities[i], locals[i], colliders[i], written, bodies[i], meshColliders))
            rebuildBodies.Insert(entities[i]);
        changed |= !(written == before);
    }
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
    shape.buildFailedVersion = 0;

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

// The KinematicBody tag follows the motion type of the backend body that was just built. The change is
// deferred, because other systems may run in the same wave; the world applies it at its next
// ProcessCommands.
void MarkKinematicBody(ECS::World& world, ECS::EntityHandle entity, bool kinematic)
{
    const bool tagged = world.HasComponent<GameEngine::Components::KinematicBody>(entity);
    if (kinematic && !tagged)
        world.AddComponent(entity, GameEngine::Components::KinematicBody{});
    else if (!kinematic && tagged)
        world.RemoveComponent<GameEngine::Components::KinematicBody>(entity);
}

// True when the Transforms of a body that is built now place it, false when its WorldTransform does. The hierarchy
// resolves the WorldTransforms once per frame, so in a step the Transforms are newer. They do not show the place of a
// live body that is built again when the physics moved it, or when it is a root with a newer WorldTransform.
bool IsPlacedByTransforms(ECS::World& world,
                          const Physics::PhysicsWorld& physicsWorld,
                          ECS::EntityHandle entity,
                          const GameEngine::Components::WorldTransform& worldTransform,
                          const GameEngine::Components::PhysicsBody& body,
                          bool isStepPass)
{
    const auto* transform = world.GetComponent<GameEngine::Components::Transform>(entity);
    if (transform == nullptr || !worldTransform.HoldsPose(true))
        return transform != nullptr;
    if (!isStepPass)
        return false;
    if (!physicsWorld.IsBodyValid(body.body))
        return true;
    const bool wasKinematic = world.HasComponent<GameEngine::Components::KinematicBody>(entity);
    const bool isKinematic = body.motionType == Physics::MotionType::Kinematic;
    if (!wasKinematic && !isKinematic && HoldsWrittenTransform(*transform, body.WritebackRecord))
        return false;
    return world.HasComponent<GameEngine::Components::Parent>(entity) || !HasNewerWorldTransform(world, entity);
}

// Builds or rebuilds the backend shape and body for one entity from its gathered colliders, of which there is at
// least one. An unchanged heightfield or mesh collider of a body that is rebuilt is not gathered, so it drops from the
// body. Terrain provisioning gives each body one heightfield collider. `placedByTransforms` is IsPlacedByTransforms.
void BuildBodyFromColliders(ECS::World& world,
                            Physics::PhysicsWorld& physicsWorld,
                            std::span<const BuiltCollider> colliders,
                            ECS::EntityHandle entity,
                            const GameEngine::Components::WorldTransform& worldTransform,
                            bool placedByTransforms,
                            GameEngine::Components::PhysicsBody& body)
{
    ReleasePhysicsBody(body);

    const GameEngine::Components::Transform bodyTransform = TransformFromWorld(
        placedByTransforms ? ComputeStepWorldPose(world, physicsWorld, entity) : worldTransform);
    const auto bodyRotation = bodyTransform.GetRotation();
    const auto transformScale = bodyTransform.GetScale();
    const Physics::Vector3 bodyScale{transformScale.x, transformScale.y, transformScale.z};

    // Reduce collider state to body-level settings because the physics backend applies them per body.
    Physics::CollisionLayer effectiveLayer = colliders[0].Collider.layer;
    Physics::CollisionGroup effectiveGroup = colliders[0].Collider.collisionGroup;

    bool anyTrigger = false;
    bool anySolid = false;
    float32 effectiveFriction = body.material.friction;
    float32 effectiveRestitution = body.material.restitution;

    for (const BuiltCollider& builtCollider : colliders)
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

    if (colliders.size() == 1)
    {
        // Single collider: bake body scale into the shape directly.
        rootShape = physicsWorld.CreateShape(colliders[0].ShapeDef, bodyScale);
    }
    else
    {
        // Multiple colliders: build a compound shape.
        Physics::CompoundShapeDef compoundShape{};
        compoundShape.children.reserve(colliders.size());

        for (const BuiltCollider& builtCollider : colliders)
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
    bodySettings.position = bodyTransform.Position;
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
    // A new backend body starts with no stored pose and no writeback record: the pose of an earlier body of the
    // entity, at another place, is not a pose of this body.
    body.hasPrevPhysicsTransform = false;
    body.WritebackRecord = {};
}

// The frame pass starts the counts of the frame, and each step pass adds to them.
void ReportInitReads(uint32 bodiesChecked, uint32 collidersGathered, bool isStepPass)
{
    const PhysicsReadCounts before = isStepPass ? PhysicsWorldService::GetLastReadCounts() : PhysicsReadCounts{};
    PhysicsWorldService::SetLastInitReads(before.InitBodiesChecked + bodiesChecked,
                                          before.InitCollidersGathered + collidersGathered);
}

// Releases what the body holds in the physics world. A body that holds nothing is not marked changed.
void ReleaseBodyThatIsOff(ECS::World& world, ECS::EntityHandle entity, const GameEngine::Components::PhysicsBody& body)
{
    if (HoldsBackendObjects(body))
        ReleasePhysicsBody(*world.GetComponentForWrite<GameEngine::Components::PhysicsBody>(entity));
}

// Destroys the character of a controller that is off and drops its pending root motion, also when the character was
// never made. A controller that holds neither is not marked changed.
void ReleaseCharacterThatIsOff(ECS::World& world, ECS::EntityHandle entity,
                               const GameEngine::Components::CharacterController& controller)
{
    const bool holdsRootMotion = controller.hasAnimationDisplacement || controller.animationTurn != 0.0f ||
                                 controller.animationTurnSeconds != 0.0f;
    if (controller.character.IsValid() || holdsRootMotion)
        ReleaseCharacterController(*world.GetComponentForWrite<GameEngine::Components::CharacterController>(entity));
}

// Releases what every body and character that is off holds in the physics world. The rows of a chunk are all on or all
// off, so a chunk that is on costs one compare.
void ReleaseAllThatIsOff(ECS::World& world)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::PhysicsBody;

    world.Query<ECS::Read<PhysicsBody>, ECS::Optional<ECS::Disabled>, ECS::Optional<ECS::DisabledInHierarchy>,
                ECS::Optional<ECS::ComponentDisabled<PhysicsBody>>>()
        .IncludeDisabled()
        .BatchEach([&world](const ECS::EntityHandle* entities, const PhysicsBody* bodies, const ECS::Disabled* disabled,
                            const ECS::DisabledInHierarchy* inactive, const ECS::ComponentDisabled<PhysicsBody>* bodyOff,
                            std::size_t count) {
            if (!disabled && !inactive && !bodyOff)
                return;
            for (std::size_t row = 0; row < count; ++row)
                ReleaseBodyThatIsOff(world, entities[row], bodies[row]);
        });

    world.Query<ECS::Read<CharacterController>, ECS::Optional<ECS::Disabled>, ECS::Optional<ECS::DisabledInHierarchy>,
                ECS::Optional<ECS::ComponentDisabled<CharacterController>>>()
        .IncludeDisabled()
        .BatchEach([&world](const ECS::EntityHandle* entities, const CharacterController* controllers,
                            const ECS::Disabled* disabled, const ECS::DisabledInHierarchy* inactive,
                            const ECS::ComponentDisabled<CharacterController>* controllerOff, std::size_t count) {
            if (!disabled && !inactive && !controllerOff)
                return;
            for (std::size_t row = 0; row < count; ++row)
                ReleaseCharacterThatIsOff(world, entities[row], controllers[row]);
        });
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

    // True while no collider can have reached the bodies the last pass left without one. A
    // collider reaches a body only through a structural change or a PhysicsColliderOwner write.
    // The heightfield gather runs first, so an unbuilt heightfield body still makes the frame build.
    bool CollidersUnchangedForBodiesWithoutCollider(std::size_t structuralVersion)
    {
        return !BodiesWithoutCollider.empty() &&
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
                {
                    shape.buildFailedVersion = landed->Version;
                    return; // The build failed and logged why; the next update retries.
                }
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
            else
                shape.buildFailedVersion = built.Version;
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

    // Gathers the heightfield collider of each row of one chunk. Returns true when a row's shape changed. The shapes
    // are written under a read binding; the caller's batch stamp grants a changed chunk.
    bool GatherHeightFieldChunk(Physics::PhysicsWorld& physicsWorld, JobSystem::WorkStealingThreadPool* pool,
                                HeightFieldDataProvider provider, const ECS::EntityHandle* entities,
                                const GameEngine::Components::Transform* locals,
                                const GameEngine::Components::WorldTransform* worldTransforms,
                                const GameEngine::Components::PhysicsCollider* colliders,
                                const GameEngine::Components::HeightFieldColliderShape* shapes,
                                const GameEngine::Components::PhysicsBody* bodies,
                                const GameEngine::Components::PhysicsColliderOwner* owners, std::size_t count)
    {
        bool changed = false;
        for (std::size_t i = 0; i < count; ++i)
        {
            const GameEngine::Components::HeightFieldColliderShape before = shapes[i];
            auto& written = const_cast<GameEngine::Components::HeightFieldColliderShape&>(shapes[i]);
            GatherHeightFieldCollider(physicsWorld, pool, provider, entities[i], locals[i], worldTransforms[i],
                                      colliders[i], written, bodies[i], owners ? &owners[i] : nullptr);
            changed |= !(written == before);
        }
        return changed;
    }

    // Gathers the triangle mesh colliders. The mesh collider entity is its own body.
    void GatherMeshColliders(ECS::World& world, const Physics::PhysicsWorld& physicsWorld)
    {
        GE_CPU_PROFILE_SCOPE("Physics.InitMeshColliders");
        ShapeChunks.clear();
        world.Query<ECS::Read<GameEngine::Components::Transform>, ECS::Read<GameEngine::Components::PhysicsCollider>,
                    ECS::Read<GameEngine::Components::MeshColliderShape>, ECS::Read<GameEngine::Components::PhysicsBody>>()
            .BatchEach([this, &physicsWorld](
                           const ECS::EntityHandle* entities, const GameEngine::Components::Transform* locals,
                           const GameEngine::Components::PhysicsCollider* colliders,
                           const GameEngine::Components::MeshColliderShape* shapes,
                           const GameEngine::Components::PhysicsBody* bodies, std::size_t count) {
                // Any row of a chunk stands for the chunk in the batch stamp.
                if (GatherMeshColliderChunk(physicsWorld, entities, locals, colliders, shapes, bodies, count,
                                            MeshColliders, RebuildBodies))
                    ShapeChunks.push_back(entities[0]);
            });
        world.StampComponentWriteBatch(ShapeChunks.data(), ShapeChunks.size(),
                                       ECS::GetComponentTypeId<GameEngine::Components::MeshColliderShape>());
    }

    // Finds the bodies this pass builds, in query order: each unbuilt body, and each body that a heightfield or mesh
    // edit rebuilds. The versions are the entry samples of the pass. Returns the count of bodies it read.
    // BodiesWithoutCollider then holds only the bodies that this pass does not try again.
    uint32 FindBodiesToBuild(const Physics::PhysicsWorld& physicsWorld, std::size_t structuralVersion,
                             uint64 columnVersion)
    {
        GE_CPU_PROFILE_SCOPE("Physics.InitFindBodies");
        // A gathered heightfield or mesh gives a collider to a body with no structural change.
        const bool anyShapeGathered = !HeightFieldColliders.empty() || !MeshColliders.empty() || !RebuildBodies.Empty();
        const bool skipWithoutCollider =
            !anyShapeGathered && CollidersUnchangedForBodiesWithoutCollider(structuralVersion);
        const bool retryWithoutCollider = !skipWithoutCollider && !BodiesWithoutCollider.empty();
        // Every other unbuilt body was written since the last update, so only the changed rows are read, unless a
        // backend body went away outside the systems (the physics world holds fewer bodies than it did).
        const bool readChangedRowsOnly = !anyShapeGathered && !retryWithoutCollider &&
                                         physicsWorld.GetBodyCount() >= BodyCountAfterUpdate;
        Bodies.Changed<GameEngine::Components::PhysicsBody>(readChangedRowsOnly ? ChangedBodiesGate
                                                                                : ECS::ChangeGate{});
        BodiesToBuild.clear();
        uint32 bodiesRead = 0;
        // A disabled body is not visited: it holds no backend body, and re-enabling it brings it back here like any
        // new one.
        Bodies.Each([this, &physicsWorld, &bodiesRead, skipWithoutCollider](
                        ECS::EntityHandle entity, const GameEngine::Components::WorldTransform&,
                        const GameEngine::Components::PhysicsBody& body) {
            ++bodiesRead;
            const bool toBuild = IsBodyBuilt(physicsWorld, body)
                                     ? RebuildBodies.Contains(entity)
                                     : !(skipWithoutCollider && HoldsBody(BodiesWithoutCollider, entity));
            if (toBuild)
                BodiesToBuild.push_back(entity);
        });
        SortedBodiesToBuild = BodiesToBuild;
        std::sort(SortedBodiesToBuild.begin(), SortedBodiesToBuild.end());

        ChangedBodiesGate.LastRunVersion = columnVersion;
        if (!skipWithoutCollider)
            BodiesWithoutCollider.clear();
        BodiesWithoutColliderStructuralVersion = structuralVersion;
        BodiesWithoutColliderGate.LastRunVersion = columnVersion;
        return bodiesRead;
    }

    // True when this pass builds the body that the collider belongs to.
    bool BuildsBodyOf(ECS::EntityHandle colliderEntity, const GameEngine::Components::PhysicsColliderOwner* owner) const
    {
        return HoldsBody(SortedBodiesToBuild, ResolveBodyEntity(colliderEntity, owner));
    }

    // Gathers the sphere, box, capsule and plane colliders of the bodies to build, in that order.
    void GatherSimpleColliders(ECS::World& world)
    {
        // Gather sphere colliders
        {
            auto q = world.Query<ECS::Read<GameEngine::Components::Transform>,
                                 ECS::Read<GameEngine::Components::PhysicsCollider>,
                                 ECS::Read<GameEngine::Components::SphereColliderShape>,
                                 ECS::Optional<GameEngine::Components::PhysicsColliderOwner>>();
            q.Each([this](ECS::EntityHandle e,
                          const GameEngine::Components::Transform& local,
                          const GameEngine::Components::PhysicsCollider& collider,
                          const GameEngine::Components::SphereColliderShape& shape,
                          const GameEngine::Components::PhysicsColliderOwner* owner) {
                if (!BuildsBodyOf(e, owner))
                    return;
                AddCollider(GatheredColliders, e, owner, local, collider, Physics::SphereShapeDef{shape.radius});
            });
        }

        // Gather box colliders
        {
            auto q = world.Query<ECS::Read<GameEngine::Components::Transform>,
                                 ECS::Read<GameEngine::Components::PhysicsCollider>,
                                 ECS::Read<GameEngine::Components::BoxColliderShape>,
                                 ECS::Optional<GameEngine::Components::PhysicsColliderOwner>>();
            q.Each([this](ECS::EntityHandle e,
                          const GameEngine::Components::Transform& local,
                          const GameEngine::Components::PhysicsCollider& collider,
                          const GameEngine::Components::BoxColliderShape& shape,
                          const GameEngine::Components::PhysicsColliderOwner* owner) {
                if (!BuildsBodyOf(e, owner))
                    return;
                const Physics::Vector3 halfExtents(shape.halfExtentsX, shape.halfExtentsY, shape.halfExtentsZ);
                AddCollider(GatheredColliders, e, owner, local, collider, Physics::BoxShapeDef{halfExtents});
            });
        }

        // Gather capsule colliders
        {
            auto q = world.Query<ECS::Read<GameEngine::Components::Transform>,
                                 ECS::Read<GameEngine::Components::PhysicsCollider>,
                                 ECS::Read<GameEngine::Components::CapsuleColliderShape>,
                                 ECS::Optional<GameEngine::Components::PhysicsColliderOwner>>();
            q.Each([this](ECS::EntityHandle e,
                          const GameEngine::Components::Transform& local,
                          const GameEngine::Components::PhysicsCollider& collider,
                          const GameEngine::Components::CapsuleColliderShape& shape,
                          const GameEngine::Components::PhysicsColliderOwner* owner) {
                if (!BuildsBodyOf(e, owner))
                    return;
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
                AddCollider(GatheredColliders, e, owner, local, collider,
                            Physics::CapsuleShapeDef{shape.radius, shape.halfHeight, axis});
            });
        }

        // Gather plane colliders
        {
            auto q = world.Query<ECS::Read<GameEngine::Components::Transform>,
                                 ECS::Read<GameEngine::Components::PhysicsCollider>,
                                 ECS::Read<GameEngine::Components::PlaneColliderShape>,
                                 ECS::Optional<GameEngine::Components::PhysicsColliderOwner>>();
            q.Each([this](ECS::EntityHandle e,
                          const GameEngine::Components::Transform& local,
                          const GameEngine::Components::PhysicsCollider& collider,
                          const GameEngine::Components::PlaneColliderShape& shape,
                          const GameEngine::Components::PhysicsColliderOwner* owner) {
                if (!BuildsBodyOf(e, owner))
                    return;
                AddCollider(GatheredColliders, e, owner, local, collider,
                            Physics::PlaneShapeDef{
                                Physics::Vector3(shape.normalX, shape.normalY, shape.normalZ),
                                shape.d,
                                shape.halfExtent,
                            });
            });
        }
    }

    // Gathers every collider of the bodies to build. A heightfield or a mesh follows the simple shapes of its body.
    // The stable sort by body keeps the colliders of one body in gather order.
    void GatherColliders(ECS::World& world)
    {
        GE_CPU_PROFILE_SCOPE("Physics.InitGatherColliders");
        GatherSimpleColliders(world);
        for (BuiltCollider& bc : HeightFieldColliders)
            GatheredColliders.push_back(std::move(bc));
        for (BuiltCollider& bc : MeshColliders)
            GatheredColliders.push_back(std::move(bc));
        std::ranges::stable_sort(GatheredColliders, {}, &BuiltCollider::Owner);
    }

    // Builds each body to build that has a collider. The write grant marks its chunk only, so the next pass reads it
    // again and tries a body that the backend refused. Adds each kinematic body that its Transforms placed to
    // `kinematicBodiesAtTransforms`.
    void BuildBodies(ECS::World& world, Physics::PhysicsWorld& physicsWorld, bool isStepPass,
                     std::vector<ECS::EntityHandle>& kinematicBodiesAtTransforms)
    {
        GE_CPU_PROFILE_SCOPE("Physics.InitBuildBodies");
        for (const ECS::EntityHandle entity : BodiesToBuild)
        {
            const std::span<const BuiltCollider> colliders =
                std::ranges::equal_range(GatheredColliders, entity, {}, &BuiltCollider::Owner);
            if (colliders.empty())
            {
                BodiesWithoutCollider.push_back(entity);
                continue;
            }
            const auto& worldTransform = *world.GetComponent<GameEngine::Components::WorldTransform>(entity);
            auto& body = *world.GetComponentForWrite<GameEngine::Components::PhysicsBody>(entity);
            const bool placedByTransforms =
                IsPlacedByTransforms(world, physicsWorld, entity, worldTransform, body, isStepPass);
            BuildBodyFromColliders(world, physicsWorld, colliders, entity, worldTransform, placedByTransforms, body);
            if (!body.initialized)
                continue;
            const bool isKinematic = body.motionType == Physics::MotionType::Kinematic;
            if (isKinematic && placedByTransforms)
                kinematicBodiesAtTransforms.push_back(entity);
            MarkKinematicBody(world, entity, isKinematic);
        }
        std::sort(BodiesWithoutCollider.begin(), BodiesWithoutCollider.end());
    }

    uint64 WorldId = 0;
    uint64 PhysicsWorldGeneration = 0;
    uint64 WorldResetGeneration = 0;
    // One heightfield build per collider entity on CoalescedJobs.
    // The world's job pool outlives this scratch: AbortAll cancels through it.
    HeightFieldBuildJobs HeightFieldBuilds;
    FlatMap<ECS::EntityHandle, BuiltHeightField> LandedHeightFields;
    FlatMap<ECS::EntityHandle, ActiveHeightFieldBuild> ActiveHeightFields;
    // The bodies this pass builds, in query order, and the same bodies sorted for the collider gathers.
    std::vector<ECS::EntityHandle> BodiesToBuild;
    std::vector<ECS::EntityHandle> SortedBodiesToBuild;
    // The colliders of the bodies this pass builds, sorted by body once every gather has run.
    std::vector<BuiltCollider> GatheredColliders;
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
    // One collider row of each chunk whose shape one gather changed; each gather stamps its own list.
    std::vector<ECS::EntityHandle> ShapeChunks;
    // Every body with a pose. A body becomes unbuilt only by a write to its PhysicsBody (a new row, an edit, a release,
    // a build that the backend refused), so the gate shows every unbuilt body that BodiesWithoutCollider does not hold.
    ECS::Query<ECS::Read<GameEngine::Components::WorldTransform>, ECS::Read<GameEngine::Components::PhysicsBody>> Bodies;
    ECS::ChangeGate ChangedBodiesGate;
    // Bodies that no pass has found a collider for, sorted by id, with the structural version
    // and the column write gate at the start of the last pass. A body the backend refused is not
    // here: a WorldTransform or shape edit can fix it, so it is retried every frame.
    std::vector<ECS::EntityHandle> BodiesWithoutCollider;
    std::size_t BodiesWithoutColliderStructuralVersion = 0;
    ECS::ChangeGate BodiesWithoutColliderGate;
    // The physics world's body count at the end of the last update.
    uint32 BodyCountAfterUpdate = 0;
    // The structural version at the last release in a step; no version before the first one.
    std::size_t ReleasedStructuralVersion = std::numeric_limits<std::size_t>::max();
    ColliderOwnerQuery ColliderOwners;
};

PhysicsInitSystem::PhysicsInitSystem() = default;
PhysicsInitSystem::~PhysicsInitSystem() = default;

// Empties the events of the last frame, so a frame with no step gives a Frame reader no old event. The events of the
// last step stay for the next step. It writes only a buffer that holds events.
static void ClearFrameEvents(ECS::World& world)
{
    using GameEngine::Components::PhysicsContactEventsBuffer;
    using GameEngine::Components::PhysicsTriggerEventsBuffer;

    world.Query<ECS::Read<PhysicsContactEventsBuffer>, ECS::Read<PhysicsTriggerEventsBuffer>>().Each(
        [&world](ECS::EntityHandle entity, const PhysicsContactEventsBuffer& contacts,
                 const PhysicsTriggerEventsBuffer& triggers)
        {
            if (contacts.count != 0u)
                world.GetComponentForWrite<PhysicsContactEventsBuffer>(entity)->ClearFrame();
            if (triggers.count != 0u)
                world.GetComponentForWrite<PhysicsTriggerEventsBuffer>(entity)->ClearFrame();
        });
}

void PhysicsInitSystem::ReleaseDisabledBodies(ECS::World& world)
{
    const uint64 worldId = world.GetWorldId();
    const uint64 swapGeneration = world.GetLifecycleSwapGeneration();
    // A missed window (the system was paused while the engine kept swapping)
    // lost its transitions: sweep every body and character that is off and still holds backend state.
    if (m_SwapGuard.ConsumeAndCheckMissed(worldId, swapGeneration))
    {
        ReleaseAllThatIsOff(world);
        return;
    }

    for (ECS::EntityHandle e : world.GetDisabled<GameEngine::Components::PhysicsBody>())
    {
        if (const auto* body = world.GetComponent<GameEngine::Components::PhysicsBody>(e))
            ReleaseBodyThatIsOff(world, e, *body);
    }

    for (ECS::EntityHandle e : world.GetDisabled<GameEngine::Components::CharacterController>())
    {
        if (const auto* cc = world.GetComponent<GameEngine::Components::CharacterController>(e))
            ReleaseCharacterThatIsOff(world, e, *cc);
    }
}

void PhysicsInitSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    InitializeBodies(world, /*isStepPass=*/false);
}

std::span<const ECS::EntityHandle> PhysicsInitSystem::InitializePendingStepBodies(ECS::World& world)
{
    InitializeBodies(world, /*isStepPass=*/true);
    return m_KinematicBodiesAtTransforms;
}

void PhysicsInitSystem::InitializeBodies(ECS::World& world, bool isStepPass)
{
    m_KinematicBodiesAtTransforms.clear();
    auto* pw = PhysicsWorldService::TryGet();
    if (!pw)
    {
        m_Scratch.reset();
        return;
    }

    // The events of the frame, the lifecycle window and the frame's characters belong to the frame: a step keeps the
    // events of the steps before it, and above the step rate, several windows pass between two steps.
    if (!isStepPass)
    {
        GE_CPU_PROFILE_SCOPE("Physics.InitFrameStart");
        ClearFrameEvents(world);
        ReleaseDisabledBodies(world);
        SyncCharacterControllers(world, *pw, /*recreateExistingOnly=*/true);
    }

    const uint64 physicsWorldGeneration = PhysicsWorldService::GetWorldGeneration();
    const uint64 worldResetGeneration = world.GetLifecycleResetGeneration();
    if (!m_Scratch || m_Scratch->WorldId != world.GetWorldId() ||
        m_Scratch->PhysicsWorldGeneration != physicsWorldGeneration ||
        m_Scratch->WorldResetGeneration != worldResetGeneration)
        m_Scratch = std::make_unique<WorldScratch>(world, physicsWorldGeneration, worldResetGeneration);
    auto& heightFieldBuilds = m_Scratch->HeightFieldBuilds;
    auto& landedHeightFields = m_Scratch->LandedHeightFields;
    auto& activeHeightFields = m_Scratch->ActiveHeightFields;
    auto& rebuildWakes = m_Scratch->RebuildWakes;

    // Entry samples (ChangeGate contract): a write or structural change made while this frame
    // runs is seen by the next one.
    const std::size_t structuralVersion = world.GetStructuralChangeVersion();
    const uint64 columnVersion = world.GetGlobalSystemVersion();

    // What a step turned off leaves the physics world before the next solve, so the number of steps in a frame does not
    // decide how long it collides. Each switch changes the structural version, so a world at rest pays one compare.
    if (isStepPass && std::exchange(m_Scratch->ReleasedStructuralVersion, structuralVersion) != structuralVersion)
    {
        GE_CPU_PROFILE_SCOPE("Physics.InitReleaseOff");
        ReleaseAllThatIsOff(world);
    }

    // Frame updates own async heightfield builds so step-pass body creation never duplicates pool jobs.
    if (!isStepPass)
    {
        GE_CPU_PROFILE_SCOPE("Physics.InitHeightFields");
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
                                                ECS::Read<GameEngine::Components::HeightFieldColliderShape>,
                                                ECS::Read<GameEngine::Components::PhysicsBody>,
                                                ECS::Optional<GameEngine::Components::PhysicsColliderOwner>>();
            scratch.ShapeChunks.clear();
            // Disabled colliders, shapes or bodies are skipped so re-enabling rebuilds from current data.
            heightFieldQuery.BatchEach([&scratch, pw, pool, provider](
                                           const ECS::EntityHandle* entities,
                                           const GameEngine::Components::Transform* locals,
                                           const GameEngine::Components::WorldTransform* worldTransforms,
                                           const GameEngine::Components::PhysicsCollider* colliders,
                                           const GameEngine::Components::HeightFieldColliderShape* shapes,
                                           const GameEngine::Components::PhysicsBody* bodies,
                                           const GameEngine::Components::PhysicsColliderOwner* owners,
                                           std::size_t count) {
                // Any row of a chunk stands for the chunk in the batch stamp.
                if (scratch.GatherHeightFieldChunk(*pw, pool, provider, entities, locals, worldTransforms, colliders,
                                                   shapes, bodies, owners, count))
                    scratch.ShapeChunks.push_back(entities[0]);
            });
            world.StampComponentWriteBatch(scratch.ShapeChunks.data(), scratch.ShapeChunks.size(),
                                           ECS::GetComponentTypeId<GameEngine::Components::HeightFieldColliderShape>());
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
    }

    m_Scratch->GatherMeshColliders(world, *pw);

    const uint32 bodiesChecked = m_Scratch->FindBodiesToBuild(*pw, structuralVersion, columnVersion);
    if (!m_Scratch->BodiesToBuild.empty())
    {
        m_Scratch->GatherColliders(world);
        m_Scratch->BuildBodies(world, *pw, isStepPass, m_KinematicBodiesAtTransforms);
    }

    // Settle the dynamic bodies over every heightfield footprint that was rebuilt this frame (the
    // bodies now exist again, so the wake sticks): a body the new surface buried moves on top of it.
    for (const RebuildWake& wake : rebuildWakes)
    {
        GE_CPU_PROFILE_SCOPE("Physics.InitSettleBodies");
        const auto* wt = world.GetComponent<GameEngine::Components::WorldTransform>(wake.Collider);
        const auto* shape = world.GetComponent<GameEngine::Components::HeightFieldColliderShape>(wake.Collider);
        if (wt && shape)
            SettleBodiesOnHeightField(*pw, *wt, *shape, wake.Samples, wake.SampleCount, wake.Box);
        else
            pw->ActivateBodiesInAABB(wake.Box);
    }

    m_Scratch->BodyCountAfterUpdate = pw->GetBodyCount();
    ReportInitReads(bodiesChecked, static_cast<uint32>(m_Scratch->GatheredColliders.size()), isStepPass);
    m_Scratch->GatheredColliders.clear();
    m_Scratch->HeightFieldColliders.clear();
    m_Scratch->MeshColliders.clear();
    m_Scratch->RebuildBodies.Clear();
    rebuildWakes.clear();
}

} // namespace GameEngine::PhysicsECS
