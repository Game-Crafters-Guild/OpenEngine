#include "NavigationSourceCollector.h"

#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "JobSystem/ParallelAlgorithms.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/VectorOps.h"
#include "Memory/ScratchScope.h"
#include "Components/Navigation/NavigationAgent.h"
#include "Components/Navigation/NavigationSource.h"
#include "Components/Navigation/NavigationSurface.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/CapsuleColliderShape.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Components/PhysicsColliderOwner.h"
#include "PhysicsECS/Components/PlaneColliderShape.h"
#include "PhysicsECS/Components/SphereColliderShape.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <limits>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <unordered_set>
#include <vector>

namespace GameEngine::PathfindingECS
{

namespace
{

using Components::NavigationSourcePolicy;
using Navigation::BakeSource;
using Navigation::BakeSourceKind;

// Facets of the low-poly sphere and capsule a round collider is baked as: the voxelization is no
// finer than a cell, so more facets change nothing.
constexpr uint32 kRoundSegments = 12;
constexpr uint32 kRoundRings = 6;

// Collects the vertices and triangles of one collider shape, in the collider's own space.
class ShapeWriter
{
  public:
    explicit ShapeWriter(NavigationTriangles& shape)
        : m_Shape(shape)
    {
    }

    // Returns the vertex's index.
    uint32 AddVertex(const Mathematics::Vector3& local)
    {
        m_Shape.Vertices.insert(m_Shape.Vertices.end(), {local.x, local.y, local.z});
        return m_Shape.VertexCount() - 1;
    }

    void AddTriangle(uint32 a, uint32 b, uint32 c) { m_Shape.Indices.insert(m_Shape.Indices.end(), {a, b, c}); }

    void AddQuad(uint32 a, uint32 b, uint32 c, uint32 d)
    {
        AddTriangle(a, b, c);
        AddTriangle(a, c, d);
    }

  private:
    NavigationTriangles& m_Shape;
};

NavigationTriangles BoxShape(const Components::BoxColliderShape& box)
{
    NavigationTriangles shape;
    ShapeWriter writer(shape);
    const float32 hx = box.halfExtentsX, hy = box.halfExtentsY, hz = box.halfExtentsZ;
    for (uint32 corner = 0; corner < 8; ++corner)
        writer.AddVertex(
            Mathematics::Vector3((corner & 1) ? hx : -hx, (corner & 2) ? hy : -hy, (corner & 4) ? hz : -hz));
    // Faces wound outward by Recast's convention (rcMarkWalkableTriangles), so the top is walkable:
    // -X, +X, -Y, +Y, -Z, +Z.
    writer.AddQuad(0, 4, 6, 2);
    writer.AddQuad(1, 3, 7, 5);
    writer.AddQuad(0, 1, 5, 4);
    writer.AddQuad(2, 6, 7, 3);
    writer.AddQuad(0, 2, 3, 1);
    writer.AddQuad(4, 5, 7, 6);
    return shape;
}

// A capsule of `halfHeight` cylinder half length along local `axis` (0 = X, 1 = Y, 2 = Z); a sphere
// is a capsule with no cylinder. Rings run from the bottom pole to the top pole.
NavigationTriangles RoundShape(float32 radius, float32 halfHeight, uint8 axis)
{
    NavigationTriangles shape;
    ShapeWriter writer(shape);
    const uint32 rings = kRoundRings * 2;
    for (uint32 ring = 0; ring <= rings; ++ring)
    {
        const float32 polar = Mathematics::Pi * static_cast<float32>(ring) / static_cast<float32>(rings);
        const float32 along = -std::cos(polar) * radius + (ring * 2 < rings ? -halfHeight : ring * 2 > rings ? halfHeight : 0.0f);
        const float32 ringRadius = std::sin(polar) * radius;
        for (uint32 segment = 0; segment < kRoundSegments; ++segment)
        {
            const float32 azimuth = 2.0f * Mathematics::Pi * static_cast<float32>(segment) / static_cast<float32>(kRoundSegments);
            const float32 u = std::cos(azimuth) * ringRadius;
            const float32 v = std::sin(azimuth) * ringRadius;
            switch (axis)
            {
            case 0: writer.AddVertex(Mathematics::Vector3(along, u, v)); break;
            case 2: writer.AddVertex(Mathematics::Vector3(u, v, along)); break;
            default: writer.AddVertex(Mathematics::Vector3(u, along, v)); break;
            }
        }
    }
    for (uint32 ring = 0; ring < rings; ++ring)
    {
        for (uint32 segment = 0; segment < kRoundSegments; ++segment)
        {
            const uint32 next = (segment + 1) % kRoundSegments;
            writer.AddQuad(ring * kRoundSegments + segment, ring * kRoundSegments + next,
                           (ring + 1) * kRoundSegments + next, (ring + 1) * kRoundSegments + segment);
        }
    }
    return shape;
}

// The plane's solid side lies below normal . x + d = 0; its walkable face is a square of
// halfExtent about the point on the plane nearest the body origin. Empty when the normal has no length.
NavigationTriangles PlaneShape(const Components::PlaneColliderShape& plane)
{
    NavigationTriangles shape;
    const float32 length = std::sqrt(plane.normalX * plane.normalX + plane.normalY * plane.normalY +
                                     plane.normalZ * plane.normalZ);
    if (!(length > 0.0f))
        return shape;
    const Mathematics::Vector3 normal = Mathematics::Vector3(plane.normalX, plane.normalY, plane.normalZ) / length;
    const Mathematics::Vector3 centre = normal * (-plane.d / length);
    // Two tangents: the axis least aligned with the normal, made orthogonal, then their cross.
    const Mathematics::Vector3 seed =
        std::abs(normal.x) > 0.9f ? Mathematics::Vector3(0.0f, 1.0f, 0.0f) : Mathematics::Vector3(1.0f, 0.0f, 0.0f);
    const Mathematics::Vector3 tangent = (seed - normal * Mathematics::Vector3::Dot(seed, normal)).Normalize();
    const Mathematics::Vector3 bitangent = Mathematics::Vector3::Cross(normal, tangent);

    ShapeWriter writer(shape);
    const float32 halfExtent = plane.halfExtent;
    for (const auto& [su, sv] : {std::pair{-1.0f, -1.0f}, std::pair{1.0f, -1.0f}, std::pair{1.0f, 1.0f},
                                 std::pair{-1.0f, 1.0f}})
    {
        const Mathematics::Vector3 corner = centre + (tangent * su + bitangent * sv) * halfExtent;
        writer.AddVertex(corner);
    }
    // Wound to face along the normal by Recast's convention (rcMarkWalkableTriangles), so a level
    // plane is walkable.
    writer.AddQuad(0, 1, 2, 3);
    return shape;
}

bool HasTriangle(const Mesh& mesh)
{
    return !mesh.Vertices.empty() && mesh.Indices.size() >= 3;
}

// The mesh's whole triangles: its indices up to the last full triple.
std::span<const uint32> WholeTriangles(const Mesh& mesh)
{
    return {mesh.Indices.data(), mesh.Indices.size() / 3 * 3};
}

// The mesh's positions and whole triangles in its own space; called only for a mesh with a triangle.
NavigationTriangles CopyMesh(const Mesh& mesh)
{
    NavigationTriangles copy;
    copy.Vertices.reserve(mesh.Vertices.size() * 3);
    for (const auto& vertex : mesh.Vertices)
        copy.Vertices.insert(copy.Vertices.end(), vertex.Position, vertex.Position + 3);
    const std::span<const uint32> indices = WholeTriangles(mesh);
    copy.Indices.assign(indices.begin(), indices.end());
    return copy;
}

uint32 VertexCountOf(const NavigationGeometrySources::SourceMesh& mesh)
{
    return mesh.InPlace ? static_cast<uint32>(mesh.InPlace->Vertices.size()) : mesh.Triangles.VertexCount();
}

std::span<const uint32> IndicesOf(const NavigationGeometrySources::SourceMesh& mesh)
{
    return mesh.InPlace ? WholeTriangles(*mesh.InPlace) : std::span<const uint32>(mesh.Triangles.Indices);
}

// Instances one chunk of the build transforms at least.
constexpr size_t kMinInstancesPerChunk = 64;

// The body a collider entity belongs to: its owner's when it has one, else itself.
ECS::EntityHandle BodyEntityOf(ECS::EntityHandle entity, const Components::PhysicsColliderOwner* owner)
{
    return owner && owner->body.IsValid() ? owner->body : entity;
}

bool IsStaticBody(const ECS::World& world, ECS::EntityHandle bodyEntity)
{
    const auto* body = world.GetComponent<Components::PhysicsBody>(bodyEntity);
    return body && body->motionType == Physics::MotionType::Static;
}

// A collider the bake reads: solid, on a Static body. NavigationSource does not apply to colliders.
bool IsBakedCollider(const ECS::World& world, ECS::EntityHandle entity, const Components::PhysicsCollider& collider,
                     const Components::PhysicsColliderOwner* owner)
{
    return !collider.isTrigger && IsStaticBody(world, BodyEntityOf(entity, owner));
}

BakeSource ColliderSource(ECS::EntityHandle entity)
{
    return {entity, BakeSourceKind::Collider, NavigationSourcePolicy::Auto};
}

// Records `shape`, in the collider's own space, as an instance at `pose`; nothing when it has no triangle.
void AddShape(NavigationGeometrySources& sources, NavigationTriangles shape, const Components::WorldTransform& pose,
              ECS::EntityHandle entity, bool solidVolume)
{
    if (shape.Indices.empty())
        return;
    NavigationGeometrySources::Instance instance;
    instance.Mesh = static_cast<uint32>(sources.Meshes.size());
    instance.Pose = pose;
    instance.Source = ColliderSource(entity);
    instance.SolidVolume = solidVolume;
    sources.Meshes.emplace_back().Triangles = std::move(shape);
    sources.Instances.push_back(instance);
}

void SnapshotColliders(ECS::World& world, NavigationGeometrySources& sources)
{
    using Components::PhysicsCollider;
    using Components::PhysicsColliderOwner;
    using Components::WorldTransform;

    world.Query<ECS::Read<WorldTransform>, ECS::Read<PhysicsCollider>, ECS::Read<Components::BoxColliderShape>,
                ECS::Optional<PhysicsColliderOwner>>()
        .Each([&](ECS::EntityHandle e, const WorldTransform& wt, const PhysicsCollider& collider,
                  const Components::BoxColliderShape& box, const PhysicsColliderOwner* owner) {
            if (IsBakedCollider(world, e, collider, owner))
                AddShape(sources, BoxShape(box), wt, e, true);
        });
    world.Query<ECS::Read<WorldTransform>, ECS::Read<PhysicsCollider>, ECS::Read<Components::SphereColliderShape>,
                ECS::Optional<PhysicsColliderOwner>>()
        .Each([&](ECS::EntityHandle e, const WorldTransform& wt, const PhysicsCollider& collider,
                  const Components::SphereColliderShape& sphere, const PhysicsColliderOwner* owner) {
            if (IsBakedCollider(world, e, collider, owner))
                AddShape(sources, RoundShape(sphere.radius, 0.0f, 1), wt, e, true);
        });
    world.Query<ECS::Read<WorldTransform>, ECS::Read<PhysicsCollider>, ECS::Read<Components::CapsuleColliderShape>,
                ECS::Optional<PhysicsColliderOwner>>()
        .Each([&](ECS::EntityHandle e, const WorldTransform& wt, const PhysicsCollider& collider,
                  const Components::CapsuleColliderShape& capsule, const PhysicsColliderOwner* owner) {
            if (IsBakedCollider(world, e, collider, owner))
                AddShape(sources, RoundShape(capsule.radius, capsule.halfHeight, capsule.axis), wt, e, true);
        });
    world.Query<ECS::Read<WorldTransform>, ECS::Read<PhysicsCollider>, ECS::Read<Components::PlaneColliderShape>,
                ECS::Optional<PhysicsColliderOwner>>()
        .Each([&](ECS::EntityHandle e, const WorldTransform& wt, const PhysicsCollider& collider,
                  const Components::PlaneColliderShape& plane, const PhysicsColliderOwner* owner) {
            if (IsBakedCollider(world, e, collider, owner))
                AddShape(sources, PlaneShape(plane), wt, e, false);
        });
}

// An entity that moves on its own: a navigation agent, or a physics body that is not Static.
bool MovesOnItsOwn(const ECS::World& world, ECS::EntityHandle entity)
{
    if (world.HasComponent<Components::NavigationAgent>(entity))
        return true;
    const auto* body = world.GetComponent<Components::PhysicsBody>(entity);
    return body && body->motionType != Physics::MotionType::Static;
}

// The policy that admits a mesh renderer into the bake (Auto or Include), or none when the bake
// leaves it out. The one rule the gathered geometry, its fitted bounds and the models a bake waits
// for all read. The policy is the NavigationSource on the mesh's entity, else on its nearest
// ancestor that has one, else Auto: prefab children and the submesh entities a model makes hang
// under the entity that authored it. Exclude leaves the mesh out. Include admits it unless an
// entity between the mesh and the Include's entity moves on its own. Auto admits it unless any
// entity from the mesh to the root moves on its own. A renderer with no model is baked only from
// the CPU copy that its generated mesh keeps.
std::optional<NavigationSourcePolicy> MeshRendererAdmission(ECS::World& world, ECS::EntityHandle e)
{
    bool authored = false;
    ECS::EntityHandle current = e;
    for (size_t step = 0; step < Components::kMaxHierarchyDepth && current.IsValid(); ++step)
    {
        const auto* source = authored ? nullptr : world.GetComponent<Components::NavigationSource>(current);
        if (source && source->Policy == NavigationSourcePolicy::Exclude)
            return std::nullopt;
        if (source && source->Policy == NavigationSourcePolicy::Include)
            return NavigationSourcePolicy::Include;
        authored = authored || source;
        // Below an Include, or anywhere under Auto, an entity that moves takes the mesh with it.
        if (MovesOnItsOwn(world, current))
            return std::nullopt;
        const auto* parent = world.GetComponent<Components::Parent>(current);
        if (!parent)
            break;
        current = parent->Entity;
    }
    return NavigationSourcePolicy::Auto;
}

// The kept CPU copies of the generated meshes that renderers with no model draw, by mesh handle.
using GeneratedMeshes = FlatMap<uint64, std::shared_ptr<const Mesh>>;

// A renderer with no model draws a mesh the engine generated. Only an entry that keeps its CPU copy
// is a source (a spline chunk): an HLOD proxy keeps none, and it stands for member meshes that the
// bake reads already.
bool IsGeneratedNavigationMesh(const Rendering::MeshGPUEntry* entry)
{
    return entry && entry->cpuMesh;
}

// Another system of the wave can register or unregister a mesh during the gather. The TableScope
// holds those writers off only while the lookups copy the owners, never across the ECS walk; the
// copied owners keep each mesh alive after it. A retired chunk's handle finds no entry.
GeneratedMeshes SnapshotGeneratedMeshes(ECS::World& world, const Rendering::MeshGPURegistry* registry)
{
    GeneratedMeshes meshes;
    if (!registry)
        return meshes;
    std::vector<Components::MeshRenderer> generatedRenderers;
    world.Query<ECS::Read<Components::MeshRenderer>>().Each([&](const Components::MeshRenderer& renderer) {
        if (renderer.modelAssetGuid.IsNull() && renderer.meshGpuHandleId != 0u)
            generatedRenderers.push_back(renderer);
    });
    const Rendering::MeshGPURegistry::TableScope scope(*registry);
    for (const Components::MeshRenderer& renderer : generatedRenderers)
    {
        const Rendering::MeshGPUEntry* entry = Engine::Renderer::FindRendererMeshEntry(*registry, renderer);
        if (IsGeneratedNavigationMesh(entry))
            meshes.InsertOrAssign(renderer.meshGpuHandleId, entry->cpuMesh);
    }
    return meshes;
}

// Records each admitted mesh renderer as an instance of the mesh it shows. The first time a mesh is seen, a
// model's mesh is copied, and a generated mesh or a primitive is referenced for the build to read in place.
class MeshInstanceWriter
{
  public:
    MeshInstanceWriter(NavigationGeometrySources& sources, AssetManager* assets, const GeneratedMeshes& generated)
        : m_Sources(sources), m_Assets(assets), m_Generated(generated)
    {
    }

    // Records the submesh the renderer on `e` shows, at its WorldTransform, which already places the
    // submesh's node; nothing when the renderer is not admitted or its model is not resident.
    void AddRenderer(ECS::World& world, ECS::EntityHandle e, const Components::MeshRenderer& renderer,
                     const Components::WorldTransform& wt)
    {
        const std::optional<NavigationSourcePolicy> admission = MeshRendererAdmission(world, e);
        if (!admission)
            return;
        const BakeSource source{e, BakeSourceKind::Mesh, *admission};

        if (renderer.modelAssetGuid.IsNull())
        {
            if (const auto* mesh = m_Generated.Find(renderer.meshGpuHandleId))
                Add(MeshIndexOf(**mesh, *mesh, MeshRead::InPlace), wt, source);
            return;
        }
        const GUID guid = renderer.modelAssetGuid.ToGuid();
        if (Engine::Renderer::PrimitiveGenerator::IsPrimitive(guid))
        {
            Add(PrimitiveIndexOf(guid), wt, source);
            return;
        }
        if (!m_Assets)
            return;
        const auto asset = m_Assets->GetAsset(guid);
        if (!asset || !asset->IsLoaded() || asset->GetType() != AssetType::Model)
            return;
        const auto& model = static_cast<const ModelAsset&>(*asset);
        if (model.GetMeshCount() == 0)
            return;
        const uint32 submesh = Engine::Renderer::ResolveSubmeshIndex(guid, model, renderer);
        if (submesh < model.GetMeshCount())
            Add(MeshIndexOf(model.GetMesh(submesh), nullptr, MeshRead::Copied), wt, source);
    }

  private:
    // How the build reads a mesh. A reload replaces a model's meshes on the main thread, so the snapshot
    // copies them. A generated mesh or a primitive does not change while it is referenced.
    enum class MeshRead : uint8
    {
        Copied,
        InPlace,
    };

    // The index of a mesh with no triangle: no instance of it is recorded.
    static constexpr uint32 kNoMesh = std::numeric_limits<uint32>::max();

    // The index of `mesh` in the snapshot's mesh list, added the first time its address is seen. A model's
    // submesh, a generated mesh and a primitive stay at one address while the snapshot runs. `owner` keeps a
    // generated mesh alive for the build.
    uint32 MeshIndexOf(const Mesh& mesh, std::shared_ptr<const Mesh> owner, MeshRead read)
    {
        if (const uint32* known = m_MeshIndices.Find(&mesh))
            return *known;
        uint32 meshIndex = kNoMesh;
        if (HasTriangle(mesh))
        {
            meshIndex = static_cast<uint32>(m_Sources.Meshes.size());
            NavigationGeometrySources::SourceMesh& added = m_Sources.Meshes.emplace_back();
            if (read == MeshRead::Copied)
                added.Triangles = CopyMesh(mesh);
            else
                added.InPlace = &mesh;
            added.Owner = std::move(owner);
        }
        m_MeshIndices.InsertOrAssign(&mesh, meshIndex);
        return meshIndex;
    }

    // A primitive's mesh is kept for the process (CachedMeshByGuid): the lookup runs once per snapshot.
    uint32 PrimitiveIndexOf(const GUID& guid)
    {
        if (const uint32* known = m_PrimitiveIndices.Find(guid))
            return *known;
        const Mesh* mesh = Engine::Renderer::PrimitiveGenerator::CachedMeshByGuid(guid);
        const uint32 meshIndex = mesh ? MeshIndexOf(*mesh, nullptr, MeshRead::InPlace) : kNoMesh;
        m_PrimitiveIndices.InsertOrAssign(guid, meshIndex);
        return meshIndex;
    }

    void Add(uint32 meshIndex, const Components::WorldTransform& pose, const BakeSource& source)
    {
        if (meshIndex == kNoMesh)
            return;
        NavigationGeometrySources::Instance instance;
        instance.Mesh = meshIndex;
        instance.Pose = pose;
        instance.Source = source;
        m_Sources.Instances.push_back(instance);
    }

    NavigationGeometrySources& m_Sources;
    AssetManager* m_Assets;
    const GeneratedMeshes& m_Generated;
    // Each distinct mesh, by address, to its index in the snapshot's mesh list.
    FlatMap<const void*, uint32> m_MeshIndices;
    // Each primitive, by GUID, to its index in the snapshot's mesh list.
    FlatMap<GUID, uint32> m_PrimitiveIndices;
};

// Each MeshRenderer entity contributes its own submesh once.
void SnapshotMeshRenderers(ECS::World& world, const Rendering::MeshGPURegistry* registry,
                           NavigationGeometrySources& sources)
{
    const GeneratedMeshes generated = SnapshotGeneratedMeshes(world, registry);
    MeshInstanceWriter writer(sources, EngineCore::GetInstance().TryGetAssetManager(), generated);
    world.Query<ECS::Read<Components::MeshRenderer>, ECS::Read<Components::WorldTransform>>().Each(
        [&world, &writer](ECS::EntityHandle e, const Components::MeshRenderer& renderer,
                          const Components::WorldTransform& wt) { writer.AddRenderer(world, e, renderer, wt); });
}

// Where BuildNavigationStaticGeometry writes each instance: its first vertex float and first index
// in the geometry's arrays, as appending the instances one by one would place them.
struct InstancePlacement
{
    std::vector<size_t> FirstVertex;
    std::vector<size_t> FirstIndex;
};

// Writes the local position `local` moved into the frame to `out`, advances `out` past it, and grows `bounds`.
// Positions are three floats here because both sources store them so: Vertex::Position and NavigationTriangles.
void WritePoint(const Mathematics::Matrix4x4& toFrame, const float32* local, float32*& out, Mathematics::AABB& bounds)
{
    const Mathematics::Vector3 point = toFrame.TransformPoint({local[0], local[1], local[2]});
    out[0] = point.x;
    out[1] = point.y;
    out[2] = point.z;
    out += 3;
    bounds.Expand(point);
}

// Writes the instances [begin, end) of `sources` into `geometry` at `placement`, each vertex its offset
// from the geometry's origin, and each one's box into `bounds`.
void TransformInstances(const NavigationGeometrySources& sources, const InstancePlacement& placement, size_t begin,
                        size_t end, NavigationStaticGeometry& geometry, std::vector<Mathematics::AABB>& bounds)
{
    for (size_t instanceIndex = begin; instanceIndex < end; ++instanceIndex)
    {
        const NavigationGeometrySources::Instance& instance = sources.Instances[instanceIndex];
        const NavigationGeometrySources::SourceMesh& mesh = sources.Meshes[instance.Mesh];
        // The one narrowing of the source's position: its offset from the frame, subtracted in double.
        const Mathematics::Matrix4x4 toFrame = instance.Pose.ToMatrix4x4(instance.Pose.GetPosition() - geometry.Origin);
        float32* out = &geometry.Triangles.Vertices[placement.FirstVertex[instanceIndex]];
        if (mesh.InPlace)
            for (const auto& vertex : mesh.InPlace->Vertices)
                WritePoint(toFrame, vertex.Position, out, bounds[instanceIndex]);
        else
            for (size_t first = 0; first < mesh.Triangles.Vertices.size(); first += 3)
                WritePoint(toFrame, &mesh.Triangles.Vertices[first], out, bounds[instanceIndex]);
        const uint32 baseVertex = static_cast<uint32>(placement.FirstVertex[instanceIndex] / 3);
        uint32* index = &geometry.Triangles.Indices[placement.FirstIndex[instanceIndex]];
        for (const uint32 local : IndicesOf(mesh))
            *index++ = baseVertex + local;
    }
}

// Adds one axis of a box from `low` to `high`, offsets from a planet's center, to the squared distances from
// the center to the box's nearest point and to its farthest point.
void AddAxisDistances(float64 low, float64 high, float64& nearestSquared, float64& farthestSquared)
{
    const float64 nearest = std::clamp(0.0, low, high);
    const float64 farthest = std::max(std::abs(low), std::abs(high));
    nearestSquared += nearest * nearest;
    farthestSquared += farthest * farthest;
}

// The remap entry of a vertex that the item's indices have not read yet.
constexpr uint32 kUnmappedVertex = std::numeric_limits<uint32>::max();

// The vertices from the lowest to the highest that a run of indices reads.
struct VertexRun
{
    uint32 First = 0;
    uint32 Count = 0;
};

VertexRun ReadVertexRun(std::span<const uint32> indices)
{
    if (indices.empty())
        return {};
    const auto [lowest, highest] = std::ranges::minmax(indices);
    return {lowest, highest - lowest + 1};
}

std::span<const uint32> ItemIndices(const NavigationTriangles& triangles, const NavigationStaticGeometry::Item& item)
{
    return {triangles.Indices.data() + item.FirstIndex, item.IndexCount};
}

// Spatial grid bounds: target cell density (cells per item), total grid cap (cells), per-axis
// grid cap (cells), and maximum cell footprint per item before routing to LargeItems (cells).
constexpr uint32 kSpatialIndexCellsPerItem = 4;
constexpr uint32 kMaxSpatialIndexCells = 16384;
constexpr uint32 kMaxSpatialIndexSide = 256;
constexpr uint32 kLargeItemCellLimit = 64;

uint32 SpatialCellIndex(float32 coordinate, float32 origin, float32 inverseCellSize, uint32 cellCount)
{
    if (cellCount <= 1 || !(inverseCellSize > 0.0f))
        return 0;
    const float32 scaled = std::floor((coordinate - origin) * inverseCellSize);
    if (!(scaled > 0.0f))
        return 0;
    const float32 lastCell = static_cast<float32>(cellCount - 1);
    return static_cast<uint32>(std::min(scaled, lastCell));
}

// True when `box` touches the XZ rectangle. An empty box has its minimum above every value, so it touches nothing.
bool BoxOverlapsXZ(const Mathematics::AABB& box, float32 minX, float32 minZ, float32 maxX, float32 maxZ)
{
    return box.min.x <= maxX && box.max.x >= minX && box.min.z <= maxZ && box.max.z >= minZ;
}

// The world box of `geometry`'s triangles; empty with no triangle.
NavigationBounds BoundsOfGeometry(const NavigationStaticGeometry& geometry)
{
    NavigationBounds bounds;
    if (geometry.Bounds.IsEmpty())
        return bounds;
    bounds.Include(geometry.Origin + geometry.Bounds.min);
    bounds.Include(geometry.Origin + geometry.Bounds.max);
    return bounds;
}

std::atomic<void (*)(BakeHookPoint)> s_BakeHookForTests{nullptr};

} // namespace

NavigationStaticGeometry::SpatialIndex::CellRange NavigationStaticGeometry::SpatialIndex::CellRangeFor(
    float32 minX, float32 minZ, float32 maxX, float32 maxZ) const
{
    return {
        SpatialCellIndex(minX, OriginX, InverseCellSizeX, CellsX),
        SpatialCellIndex(maxX, OriginX, InverseCellSizeX, CellsX),
        SpatialCellIndex(minZ, OriginZ, InverseCellSizeZ, CellsZ),
        SpatialCellIndex(maxZ, OriginZ, InverseCellSizeZ, CellsZ),
    };
}

thread_local NavigationStaticGeometry::QueryCounters* NavigationStaticGeometry::s_QueryCounters = nullptr;

void NavigationStaticGeometry::SetQueryCounters(QueryCounters* counters)
{
    s_QueryCounters = counters;
}

void NavigationStaticGeometry::BuildSpatialIndex()
{
    m_SpatialIndex = {};
    m_SpatialIndex.IndexedItemCount = Items.size();
    if (Items.empty() || Bounds.IsEmpty())
        return;

    const float32 spanX = Bounds.max.x - Bounds.min.x;
    const float32 spanZ = Bounds.max.z - Bounds.min.z;
    const float64 targetCells =
        std::clamp(static_cast<float64>(Items.size()) * static_cast<float64>(kSpatialIndexCellsPerItem), 1.0,
                   static_cast<float64>(kMaxSpatialIndexCells));
    uint32 cellsX = 1;
    uint32 cellsZ = 1;
    if (spanX > 0.0f && spanZ > 0.0f)
    {
        const float64 aspect = static_cast<float64>(spanX) / static_cast<float64>(spanZ);
        cellsX = std::clamp(static_cast<uint32>(std::lround(std::sqrt(targetCells * aspect))), 1u,
                            kMaxSpatialIndexSide);
        cellsZ = std::clamp(static_cast<uint32>(std::lround(std::sqrt(targetCells / aspect))), 1u,
                            kMaxSpatialIndexSide);
        if (static_cast<uint64>(cellsX) * cellsZ > kMaxSpatialIndexCells)
            cellsZ = std::max(1u, kMaxSpatialIndexCells / cellsX);
    }
    else if (spanX > 0.0f)
    {
        cellsX = std::clamp(static_cast<uint32>(Items.size()), 1u, kMaxSpatialIndexSide);
    }
    else if (spanZ > 0.0f)
    {
        cellsZ = std::clamp(static_cast<uint32>(Items.size()), 1u, kMaxSpatialIndexSide);
    }

    m_SpatialIndex.OriginX = Bounds.min.x;
    m_SpatialIndex.OriginZ = Bounds.min.z;
    m_SpatialIndex.CellsX = cellsX;
    m_SpatialIndex.CellsZ = cellsZ;
    m_SpatialIndex.InverseCellSizeX = spanX > 0.0f ? static_cast<float32>(cellsX) / spanX : 0.0f;
    m_SpatialIndex.InverseCellSizeZ = spanZ > 0.0f ? static_cast<float32>(cellsZ) / spanZ : 0.0f;

    const uint32 cellCount = cellsX * cellsZ;
    std::vector<uint32> cellCounts(cellCount, 0u);
    for (uint32 itemIndex = 0; itemIndex < static_cast<uint32>(Items.size()); ++itemIndex)
    {
        const Item& item = Items[itemIndex];
        if (item.Bounds.IsEmpty())
            continue;
        const SpatialIndex::CellRange range =
            m_SpatialIndex.CellRangeFor(item.Bounds.min.x, item.Bounds.min.z, item.Bounds.max.x, item.Bounds.max.z);
        if (range.CellCount() > kLargeItemCellLimit)
        {
            m_SpatialIndex.LargeItems.push_back(itemIndex);
            continue;
        }
        for (uint32 cellZ = range.FirstZ; cellZ <= range.LastZ; ++cellZ)
            for (uint32 cellX = range.FirstX; cellX <= range.LastX; ++cellX)
                ++cellCounts[cellZ * cellsX + cellX];
    }

    m_SpatialIndex.CellOffsets.resize(static_cast<size_t>(cellCount) + 1u);
    uint32 totalEntries = 0;
    for (uint32 cell = 0; cell < cellCount; ++cell)
    {
        m_SpatialIndex.CellOffsets[cell] = totalEntries;
        totalEntries += cellCounts[cell];
        cellCounts[cell] = m_SpatialIndex.CellOffsets[cell];
    }
    m_SpatialIndex.CellOffsets[cellCount] = totalEntries;
    m_SpatialIndex.CellItems.resize(totalEntries);

    for (uint32 itemIndex = 0; itemIndex < static_cast<uint32>(Items.size()); ++itemIndex)
    {
        const Item& item = Items[itemIndex];
        if (item.Bounds.IsEmpty())
            continue;
        const SpatialIndex::CellRange range =
            m_SpatialIndex.CellRangeFor(item.Bounds.min.x, item.Bounds.min.z, item.Bounds.max.x, item.Bounds.max.z);
        if (range.CellCount() > kLargeItemCellLimit)
            continue;
        for (uint32 cellZ = range.FirstZ; cellZ <= range.LastZ; ++cellZ)
            for (uint32 cellX = range.FirstX; cellX <= range.LastX; ++cellX)
                m_SpatialIndex.CellItems[cellCounts[cellZ * cellsX + cellX]++] = itemIndex;
    }
}

std::span<uint32> NavigationStaticGeometry::CollectOverlappingItems(float32 minX, float32 minZ, float32 maxX,
                                                                    float32 maxZ, Memory::ScratchScope& scratch) const
{
    if (Items.empty() || !BoxOverlapsXZ(Bounds, minX, minZ, maxX, maxZ))
        return {};

    const bool useIndex = m_SpatialIndex.CellsX > 0 && m_SpatialIndex.IndexedItemCount == Items.size() &&
                          minX <= maxX && minZ <= maxZ;
    if (!useIndex)
    {
        const std::span<uint32> overlapping = scratch.AllocateArrayForOverwrite<uint32>(Items.size());
        size_t matchCount = 0;
        for (uint32 itemIndex = 0; itemIndex < static_cast<uint32>(Items.size()); ++itemIndex)
        {
            if (Items[itemIndex].OverlapsXZ(minX, minZ, maxX, maxZ))
                overlapping[matchCount++] = itemIndex;
        }
        if (s_QueryCounters)
            s_QueryCounters->BoundsTests += Items.size();
        return overlapping.first(matchCount);
    }

    const SpatialIndex::CellRange range = m_SpatialIndex.CellRangeFor(minX, minZ, maxX, maxZ);

    size_t rawCandidateCount = m_SpatialIndex.LargeItems.size();
    for (uint32 cellZ = range.FirstZ; cellZ <= range.LastZ; ++cellZ)
    {
        const uint32 rowBase = cellZ * m_SpatialIndex.CellsX;
        rawCandidateCount +=
            m_SpatialIndex.CellOffsets[rowBase + range.LastX + 1] - m_SpatialIndex.CellOffsets[rowBase + range.FirstX];
    }
    if (rawCandidateCount == 0)
        return {};

    std::span<uint32> candidates = scratch.AllocateArrayForOverwrite<uint32>(rawCandidateCount);
    size_t writeOffset = 0;
    if (!m_SpatialIndex.LargeItems.empty())
    {
        std::copy(m_SpatialIndex.LargeItems.begin(), m_SpatialIndex.LargeItems.end(), candidates.data());
        writeOffset += m_SpatialIndex.LargeItems.size();
    }
    for (uint32 cellZ = range.FirstZ; cellZ <= range.LastZ; ++cellZ)
    {
        const uint32 rowBase = cellZ * m_SpatialIndex.CellsX;
        const uint32 runBegin = m_SpatialIndex.CellOffsets[rowBase + range.FirstX];
        const uint32 runEnd = m_SpatialIndex.CellOffsets[rowBase + range.LastX + 1];
        if (runEnd > runBegin)
        {
            std::copy(m_SpatialIndex.CellItems.begin() + static_cast<std::ptrdiff_t>(runBegin),
                      m_SpatialIndex.CellItems.begin() + static_cast<std::ptrdiff_t>(runEnd),
                      candidates.data() + writeOffset);
            writeOffset += runEnd - runBegin;
        }
    }

    if (candidates.size() > 1)
    {
        std::sort(candidates.begin(), candidates.end());
        const auto uniqueEnd = std::unique(candidates.begin(), candidates.end());
        candidates = candidates.first(static_cast<size_t>(uniqueEnd - candidates.begin()));
    }

    size_t matchCount = 0;
    for (const uint32 itemIndex : candidates)
    {
        if (Items[itemIndex].OverlapsXZ(minX, minZ, maxX, maxZ))
            candidates[matchCount++] = itemIndex;
    }
    if (s_QueryCounters)
        s_QueryCounters->BoundsTests += candidates.size();
    return candidates.first(matchCount);
}

void NavigationBounds::Include(const Mathematics::WorldPosition& point)
{
    if (Empty)
        Box = {point, point};
    else
        Box.Expand(point);
    Empty = false;
}

void NavigationTriangles::Clear()
{
    Vertices.clear();
    Indices.clear();
}

bool NavigationStaticGeometry::Item::OverlapsXZ(float32 minX, float32 minZ, float32 maxX, float32 maxZ) const
{
    return BoxOverlapsXZ(Bounds, minX, minZ, maxX, maxZ);
}

bool NavigationStaticGeometry::Overlaps(const Item& item, const NavigationBounds& bounds) const
{
    const Mathematics::Vector3 low = bounds.Box.Min - Origin;
    const Mathematics::Vector3 high = bounds.Box.Max - Origin;
    return item.OverlapsXZ(low.x, low.z, high.x, high.z);
}

bool NavigationStaticGeometry::HasItemInside(const NavigationBounds& bounds) const
{
    return std::any_of(Items.begin(), Items.end(), [this, &bounds](const Item& item) { return Overlaps(item, bounds); });
}

void NavigationStaticGeometry::AppendOverlapping(float32 minX, float32 minZ, float32 maxX, float32 maxZ,
                                                 NavigationTriangles& out) const
{
    Memory::ScratchScope scratch;
    const std::span<uint32> overlapping = CollectOverlappingItems(minX, minZ, maxX, maxZ, scratch);
    if (overlapping.empty())
        return;

    // An item reads only its own run of the shared vertex array, so each item is renumbered on its own:
    // each vertex it reads is copied once, in the order its indices first read it.
    size_t indexCount = 0;
    size_t vertexBound = 0;
    uint32 widestRun = 0;
    for (const uint32 itemIndex : overlapping)
    {
        const Item& item = Items[itemIndex];
        if (item.IndexCount == 0)
            continue;
        const VertexRun run = ReadVertexRun(ItemIndices(Triangles, item));
        indexCount += item.IndexCount;
        vertexBound += run.Count;
        widestRun = std::max(widestRun, run.Count);
    }
    if (indexCount == 0)
        return;
    out.Indices.reserve(out.Indices.size() + indexCount);
    out.Vertices.reserve(out.Vertices.size() + vertexBound * 3);

    const std::span<uint32> remap = scratch.AllocateArrayForOverwrite<uint32>(widestRun);
    for (const uint32 itemIndex : overlapping)
    {
        const Item& item = Items[itemIndex];
        const std::span<const uint32> indices = ItemIndices(Triangles, item);
        const VertexRun run = ReadVertexRun(indices);
        std::fill_n(remap.begin(), run.Count, kUnmappedVertex);
        for (const uint32 source : indices)
        {
            uint32& target = remap[source - run.First];
            if (target == kUnmappedVertex)
            {
                target = out.VertexCount();
                const std::span<const float32> sourceVertex =
                    std::span<const float32>(Triangles.Vertices).subspan(static_cast<size_t>(source) * 3, 3);
                out.Vertices.insert(out.Vertices.end(), sourceVertex.begin(), sourceVertex.end());
            }
            out.Indices.push_back(target);
        }
    }
}

std::span<const uint32> NavigationStaticGeometry::CollectOverlappingSolidItems(
    float32 minX, float32 minZ, float32 maxX, float32 maxZ, Memory::ScratchScope& scratch) const
{
    if (!HasSolidVolumes)
        return {};
    const std::span<uint32> overlapping = CollectOverlappingItems(minX, minZ, maxX, maxZ, scratch);
    size_t solidCount = 0;
    for (const uint32 itemIndex : overlapping)
    {
        if (Items[itemIndex].SolidVolume)
            overlapping[solidCount++] = itemIndex;
    }
    return overlapping.first(solidCount);
}

uint64 NavigationStaticGeometry::HashOverlapping(float32 minX, float32 minZ, float32 maxX, float32 maxZ) const
{
    Memory::ScratchScope scratch;
    const std::span<uint32> overlapping = CollectOverlappingItems(minX, minZ, maxX, maxZ, scratch);
    if (overlapping.empty())
        return Hashing::kFnv1a64OffsetBasis;

    const std::span<uint64> itemHashes = scratch.AllocateArrayForOverwrite<uint64>(overlapping.size());
    // Only the built snapshot owns immutable triangles. A linear query over copied items can have different vertices.
    const bool cacheHashes = m_SpatialIndex.IndexedItemCount == Items.size();
    for (size_t hashIndex = 0; hashIndex < overlapping.size(); ++hashIndex)
    {
        const Item& item = Items[overlapping[hashIndex]];
        // Concurrent first queries can compute the same value. No other data is published with it.
        // A real zero hash is returned as usual and recomputed on the next query.
        const std::atomic_ref<uint64> cached(item.CachedPositionHash);
        uint64 hash = cacheHashes ? cached.load(std::memory_order_relaxed) : 0;
        if (hash == 0)
        {
            if (s_QueryCounters)
                s_QueryCounters->PositionsHashed += item.IndexCount;
            hash = Hashing::kFnv1a64OffsetBasis;
            for (const uint32 source : ItemIndices(Triangles, item))
                hash = Hashing::Fnv1a64(&Triangles.Vertices[static_cast<size_t>(source) * 3], 3 * sizeof(float32), hash);
            if (item.SolidVolume)
                hash = Hashing::Fnv1a64Value(hash, uint8{1});
            if (cacheHashes)
                cached.store(hash, std::memory_order_relaxed);
        }
        itemHashes[hashIndex] = hash;
    }
    std::sort(itemHashes.begin(), itemHashes.end());
    return Hashing::Fnv1a64(itemHashes.data(), itemHashes.size() * sizeof(uint64));
}

NavigationGeometrySources SnapshotNavigationGeometrySources(ECS::World& world, const Rendering::MeshGPURegistry* meshes)
{
    NavigationGeometrySources sources;
    SnapshotColliders(world, sources);
    SnapshotMeshRenderers(world, meshes, sources);
    return sources;
}

Mathematics::WorldPosition NavigationFittingOrigin(const NavigationGeometrySources& sources)
{
    if (sources.Instances.empty())
        return {};
    Mathematics::WorldPosition corner = sources.Instances.front().Pose.GetPosition();
    for (const NavigationGeometrySources::Instance& instance : sources.Instances)
        corner = Mathematics::WorldPosition::Min(corner, instance.Pose.GetPosition());
    return corner;
}

NavigationStaticGeometry BuildNavigationStaticGeometry(const NavigationGeometrySources& sources,
                                                       const Mathematics::WorldPosition& origin,
                                                       JobSystem::WorkStealingThreadPool* pool,
                                                       const std::atomic<bool>* cancelled)
{
    NavigationStaticGeometry geometry;
    geometry.Origin = origin;
    const size_t instanceCount = sources.Instances.size();
    InstancePlacement placement{std::vector<size_t>(instanceCount), std::vector<size_t>(instanceCount)};
    size_t vertexFloats = 0, indices = 0;
    for (size_t instanceIndex = 0; instanceIndex < instanceCount; ++instanceIndex)
    {
        const NavigationGeometrySources::SourceMesh& mesh = sources.Meshes[sources.Instances[instanceIndex].Mesh];
        placement.FirstVertex[instanceIndex] = vertexFloats;
        placement.FirstIndex[instanceIndex] = indices;
        vertexFloats += static_cast<size_t>(VertexCountOf(mesh)) * 3;
        indices += IndicesOf(mesh).size();
    }
    geometry.Triangles.Vertices.resize(vertexFloats);
    geometry.Triangles.Indices.resize(indices);

    std::vector<Mathematics::AABB> bounds(instanceCount, Mathematics::AABB::Empty());
    const bool transformed = JobSystem::ParallelFor(
        pool, instanceCount,
        [&sources, &placement, &geometry, &bounds, cancelled](size_t begin, size_t end) {
            CallBakeHookForTests(BakeHookPoint::StaticTriangleChunk);
            if (cancelled && cancelled->load(std::memory_order_relaxed))
                return false;
            TransformInstances(sources, placement, begin, end, geometry, bounds);
            return true;
        },
        kMinInstancesPerChunk);
    // A skipped chunk left its instances unwritten, and the caller drops the geometry: build no items over them.
    if (!transformed)
    {
        geometry.Triangles = {};
        return geometry;
    }

    geometry.Items.reserve(instanceCount);
    for (size_t instanceIndex = 0; instanceIndex < instanceCount; ++instanceIndex)
    {
        const NavigationGeometrySources::Instance& instance = sources.Instances[instanceIndex];
        NavigationStaticGeometry::Item item;
        item.FirstIndex = static_cast<uint32>(placement.FirstIndex[instanceIndex]);
        item.IndexCount = static_cast<uint32>(IndicesOf(sources.Meshes[instance.Mesh]).size());
        item.Bounds = bounds[instanceIndex];
        item.Source = instance.Source;
        item.SolidVolume = instance.SolidVolume;
        if (item.SolidVolume)
            geometry.HasSolidVolumes = true;
        geometry.Items.push_back(item);
        geometry.Bounds.Expand(bounds[instanceIndex]);
    }
    geometry.BuildSpatialIndex();
    return geometry;
}

NavigationStaticGeometry GatherNavigationStaticGeometry(ECS::World& world, const Rendering::MeshGPURegistry* meshes,
                                                        const Mathematics::WorldPosition& origin)
{
    return BuildNavigationStaticGeometry(SnapshotNavigationGeometrySources(world, meshes), origin, nullptr, nullptr);
}

NavigationBounds FitNavigationBoundsToSources(const NavigationGeometrySources& sources,
                                              JobSystem::WorkStealingThreadPool* pool,
                                              const std::atomic<bool>* cancelled)
{
    return BoundsOfGeometry(BuildNavigationStaticGeometry(sources, NavigationFittingOrigin(sources), pool, cancelled));
}

void SetBakeHookForTests(void (*hook)(BakeHookPoint point))
{
    s_BakeHookForTests.store(hook, std::memory_order_relaxed);
}

void CallBakeHookForTests(BakeHookPoint point)
{
    if (void (*hook)(BakeHookPoint) = s_BakeHookForTests.load(std::memory_order_relaxed))
        hook(point);
}

const Rendering::MeshGPURegistry* FindEngineMeshRegistry()
{
    return EngineCore::GetInstance().GetMeshRegistry();
}

void FindUnloadedNavigationModels(ECS::World& world, std::vector<UnloadedNavigationModel>& found)
{
    CallBakeHookForTests(BakeHookPoint::ModelScan);
    found.clear();
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets)
        return;
    Memory::ScratchScope scratch;
    std::pmr::unordered_set<GUID> met{&scratch.Resource()};
    world.Query<ECS::Read<Components::MeshRenderer>, ECS::Read<Components::WorldTransform>>().Each(
        [&](ECS::EntityHandle e, const Components::MeshRenderer& renderer, const Components::WorldTransform&) {
            // A generated mesh has no asset to wait for.
            if (renderer.modelAssetGuid.IsNull() || !MeshRendererAdmission(world, e))
                return;
            const GUID guid = renderer.modelAssetGuid.ToGuid();
            if (Engine::Renderer::PrimitiveGenerator::IsPrimitive(guid) || !met.insert(guid).second)
                return;
            if (!assets->IsAssetLoaded(guid))
                found.push_back({guid, e});
        });
}

bool NavigationTerrainSource::OverlapsXZ(const Mathematics::WorldPosition& min,
                                         const Mathematics::WorldPosition& max) const
{
    if (!Query.IsValid())
        return false;
    const float64 originX = Query.FootprintOriginX();
    const float64 originZ = Query.FootprintOriginZ();
    return originX <= max.X && originX + Query.FootprintSizeX() >= min.X && originZ <= max.Z &&
           originZ + Query.FootprintSizeZ() >= min.Z;
}

bool NavigationTerrainSource::ReachesPlanetRelief(const NavigationBounds& bounds) const
{
    if (!Spherical || bounds.Empty)
        return false;
    // The box holds a point of the relief when its nearest point to the center is inside the outer
    // radius and its farthest point is outside the inner radius.
    const Mathematics::Vector3F64 low = bounds.Box.Min.ExactOffsetFrom(PlanetCenter);
    const Mathematics::Vector3F64 high = bounds.Box.Max.ExactOffsetFrom(PlanetCenter);
    float64 nearestSquared = 0.0;
    float64 farthestSquared = 0.0;
    AddAxisDistances(low.X, high.X, nearestSquared, farthestSquared);
    AddAxisDistances(low.Y, high.Y, nearestSquared, farthestSquared);
    AddAxisDistances(low.Z, high.Z, nearestSquared, farthestSquared);
    const float64 inner = PlanetRelief.Inner;
    const float64 outer = PlanetRelief.Outer;
    return nearestSquared <= outer * outer && farthestSquared >= inner * inner;
}

NavigationTerrainSource ResolveNavigationTerrainSource(ECS::World& world,
                                                       const Components::WorldTransform* surfaceTransform)
{
    NavigationTerrainSource source;
    const Mathematics::WorldPosition origin =
        surfaceTransform ? surfaceTransform->GetPosition() : Mathematics::WorldPosition{};
    source.Query = TerrainECS::ResolveSurfaceHeightQuery(world, origin);
    const TerrainECS::SurfaceHeightTerrain terrain = TerrainECS::FindSurfaceHeightTerrain(world, origin);
    source.Spherical = terrain.Terrain && terrain.Terrain->Domain == Components::TerrainDomain::Spherical;
    if (source.Spherical)
    {
        source.PlanetRelief = TerrainECS::PlanetReliefShellOf(
            terrain.Terrain->PlanetRadius, terrain.Relief ? *terrain.Relief : Components::TerrainPlanetRelief{});
        source.PlanetCenter = terrain.Transform->GetPosition();
    }
    if (!source.Query.IsValid() && !source.Spherical)
    {
        bool first = true;
        world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>().Each(
            [&](const Components::Terrain& other, const Components::WorldTransform&) {
                if (first)
                    source.Loading = other.Domain != Components::TerrainDomain::Spherical;
                first = false;
            });
    }
    return source;
}

NavigationBounds NavigationSurfaceBounds(const Components::NavigationSurface& surface, const Components::WorldTransform* transform,
                                         const NavigationTerrainSource& terrain,
                                         const NavigationStaticGeometry& geometry)
{
    NavigationBounds bounds;
    if (!surface.FitBounds)
    {
        const Mathematics::WorldPosition center =
            (transform ? transform->GetPosition() : Mathematics::WorldPosition{}) + surface.Center;
        const Mathematics::Vector3 extent(std::abs(surface.Extent.x), std::abs(surface.Extent.y), std::abs(surface.Extent.z));
        bounds.Box = {center + Mathematics::Vector3(-extent.x, -extent.y, -extent.z), center + extent};
        bounds.Empty = !(extent.x > 0.0f && extent.z > 0.0f);
        return bounds;
    }
    if (terrain.Query.IsValid())
    {
        const auto& query = terrain.Query;
        // The heights the terrain holds, which reach below its transform where it is lowered.
        float32 lowY = 0.0f;
        float32 highY = 0.0f;
        query.HeightRange(lowY, highY);
        const Mathematics::WorldPosition low{query.FootprintOriginX(), lowY, query.FootprintOriginZ()};
        bounds.Include(low);
        bounds.Include(Mathematics::WorldPosition{low.X + query.FootprintSizeX(), highY, low.Z + query.FootprintSizeZ()});
        return bounds;
    }
    return BoundsOfGeometry(geometry);
}

uint32 NavigationCellsAlong(float32 length, float32 cellSize)
{
    const float32 cells = length / cellSize;
    if (cells <= 0.0f)
        return 1;
    // A length that no count holds (NaN, an infinity) takes the largest count: the bake refuses it as too large.
    uint32 count = 0;
    if (!Math::TryCeilToInteger(cells, count))
        return std::numeric_limits<uint32>::max();
    return count;
}

NavigationBakeExtent NavigationBakeExtentOf(const Components::NavigationSurface& surface,
                                            const NavigationBounds& bounds)
{
    if (!(surface.CellSize > 0.0f))
        return {};
    const float32 unit = surface.Mode == Components::NavigationSurfaceMode::Grid
                             ? surface.CellSize
                             : static_cast<float32>(Pathfinding::kNavMeshTileCells) * surface.CellSize;
    const Mathematics::Vector3 size = bounds.Box.Max - bounds.Box.Min;
    return {NavigationCellsAlong(size.x, unit), NavigationCellsAlong(size.z, unit)};
}

uint32 TerrainLatticeStride(const NavigationTerrainSource& terrain, float32 cellSize)
{
    const float32 spacing = std::min(terrain.Query.LatticeSpacingX(), terrain.Query.LatticeSpacingZ());
    if (!(spacing > 0.0f) || !(cellSize > spacing))
        return 1;
    // A cell that no stride count holds takes the largest stride: one sample per cell span.
    uint32 stride = 0;
    if (!Math::TryFloorToInteger(cellSize / spacing, stride))
        return std::numeric_limits<uint32>::max();
    return stride;
}

bool AppendTerrainLattice(const NavigationTerrainSource& terrain, const Mathematics::WorldPosition& origin,
                          float32 minX, float32 minZ, float32 maxX, float32 maxZ, uint32 stride,
                          NavigationTriangles& out, Mathematics::WorldPosition& outWaitPoint)
{
    const auto& query = terrain.Query;
    const float32 spacingX = query.LatticeSpacingX() * static_cast<float32>(stride);
    const float32 spacingZ = query.LatticeSpacingZ() * static_cast<float32>(stride);
    if (!terrain.OverlapsXZ(origin + Mathematics::Vector3(minX, 0.0f, minZ),
                            origin + Mathematics::Vector3(maxX, 0.0f, maxZ)) ||
        !(spacingX > 0.0f) || !(spacingZ > 0.0f))
        return true;

    // The footprint's exact corner, and the corner as an offset from `origin`, in double.
    const float64 originX = query.FootprintOriginX();
    const float64 originZ = query.FootprintOriginZ();
    const float64 cornerX = originX - origin.X;
    const float64 cornerZ = originZ - origin.Z;
    const int32 lastX = static_cast<int32>(std::floor(query.FootprintSizeX() / spacingX + 1.0e-3f));
    const int32 lastZ = static_cast<int32>(std::floor(query.FootprintSizeZ() / spacingZ + 1.0e-3f));
    // The sample range is clamped to the lattice before it becomes an index, so a rectangle past an end reads to
    // that end. OverlapsXZ above refuses a NaN corner.
    int32 x0 = 0, z0 = 0, x1 = 0, z1 = 0;
    if (!Math::TryFloorToInteger(std::clamp((minX - cornerX) / spacingX, 0.0, static_cast<float64>(lastX)), x0) ||
        !Math::TryFloorToInteger(std::clamp((minZ - cornerZ) / spacingZ, 0.0, static_cast<float64>(lastZ)), z0) ||
        !Math::TryCeilToInteger(std::clamp((maxX - cornerX) / spacingX, 0.0, static_cast<float64>(lastX)), x1) ||
        !Math::TryCeilToInteger(std::clamp((maxZ - cornerZ) / spacingZ, 0.0, static_cast<float64>(lastZ)), z1))
        return true;
    const int32 width = x1 - x0 + 1;
    const int32 depth = z1 - z0 + 1;
    if (width < 2 || depth < 2)
        return true;

    const size_t firstVertex = out.Vertices.size();
    const uint32 baseVertex = out.VertexCount();
    out.Vertices.reserve(firstVertex + static_cast<size_t>(width) * depth * 3);
    for (int32 z = z0; z <= z1; ++z)
    {
        for (int32 x = x0; x <= x1; ++x)
        {
            // The sample's exact position: the corner plus the lattice offset, in double.
            const Mathematics::WorldPosition point{originX + static_cast<float64>(static_cast<float32>(x) * spacingX), 0.0,
                                                   originZ + static_cast<float64>(static_cast<float32>(z) * spacingZ)};
            TerrainECS::SurfaceHeightSample sample;
            if (!query.SampleHeight(point, TerrainECS::SurfaceHeightPolicy::RequireFinest, sample))
            {
                out.Vertices.resize(firstVertex);
                outWaitPoint = point;
                return false;
            }
            const Mathematics::Vector3 vertex = Mathematics::WorldPosition{point.X, sample.Height, point.Z} - origin;
            out.Vertices.insert(out.Vertices.end(), {vertex.x, vertex.y, vertex.z});
        }
    }
    out.Indices.reserve(out.Indices.size() + static_cast<size_t>(width - 1) * (depth - 1) * 6);
    for (int32 z = 0; z + 1 < depth; ++z)
    {
        for (int32 x = 0; x + 1 < width; ++x)
        {
            const uint32 a = baseVertex + static_cast<uint32>(z * width + x);
            const uint32 b = a + 1;
            const uint32 c = a + static_cast<uint32>(width);
            const uint32 d = c + 1;
            // Wound to face up by Recast's convention (rcMarkWalkableTriangles).
            out.Indices.insert(out.Indices.end(), {a, c, b, b, c, d});
        }
    }
    return true;
}

} // namespace GameEngine::PathfindingECS
