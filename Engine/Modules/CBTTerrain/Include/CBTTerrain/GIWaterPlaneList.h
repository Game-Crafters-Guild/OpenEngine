#pragma once

#include "Mathematics/Vector2.h"
#include "Mathematics/Vector4.h"
#include "Types/Color.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace GameEngine::CBTTerrain
{

/// Maximum analytic water plane records uploaded per world for GI tracing (GI after-release survey, trace scene).
inline constexpr uint32_t kGIMaxWaterPlanes = 64u;
/// Maximum XZ vertices per polygonal water body (matches OceanWaterBody / kMaxOceanClipPolygonPoints).
inline constexpr uint32_t kGIMaxWaterPolygonVertices = 8u;
/// Total XZ vertex capacity packed across all polygon water planes (2 vertices per Vector4).
inline constexpr uint32_t kGIMaxWaterTotalPolygonVertices = kGIMaxWaterPlanes * kGIMaxWaterPolygonVertices;

/// Footprint test shape for one analytic water plane record.
enum class GIWaterPlaneShape : uint32_t
{
    Unbounded = 0u,
    Box = 1u,
    Polygon = 2u,
};

/// 16-byte GPU header for the water plane SSBO (std140/std430 mirror of GE_GIWaterPlaneBuffer).
struct GIWaterPlaneHeaderGPU
{
    uint32_t PlaneCount = 0u;
    uint32_t PolygonVertCount = 0u;
    uint32_t Flags = 0u;
    uint32_t Reserved = 0u;
};
static_assert(sizeof(GIWaterPlaneHeaderGPU) == 16u);

/// 64-byte GPU record for one analytic calm water plane (std140/std430 mirror of GE_GIWaterPlaneRecord).
struct GIWaterPlaneRecordGPU
{
    // x = surfaceY (meters), y = shape (0=unbounded, 1=box, 2=polygon),
    // z = first polygon vertex index, w = polygon vertex count (3..8).
    Mathematics::Vector4 PlaneMeta{};
    // Box: centerX, centerZ, halfExtentX, halfExtentZ (anchor-relative).
    // Polygon: aabbMinX, aabbMinZ, aabbMaxX, aabbMaxZ (fast reject).
    Mathematics::Vector4 BoundsXZ{};
    // rgb = linear diffuse bounce color, a = tie-break priority (higher wins on coplanar hits).
    Mathematics::Vector4 BaseColorPriority{};
    // Reserved optical properties (x = roughness, y = IOR, z = shallowBlend, w = 0).
    Mathematics::Vector4 Optics{};
};
static_assert(sizeof(GIWaterPlaneRecordGPU) == 64u);

/// Complete fixed-layout GPU SSBO payload for analytic water plane tracing (8,208 B).
struct GIWaterPlaneBufferGPU
{
    GIWaterPlaneHeaderGPU Header{};
    std::array<GIWaterPlaneRecordGPU, kGIMaxWaterPlanes> Planes{};
    // Two XZ vertices packed per Vector4: xy = vertex 2k, zw = vertex 2k + 1.
    std::array<Mathematics::Vector4, kGIMaxWaterTotalPolygonVertices / 2u> PolygonVertPairs{};
};
static_assert(sizeof(GIWaterPlaneBufferGPU) == 16u + kGIMaxWaterPlanes * 64u + (kGIMaxWaterTotalPolygonVertices / 2u) * 16u);
static_assert(offsetof(GIWaterPlaneBufferGPU, Planes) == 16u);
static_assert(offsetof(GIWaterPlaneBufferGPU, PolygonVertPairs) == 16u + kGIMaxWaterPlanes * 64u);

/// Rectangular water body footprint in trace anchor-relative XZ.
struct GIWaterBoxInput
{
    Mathematics::Vector2 CenterXZ{};
    Mathematics::Vector2 HalfExtentXZ{};
    float SurfaceY = 0.0f;
    ColorLinear BaseColor{0.1425f, 0.24f, 0.3225f, 1.0f};
    int32_t Priority = 0;
};

/// Polygonal water body footprint (3..8 vertices) in trace anchor-relative XZ.
struct GIWaterPolygonInput
{
    float SurfaceY = 0.0f;
    ColorLinear BaseColor{0.1425f, 0.24f, 0.3225f, 1.0f};
    int32_t Priority = 0;
    uint32_t VertexCount = 0u;
    std::array<Mathematics::Vector2, kGIMaxWaterPolygonVertices> VerticesXZ{};
};

/// Water material override zone in trace anchor-relative XZ (higher priority overrides lower).
struct GIWaterMaterialZoneInput
{
    Mathematics::Vector4 BoundsMinMaxXZ{};
    uint32_t VertexCount = 0u;
    std::array<Mathematics::Vector2, kGIMaxWaterPolygonVertices> VerticesXZ{};
    ColorLinear BaseColor{0.1425f, 0.24f, 0.3225f, 1.0f};
    int32_t Priority = 0;
};

/// Engine-agnostic snapshot of scene water planes fed to BuildGIWaterPlaneBuffer.
struct GIWaterSceneInput
{
    bool HasOcean = false;
    bool ConstrainSurface = false;
    float OceanSeaLevel = 0.0f;
    ColorLinear OceanBaseColor{0.1425f, 0.24f, 0.3225f, 1.0f};
    bool HasFallbackPlane = false;
    float FallbackSeaLevel = 0.0f;
    ColorLinear FallbackBaseColor{0.1425f, 0.24f, 0.3225f, 1.0f};
    /// When false, suppresses the >64-record drop warning (used for re-anchor rebuilds of unchanged content).
    bool LogOverflowWarning = true;
    std::vector<GIWaterBoxInput> Boxes;
    std::vector<GIWaterPolygonInput> Polygons;
    std::vector<GIWaterMaterialZoneInput> MaterialZones;
};

/// Blends ocean deep color gently toward shallow color for a calm diffuse GI water albedo.
ColorLinear ResolveGIWaterBaseColor(const ColorLinear& deepColor, const ColorLinear& shallowColor);

/// Packs `input` into the GPU SSBO buffer `out` (up to kGIMaxWaterPlanes records).
void BuildGIWaterPlaneBuffer(const GIWaterSceneInput& input, GIWaterPlaneBufferGPU& out);

} // namespace GameEngine::CBTTerrain
