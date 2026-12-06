#include "PropModels.h"

namespace GameEngine::ForestBench
{
namespace
{

using Mathematics::Vector2;
using Mathematics::Vector3;

constexpr float kCrateSide = 0.5f;
constexpr float kLampSide = 0.3f;
constexpr float kPoleHeight = 2.5f;
constexpr float kPoleRadius = 0.06f;
constexpr std::uint32_t kPoleSides = 8;

constexpr float kBuildingHalfWidth = 6.0f;
constexpr float kBuildingHeight = 15.0f;
// The ledges stand out from the wall by this much, so their undersides shade the wall below them.
constexpr float kLedgeOverhang = 0.6f;
constexpr float kLedgeThickness = 0.25f;
constexpr float kLedgeHeights[] = {5.0f, 10.0f};
// Fins: thin posts along every roof edge, finer than a cascade texel at range.
constexpr float kFinSpacing = 0.5f;
constexpr float kFinSide = 0.12f;
constexpr float kFinHeight = 2.0f;
constexpr auto kFinsPerEdge = static_cast<std::uint32_t>(2.0f * kBuildingHalfWidth / kFinSpacing);
// The mast: four legs on a square, joined by a ring of braces at each tier.
constexpr float kMastHalfSide = 0.5f;
constexpr float kMastHeight = 8.0f;
constexpr float kMastMemberRadius = 0.05f;
constexpr std::uint32_t kMastMemberSides = 6;
constexpr std::uint32_t kMastTiers = 8;

// Every `stride`-th fin along each roof edge, inside the wall's outer face.
void AddFins(BenchMesh& mesh, std::uint32_t stride)
{
    const float outer = kBuildingHalfWidth;
    const float inner = kBuildingHalfWidth - kFinSide;
    const float bottom = kBuildingHeight;
    const float top = kBuildingHeight + kFinHeight;
    for (std::uint32_t fin = 0; fin < kFinsPerEdge; fin += stride)
    {
        const float along = -kBuildingHalfWidth + kFinSpacing * (static_cast<float>(fin) + 0.5f);
        const float low = along - kFinSide * 0.5f;
        const float high = along + kFinSide * 0.5f;
        mesh.AddBox(Vector3(inner, bottom, low), Vector3(outer, top, high));
        mesh.AddBox(Vector3(-outer, bottom, low), Vector3(-inner, top, high));
        mesh.AddBox(Vector3(low, bottom, inner), Vector3(high, top, outer));
        mesh.AddBox(Vector3(low, bottom, -outer), Vector3(high, top, -inner));
    }
}

// The four legs, and a ring of four braces at every `braceStride`-th tier; 0 adds no braces.
void AddMast(BenchMesh& mesh, std::uint32_t braceStride)
{
    // The legs on the roof, as (x, z).
    constexpr std::uint32_t kLegCount = 4;
    const Vector2 corners[kLegCount] = {Vector2(-kMastHalfSide, -kMastHalfSide), Vector2(kMastHalfSide, -kMastHalfSide),
                                        Vector2(kMastHalfSide, kMastHalfSide), Vector2(-kMastHalfSide, kMastHalfSide)};
    for (const Vector2& corner : corners)
        mesh.AddTube(Vector3(corner.x, kBuildingHeight, corner.y),
                     Vector3(corner.x, kBuildingHeight + kMastHeight, corner.y), kMastMemberRadius,
                     kMastMemberRadius, kMastMemberSides, 1);
    if (braceStride == 0)
        return;
    const float tierHeight = kMastHeight / static_cast<float>(kMastTiers);
    for (std::uint32_t tier = braceStride; tier <= kMastTiers; tier += braceStride)
    {
        const float y = kBuildingHeight + tierHeight * static_cast<float>(tier);
        for (std::uint32_t side = 0; side < kLegCount; ++side)
        {
            const Vector2& from = corners[side];
            const Vector2& to = corners[(side + 1) % kLegCount];
            mesh.AddTube(Vector3(from.x, y, from.y), Vector3(to.x, y, to.y), kMastMemberRadius, kMastMemberRadius,
                         kMastMemberSides, 1);
        }
    }
}

BenchMesh MakeCube(float side)
{
    BenchMesh mesh;
    const float half = side * 0.5f;
    mesh.AddBox(Vector3(-half, 0.0f, -half), Vector3(half, side, half));
    return mesh;
}

} // namespace

BenchMesh MakeCrateMesh()
{
    return MakeCube(kCrateSide);
}

BenchMesh MakePoleMesh()
{
    BenchMesh mesh;
    mesh.AddTube(Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, kPoleHeight, 0.0f), kPoleRadius, kPoleRadius, kPoleSides, 1);
    return mesh;
}

BenchMesh MakeLampMesh()
{
    return MakeCube(kLampSide);
}

BenchMesh MakeBuildingLevel(std::uint32_t level)
{
    // The fin stride and the brace stride of each level; 0 drops the part.
    constexpr std::uint32_t kFinStride[kBuildingLevelCount] = {1, 2, 4, 0};
    constexpr std::uint32_t kBraceStride[kBuildingLevelCount] = {1, 2, 0, 0};
    BenchMesh mesh;
    mesh.AddBox(Vector3(-kBuildingHalfWidth, 0.0f, -kBuildingHalfWidth),
                Vector3(kBuildingHalfWidth, kBuildingHeight, kBuildingHalfWidth));
    const float ledge = kBuildingHalfWidth + kLedgeOverhang;
    for (const float height : kLedgeHeights)
        mesh.AddBox(Vector3(-ledge, height, -ledge), Vector3(ledge, height + kLedgeThickness, ledge));
    if (kFinStride[level] != 0)
        AddFins(mesh, kFinStride[level]);
    if (level < kBuildingLevelCount - 1)
        AddMast(mesh, kBraceStride[level]);
    return mesh;
}

} // namespace GameEngine::ForestBench
