// PrimitiveGenerator implementation: generates standard 3D primitives and
// registers them through MeshGPURegistry with well-known GUIDs.

#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Transcendental.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Types/FlatMap.h"
#include "Types/StringUtils.h"

#include <array>
#include <cstddef>
#include <memory>
#include <mutex>

namespace GameEngine
{
namespace Engine::Renderer
{
using namespace ::GameEngine::Rendering;
using Mathematics::AABB;
using Mathematics::Vector2;
using Mathematics::Vector3;

namespace
{

constexpr float kPi = 3.14159265358979323846f;
constexpr Vector3 kUp{0.0f, 1.0f, 0.0f};

Vertex MakeVertex(const Vector3& position, const Vector3& normal, const Vector2& uv)
{
    Vertex out{};
    out.Position[0] = position.x; out.Position[1] = position.y; out.Position[2] = position.z;
    out.Normal[0] = normal.x;     out.Normal[1] = normal.y;     out.Normal[2] = normal.z;
    out.TexCoords[0] = uv.x;      out.TexCoords[1] = uv.y;
    return out;
}

void ComputeMeshBounds(Mesh& mesh)
{
    if (mesh.Vertices.empty())
        return;
    AABB bounds = AABB::Empty();
    for (const Vertex& vertex : mesh.Vertices)
        bounds.Expand({vertex.Position[0], vertex.Position[1], vertex.Position[2]});
    mesh.MinBounds[0] = bounds.min.x;
    mesh.MinBounds[1] = bounds.min.y;
    mesh.MinBounds[2] = bounds.min.z;
    mesh.MaxBounds[0] = bounds.max.x;
    mesh.MaxBounds[1] = bounds.max.y;
    mesh.MaxBounds[2] = bounds.max.z;
}

void FinalizePrimitiveMesh(Mesh& mesh)
{
    GenerateMeshTangents(mesh);
    ComputeMeshBounds(mesh);
}

} // namespace

// --- Well-known GUIDs ---

// Derived once each: a derivation allocates, and a scan of a scene compares the model of every renderer with them.
GUID PrimitiveGenerator::CubeGuid()
{
    static const GUID kGuid = GUID::Derive(GUID::Null(), "engine/primitive/cube");
    return kGuid;
}
GUID PrimitiveGenerator::SphereGuid()
{
    static const GUID kGuid = GUID::Derive(GUID::Null(), "engine/primitive/sphere");
    return kGuid;
}
GUID PrimitiveGenerator::CapsuleGuid()
{
    static const GUID kGuid = GUID::Derive(GUID::Null(), "engine/primitive/capsule");
    return kGuid;
}
GUID PrimitiveGenerator::PlaneGuid()
{
    static const GUID kGuid = GUID::Derive(GUID::Null(), "engine/primitive/plane");
    return kGuid;
}
GUID PrimitiveGenerator::PlaneSpriteUvGuid()
{
    static const GUID kGuid = GUID::Derive(GUID::Null(), "engine/primitive/plane_sprite_uv");
    return kGuid;
}
GUID PrimitiveGenerator::GroundGuid()
{
    static const GUID kGuid = GUID::Derive(GUID::Null(), "engine/primitive/ground");
    return kGuid;
}
GUID PrimitiveGenerator::DefaultMaterialGuid()
{
    static const GUID kGuid = GUID::Derive(GUID::Null(), "engine/material/default_unlit");
    return kGuid;
}
GUID PrimitiveGenerator::ReflectionProbeTestMaterialGuid()
{
    static const GUID kGuid = GUID::Derive(GUID::Null(), "engine/material/reflection_probe_test");
    return kGuid;
}

GUID PrimitiveGenerator::GuidFromName(std::string_view name)
{
    if (EqualsIgnoreCase(name, "cube"))
        return CubeGuid();
    if (EqualsIgnoreCase(name, "sphere"))
        return SphereGuid();
    if (EqualsIgnoreCase(name, "capsule"))
        return CapsuleGuid();
    if (EqualsIgnoreCase(name, "plane"))
        return PlaneGuid();
    if (EqualsIgnoreCase(name, "planespriteuv"))
        return PlaneSpriteUvGuid();
    if (EqualsIgnoreCase(name, "plane_sprite"))
        return PlaneSpriteUvGuid();
    if (EqualsIgnoreCase(name, "plane_sprite_uv"))
        return PlaneSpriteUvGuid();
    if (EqualsIgnoreCase(name, "ground"))
        return GroundGuid();
    return GUID::Null();
}

std::string_view PrimitiveGenerator::NameFromGuid(const GUID& guid)
{
    if (guid == CubeGuid())    return "Cube";
    if (guid == SphereGuid())  return "Sphere";
    if (guid == CapsuleGuid()) return "Capsule";
    if (guid == PlaneGuid())        return "Plane";
    if (guid == PlaneSpriteUvGuid()) return "PlaneSpriteUv";
    if (guid == GroundGuid())        return "Ground";
    return {};
}

namespace
{
// A built-in material's name, or empty. It stays apart from NameFromGuid so that IsPrimitive means a mesh only.
std::string_view BuiltInMaterialName(const GUID& guid)
{
    if (guid == PrimitiveGenerator::DefaultMaterialGuid())             return "Default Material";
    if (guid == PrimitiveGenerator::ReflectionProbeTestMaterialGuid()) return "Reflection Probe Test Material";
    return {};
}
} // namespace

std::string_view PrimitiveGenerator::BuiltInAssetName(const GUID& guid)
{
    if (const std::string_view mesh = NameFromGuid(guid); !mesh.empty())
        return mesh;
    return BuiltInMaterialName(guid);
}

bool PrimitiveGenerator::IsPrimitive(const GUID& guid)
{
    return !NameFromGuid(guid).empty();
}

Components::MeshRenderer PrimitiveGenerator::MakePrimitiveMeshRenderer(
    RenderServices* rs, const GUID& meshGuid, const GUID& materialGuid)
{
    Components::MeshRenderer mr{};
    if (rs)
    {
        auto meshHandle = rs->GetMeshGPURegistry().FindHandle(
            Rendering::MeshGPUKey{meshGuid, 0});
        mr.meshGpuHandleId = meshHandle.IsValid() ? static_cast<uint64>(meshHandle) : 0;
    }
    // Store GUIDs for portable scene serialization.
    mr.modelAssetGuid.Set(meshGuid);
    mr.materialAssetGuid.Set(materialGuid);
    mr.RenderLayers = Rendering::RenderLayerMask::Default();
    return mr;
}

Components::LocalBounds PrimitiveGenerator::MakePrimitiveLocalBounds(
    RenderServices* rs, const GUID& meshGuid)
{
    // Fast path: if a registered MeshGPUEntry exists for this GUID, its
    // bounds are derived from the actual generated geometry (whatever
    // params were used at GenerateXxx-time). Use those directly so a
    // caller who registered a non-default-sized primitive gets correct
    // bounds.
    if (rs)
    {
        const auto* entry = rs->GetMeshGPURegistry().FindByKey(
            Rendering::MeshGPUKey{meshGuid, 0u});
        if (entry)
        {
            Components::LocalBounds lb{};
            lb.Box = entry->bounds;
            return lb;
        }
    }

    // Fallback: default-parameter geometry for the GUID. Matches the
    // bounds RegisterAll would produce (since RegisterAll calls each
    // GenerateXxx with no args, which in turn uses defaults), so the
    // fallback path is identical to the registry-lookup path for
    // default-parameter primitives. Diverges only if a caller
    // explicitly registered with non-default params AND skipped passing
    // rs to this factory.
    Components::LocalBounds lb{};
    lb.Box.center = {0.0f, 0.0f, 0.0f};

    if (meshGuid == CapsuleGuid())
    {
        // Default capsule: radius 0.5, halfHeight 0.5 → total height 2.0
        // (cylinder length 1.0 + 2 hemisphere caps of radius 0.5).
        lb.Box.halfExtents = {0.5f, 1.0f, 0.5f};
    }
    else if (meshGuid == PlaneGuid() || meshGuid == PlaneSpriteUvGuid() || meshGuid == GroundGuid())
    {
        // Plane is flat in XZ; zero Y extent. The slab test handles the
        // degenerate axis correctly (tMin == tMax on Y when origin.y is
        // exactly on the plane), so a zero-height AABB is fine for picking.
        lb.Box.halfExtents = {0.5f, 0.0f, 0.5f};
    }
    else
    {
        // Cube, Sphere, and any unknown GUID default to the unit cube
        // (halfExtents 0.5,0.5,0.5) — matches the geometry of both the
        // default cube primitive and the default sphere primitive
        // (radius 0.5 inscribes a unit cube).
        lb.Box.halfExtents = {0.5f, 0.5f, 0.5f};
    }
    return lb;
}

// --- Cube ---

Mesh PrimitiveGenerator::GenerateCube(float halfExtent)
{
    Mesh mesh{};
    mesh.Name = "Cube";
    mesh.Vertices.reserve(24);
    mesh.Indices.reserve(36);
    mesh.MaterialIndex = 0;

    // Six faces, four vertices per face, unique normals per face.
    struct FaceData
    {
        Vector3 Normal;
        std::array<Vector3, 4> Corners;
    };
    const std::array<FaceData, 6> faces = {{
        {{+1.0f, 0.0f, 0.0f}, {{{+halfExtent, -halfExtent, -halfExtent}, {+halfExtent, -halfExtent, +halfExtent}, {+halfExtent, +halfExtent, +halfExtent}, {+halfExtent, +halfExtent, -halfExtent}}}},
        {{-1.0f, 0.0f, 0.0f}, {{{-halfExtent, -halfExtent, +halfExtent}, {-halfExtent, -halfExtent, -halfExtent}, {-halfExtent, +halfExtent, -halfExtent}, {-halfExtent, +halfExtent, +halfExtent}}}},
        {{0.0f, +1.0f, 0.0f}, {{{-halfExtent, +halfExtent, -halfExtent}, {+halfExtent, +halfExtent, -halfExtent}, {+halfExtent, +halfExtent, +halfExtent}, {-halfExtent, +halfExtent, +halfExtent}}}},
        {{0.0f, -1.0f, 0.0f}, {{{-halfExtent, -halfExtent, +halfExtent}, {+halfExtent, -halfExtent, +halfExtent}, {+halfExtent, -halfExtent, -halfExtent}, {-halfExtent, -halfExtent, -halfExtent}}}},
        {{0.0f, 0.0f, +1.0f}, {{{+halfExtent, -halfExtent, +halfExtent}, {-halfExtent, -halfExtent, +halfExtent}, {-halfExtent, +halfExtent, +halfExtent}, {+halfExtent, +halfExtent, +halfExtent}}}},
        {{0.0f, 0.0f, -1.0f}, {{{-halfExtent, -halfExtent, -halfExtent}, {+halfExtent, -halfExtent, -halfExtent}, {+halfExtent, +halfExtent, -halfExtent}, {-halfExtent, +halfExtent, -halfExtent}}}},
    }};
    const std::array<Vector2, 4> uvs = {{{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}}};

    for (const FaceData& face : faces)
    {
        const uint32_t base = static_cast<uint32_t>(mesh.Vertices.size());
        for (size_t corner = 0; corner < uvs.size(); ++corner)
            mesh.Vertices.push_back(MakeVertex(face.Corners[corner], face.Normal, uvs[corner]));
        mesh.Indices.push_back(base + 0); mesh.Indices.push_back(base + 2); mesh.Indices.push_back(base + 1);
        mesh.Indices.push_back(base + 0); mesh.Indices.push_back(base + 3); mesh.Indices.push_back(base + 2);
    }

    FinalizePrimitiveMesh(mesh);
    return mesh;
}

// --- Plane ---

namespace
{
// Cells per side of the Plane primitive. Some GPUs lose precision when they interpolate
// texture coordinates and positions across a triangle while one of the triangle's
// vertices crosses the camera's eye plane far to the side. A Plane drawn as one quad and
// scaled to a floor (20 m or 2 km) jumps near the camera by tens of pixels for a frame at
// each crossing. With 32 cells per side, Planes of 20 m, 2 km and 20 km draw without the
// jump, measured on an NVIDIA RTX 5080 with the camera 35 cm and 8 cm above the floor.
constexpr uint32_t kPlaneSegments = 32;

// The XZ square [-h, h] x [-h, h] facing +Y, cut into segments x segments cells:
// (segments + 1)^2 vertices and 2 * segments^2 triangles. Each cell splits on its
// (-X-Z, +X+Z) diagonal.
Mesh GenerateSubdividedPlane(float h, uint32_t segments)
{
    Mesh mesh{};
    mesh.Name = "SubdividedPlane";
    mesh.MaterialIndex = 0;

    const uint32_t stride = segments + 1;
    mesh.Vertices.reserve(static_cast<size_t>(stride) * stride);
    mesh.Indices.reserve(static_cast<size_t>(segments) * segments * 6);

    // Rows step along +Z, columns along +X. u runs from 1 at -X to 0 at +X,
    // v from 0 at -Z to 1 at +Z.
    for (uint32_t row = 0; row <= segments; ++row)
    {
        const float alongZ = static_cast<float>(row) / static_cast<float>(segments);
        for (uint32_t column = 0; column <= segments; ++column)
        {
            const float alongX = static_cast<float>(column) / static_cast<float>(segments);
            mesh.Vertices.push_back(MakeVertex({-h + 2.0f * h * alongX, 0.0f, -h + 2.0f * h * alongZ}, kUp, {1.0f - alongX, alongZ}));
        }
    }

    // Winding: (-X-Z, +X+Z, +X-Z) and (-X-Z, -X+Z, +X+Z), front-facing from +Y.
    for (uint32_t row = 0; row < segments; ++row)
    {
        for (uint32_t column = 0; column < segments; ++column)
        {
            const uint32_t minXMinZ = row * stride + column;
            const uint32_t maxXMinZ = minXMinZ + 1;
            const uint32_t maxXMaxZ = minXMinZ + stride + 1;
            const uint32_t minXMaxZ = minXMinZ + stride;
            mesh.Indices.push_back(minXMinZ); mesh.Indices.push_back(maxXMaxZ); mesh.Indices.push_back(maxXMinZ);
            mesh.Indices.push_back(minXMinZ); mesh.Indices.push_back(minXMaxZ); mesh.Indices.push_back(maxXMaxZ);
        }
    }

    FinalizePrimitiveMesh(mesh);
    return mesh;
}
} // namespace

Mesh PrimitiveGenerator::GeneratePlane(float h)
{
    Mesh mesh = GenerateSubdividedPlane(h, kPlaneSegments);
    mesh.Name = "Plane";
    return mesh;
}

Mesh PrimitiveGenerator::GeneratePlaneSpriteUv(float h)
{
    Mesh mesh{};
    mesh.Name = "PlaneSpriteUv";
    mesh.MaterialIndex = 0;

    // The Plane's square, normal and winding as a single quad; UVs stay sprite-oriented
    // so the first decoded image row (PNG top) matches billboard "up" for the
    // Sprite plane roll (+90° X when using CreateSpriteEntityFromTexture 2D mode)
    // for 2D cameras that look along +Z.
    mesh.Vertices.push_back(MakeVertex({-h, 0.0f, -h}, kUp, {0.0f, 1.0f}));
    mesh.Vertices.push_back(MakeVertex({+h, 0.0f, -h}, kUp, {1.0f, 1.0f}));
    mesh.Vertices.push_back(MakeVertex({+h, 0.0f, +h}, kUp, {1.0f, 0.0f}));
    mesh.Vertices.push_back(MakeVertex({-h, 0.0f, +h}, kUp, {0.0f, 0.0f}));

    mesh.Indices = {0, 2, 1, 0, 3, 2};

    FinalizePrimitiveMesh(mesh);
    return mesh;
}

// --- Sphere ---

Mesh PrimitiveGenerator::GenerateSphere(float radius, uint32_t segments, uint32_t rings)
{
    Mesh mesh{};
    mesh.Name = "Sphere";
    mesh.MaterialIndex = 0;

    // Math::SinCos gives the same vertex bits on every platform.
    for (uint32_t ring = 0; ring <= rings; ++ring)
    {
        const float phi = kPi * static_cast<float>(ring) / static_cast<float>(rings);
        const Math::SinAndCos phiTrig = Math::SinCos(phi);

        for (uint32_t segment = 0; segment <= segments; ++segment)
        {
            const float theta = 2.0f * kPi * static_cast<float>(segment) / static_cast<float>(segments);
            const Math::SinAndCos thetaTrig = Math::SinCos(theta);

            const Vector3 normal{
                phiTrig.Sin * thetaTrig.Cos,
                phiTrig.Cos,
                phiTrig.Sin * thetaTrig.Sin};
            const Vector2 uv{
                static_cast<float>(segment) / static_cast<float>(segments),
                static_cast<float>(ring) / static_cast<float>(rings)};

            mesh.Vertices.push_back(MakeVertex(normal * radius, normal, uv));
        }
    }

    for (uint32_t ring = 0; ring < rings; ++ring)
    {
        for (uint32_t segment = 0; segment < segments; ++segment)
        {
            const uint32_t topLeft = ring * (segments + 1) + segment;
            const uint32_t bottomLeft = topLeft + segments + 1;
            mesh.Indices.push_back(topLeft);     mesh.Indices.push_back(topLeft + 1);    mesh.Indices.push_back(bottomLeft);
            mesh.Indices.push_back(topLeft + 1); mesh.Indices.push_back(bottomLeft + 1); mesh.Indices.push_back(bottomLeft);
        }
    }

    FinalizePrimitiveMesh(mesh);
    return mesh;
}

// --- Capsule ---

Mesh PrimitiveGenerator::GenerateCapsule(float radius, float halfHeight, uint32_t segments, uint32_t rings)
{
    Mesh mesh{};
    mesh.Name = "Capsule";
    mesh.MaterialIndex = 0;

    // Top hemisphere. Math::SinCos gives the same vertex bits on every platform.
    for (uint32_t ring = 0; ring <= rings; ++ring)
    {
        const float phi = (kPi * 0.5f) * static_cast<float>(ring) / static_cast<float>(rings);
        const Math::SinAndCos phiTrig = Math::SinCos(phi);

        for (uint32_t segment = 0; segment <= segments; ++segment)
        {
            const float theta = 2.0f * kPi * static_cast<float>(segment) / static_cast<float>(segments);
            const Math::SinAndCos thetaTrig = Math::SinCos(theta);

            const Vector3 normal{
                phiTrig.Sin * thetaTrig.Cos,
                phiTrig.Cos,
                phiTrig.Sin * thetaTrig.Sin};
            const Vector3 position{
                normal.x * radius,
                normal.y * radius + halfHeight,
                normal.z * radius};
            const Vector2 uv{
                static_cast<float>(segment) / static_cast<float>(segments),
                static_cast<float>(ring) / static_cast<float>(rings * 2 + 1)};

            mesh.Vertices.push_back(MakeVertex(position, normal, uv));
        }
    }

    // Cylinder body (two rings).
    for (int side = 0; side < 2; ++side)
    {
        const float yOffset = (side == 0) ? halfHeight : -halfHeight;
        const float vBase = (side == 0) ? 0.5f - 0.1f : 0.5f + 0.1f;

        for (uint32_t segment = 0; segment <= segments; ++segment)
        {
            const float theta = 2.0f * kPi * static_cast<float>(segment) / static_cast<float>(segments);
            const Math::SinAndCos thetaTrig = Math::SinCos(theta);
            const Vector3 normal{thetaTrig.Cos, 0.0f, thetaTrig.Sin};
            const Vector3 position{normal.x * radius, yOffset, normal.z * radius};
            const Vector2 uv{static_cast<float>(segment) / static_cast<float>(segments), vBase};

            mesh.Vertices.push_back(MakeVertex(position, normal, uv));
        }
    }

    // Bottom hemisphere.
    for (uint32_t ring = 0; ring <= rings; ++ring)
    {
        const float phi = (kPi * 0.5f) + (kPi * 0.5f) * static_cast<float>(ring) / static_cast<float>(rings);
        const Math::SinAndCos phiTrig = Math::SinCos(phi);

        for (uint32_t segment = 0; segment <= segments; ++segment)
        {
            const float theta = 2.0f * kPi * static_cast<float>(segment) / static_cast<float>(segments);
            const Math::SinAndCos thetaTrig = Math::SinCos(theta);

            const Vector3 normal{
                phiTrig.Sin * thetaTrig.Cos,
                phiTrig.Cos,
                phiTrig.Sin * thetaTrig.Sin};
            const Vector3 position{
                normal.x * radius,
                normal.y * radius - halfHeight,
                normal.z * radius};
            const Vector2 uv{
                static_cast<float>(segment) / static_cast<float>(segments),
                0.5f + 0.5f * static_cast<float>(ring) / static_cast<float>(rings)};

            mesh.Vertices.push_back(MakeVertex(position, normal, uv));
        }
    }

    // Indices: top hemisphere.
    const uint32_t stride = segments + 1;
    for (uint32_t ring = 0; ring < rings; ++ring)
    {
        for (uint32_t segment = 0; segment < segments; ++segment)
        {
            const uint32_t topLeft = ring * stride + segment;
            const uint32_t bottomLeft = topLeft + stride;
            mesh.Indices.push_back(topLeft);     mesh.Indices.push_back(topLeft + 1);    mesh.Indices.push_back(bottomLeft);
            mesh.Indices.push_back(topLeft + 1); mesh.Indices.push_back(bottomLeft + 1); mesh.Indices.push_back(bottomLeft);
        }
    }

    // Indices: cylinder body connecting the top hemisphere, cylinder rings, and bottom hemisphere.
    const uint32_t topHemisphereEnd = (rings + 1) * stride;
    const uint32_t cylinderTop = topHemisphereEnd;
    const uint32_t cylinderBottom = cylinderTop + stride;
    const uint32_t bottomHemisphereStart = cylinderBottom + stride;

    // Top hemisphere bottom ring to cylinder top ring.
    {
        const uint32_t hemisphereRow = rings * stride;
        for (uint32_t segment = 0; segment < segments; ++segment)
        {
            const uint32_t topLeft = hemisphereRow + segment;
            const uint32_t bottomLeft = cylinderTop + segment;
            mesh.Indices.push_back(topLeft);     mesh.Indices.push_back(topLeft + 1);    mesh.Indices.push_back(bottomLeft);
            mesh.Indices.push_back(topLeft + 1); mesh.Indices.push_back(bottomLeft + 1); mesh.Indices.push_back(bottomLeft);
        }
    }

    // Cylinder top ring to cylinder bottom ring.
    for (uint32_t segment = 0; segment < segments; ++segment)
    {
        const uint32_t topLeft = cylinderTop + segment;
        const uint32_t bottomLeft = cylinderBottom + segment;
        mesh.Indices.push_back(topLeft);     mesh.Indices.push_back(topLeft + 1);    mesh.Indices.push_back(bottomLeft);
        mesh.Indices.push_back(topLeft + 1); mesh.Indices.push_back(bottomLeft + 1); mesh.Indices.push_back(bottomLeft);
    }

    // Cylinder bottom ring to bottom hemisphere top ring.
    for (uint32_t segment = 0; segment < segments; ++segment)
    {
        const uint32_t topLeft = cylinderBottom + segment;
        const uint32_t bottomLeft = bottomHemisphereStart + segment;
        mesh.Indices.push_back(topLeft);     mesh.Indices.push_back(topLeft + 1);    mesh.Indices.push_back(bottomLeft);
        mesh.Indices.push_back(topLeft + 1); mesh.Indices.push_back(bottomLeft + 1); mesh.Indices.push_back(bottomLeft);
    }

    // Bottom hemisphere.
    for (uint32_t ring = 0; ring < rings; ++ring)
    {
        for (uint32_t segment = 0; segment < segments; ++segment)
        {
            const uint32_t topLeft = bottomHemisphereStart + ring * stride + segment;
            const uint32_t bottomLeft = topLeft + stride;
            mesh.Indices.push_back(topLeft);     mesh.Indices.push_back(topLeft + 1);    mesh.Indices.push_back(bottomLeft);
            mesh.Indices.push_back(topLeft + 1); mesh.Indices.push_back(bottomLeft + 1); mesh.Indices.push_back(bottomLeft);
        }
    }

    FinalizePrimitiveMesh(mesh);
    return mesh;
}

// --- Generation by identity ---

namespace
{
// The GUID -> generator table. Every consumer of "which primitives exist" reads
// this one array, so registration and device-rebuild recovery cannot disagree.
struct PrimitiveDef
{
    GUID (*Guid)();
    Mesh (*Generate)();
};

// Cells per side of the Ground primitive. The default ground is scaled to 6000 m, so a
// cell is 50 m. A texture coordinate or a position interpolated across a kilometer-sized
// triangle drifts by whole pixels near the camera on some GPUs, and the drift changes with
// the pose: the ground's grid lines and shadow edges jump.
constexpr uint32_t kGroundSegments = 120;

Mesh GenerateGround()
{
    Mesh mesh = GenerateSubdividedPlane(0.5f, kGroundSegments);
    mesh.Name = "Ground";
    return mesh;
}

const PrimitiveDef kPrimitiveDefs[] = {
    {&PrimitiveGenerator::CubeGuid,          [] { return PrimitiveGenerator::GenerateCube(); }},
    {&PrimitiveGenerator::SphereGuid,        [] { return PrimitiveGenerator::GenerateSphere(); }},
    {&PrimitiveGenerator::CapsuleGuid,       [] { return PrimitiveGenerator::GenerateCapsule(); }},
    {&PrimitiveGenerator::PlaneGuid,         [] { return PrimitiveGenerator::GeneratePlane(); }},
    {&PrimitiveGenerator::PlaneSpriteUvGuid, [] { return PrimitiveGenerator::GeneratePlaneSpriteUv(); }},
    {&PrimitiveGenerator::GroundGuid,        &GenerateGround},
};
} // namespace

const Mesh* PrimitiveGenerator::CachedMeshByGuid(const GUID& guid)
{
    if (!IsPrimitive(guid))
        return nullptr;

    // Each mesh lives behind its own allocation, so an insertion that moves the map's entries
    // leaves the pointers handed out before it valid.
    static std::mutex s_Mutex;
    static FlatMap<GUID, std::unique_ptr<Mesh>> s_Cache;

    std::lock_guard lock(s_Mutex);
    if (const std::unique_ptr<Mesh>* cached = s_Cache.Find(guid))
        return cached->get();

    Mesh mesh = GenerateByGuid(guid);
    if (mesh.Vertices.empty())
        return nullptr;
    return s_Cache.InsertOrAssign(guid, std::make_unique<Mesh>(std::move(mesh))).get();
}

Mesh PrimitiveGenerator::GenerateByGuid(const GUID& guid)
{
    // GUID::Derive hashes a string, and device-rebuild recovery consults this for
    // every entry with no resident asset — resolve the table's identities once.
    static const std::array<GUID, std::size(kPrimitiveDefs)> kGuids = [] {
        std::array<GUID, std::size(kPrimitiveDefs)> guids{};
        for (size_t i = 0; i < std::size(kPrimitiveDefs); ++i)
            guids[i] = kPrimitiveDefs[i].Guid();
        return guids;
    }();

    for (size_t i = 0; i < kGuids.size(); ++i)
    {
        if (kGuids[i] == guid)
            return kPrimitiveDefs[i].Generate();
    }
    return Mesh{};
}

// --- RegisterAll ---

void PrimitiveGenerator::RegisterAll(RenderServices& rs)
{
    auto& meshReg = rs.GetMeshGPURegistry();

    for (const PrimitiveDef& def : kPrimitiveDefs)
    {
        Rendering::MeshGPUKey key{def.Guid(), 0};
        Mesh mesh = def.Generate();
        // Retain the CPU copy: these are generated meshes with no ModelAsset
        // behind them, so a consumer that reads geometry back on the CPU can
        // reach them ONLY through the registry's own mirror. Without it the
        // DDGI software lane builds a BVH containing no primitives at all —
        // a scene built from cubes and planes then produces zero GI, silently,
        // because that lane omits meshes it cannot resolve rather than failing.
        // A few KB for the small meshes, about 1 MB for the Ground.
        meshReg.RegisterSubmesh(key, mesh, /*retainCpuMesh=*/true);
    }

    // Register a default PBR material for primitives and fallback usage.
    // Uses standard_pbr (same as glTF models) so shader variant caches are
    // shared — primitives pre-warm the variants that models need.
    if (!rs.Materials().Registry().Find(DefaultMaterialGuid()))
    {
        MaterialDocument doc = MaterialDocument::CreateDefaultPBR("Default");
        rs.RegisterAndPrewarmMaterial(DefaultMaterialGuid(), doc);
    }

    if (!rs.Materials().Registry().Find(ReflectionProbeTestMaterialGuid()))
    {
        MaterialDocument doc = MaterialDocument::CreateDefaultPBR("Reflection Probe Test");
        doc.properties["baseColor"] = std::vector<float>{0.82f, 0.9f, 1.0f, 1.0f};
        doc.properties["metallic"] = 1.0f;
        doc.properties["roughness"] = 0.04f;
        rs.RegisterAndPrewarmMaterial(ReflectionProbeTestMaterialGuid(), doc);
    }
}

} // namespace Engine::Renderer
} // namespace GameEngine
