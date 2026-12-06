#pragma once

#include "Mathematics/Vector3.h"

#include <array>
#include <cstdint>
#include <vector>

namespace GameEngine::ForestBench
{

class BenchMesh;

/// The view that the prop rows are sized for: 1080 pixels tall with a vertical field of view of
/// 60 degrees. A view of another height H sees every size scaled by H / 1080.
inline constexpr float kReferenceViewHeightPx = 1080.0f;
inline constexpr float kReferenceVerticalFovDegrees = 60.0f;

/// The eye of the `sizes` pose of the prop scene, in meters; the pose looks along +Z.
inline constexpr float kSizesPoseEyeHeight = 1.7f;

/// The sizes, in pixels of the reference view, of a kind's rows seen from the `sizes` pose: two rows
/// above a size cull of 1.5 px, one on it and two clearly below it.
inline constexpr std::array<float, 5> kPropRowSizesPx = {3.0f, 2.0f, 1.5f, 1.2f, 1.0f};

/// The objects of one row.
inline constexpr std::uint32_t kPropObjectsPerRow = 3;

/// The prop scene's saplings are tree_v0 at this scale, so the farthest row stands inside the Scene
/// View's default far clip of 3,000 m from every step of the `retreat` flight. A full-size tree is
/// 1.5 px across only at about 13.6 km.
inline constexpr float kSaplingScale = 0.12f;

/// The kinds of object in the prop scene, in the order of their columns from left to right.
enum class PropKind : std::uint8_t
{
    Sapling,
    Pole,
    Crate,
    Lamp,
};
inline constexpr std::uint32_t kPropKindCount = 4;

/// The bounding sphere of a kind's placed object as the renderer measures it: the sphere around the box
/// of its mesh's vertices, times the object's scale. For a sapling it is the sphere of the leaves, the
/// larger part. Meters.
struct PropSphere
{
    float Radius = 0.0f;
    /// The height of the sphere's center above the object's ground point.
    float CenterHeight = 0.0f;
};

/// One object of the prop scene, standing on y = 0 at `Position`.
struct PropPlacement
{
    PropKind Kind = PropKind::Crate;
    /// The projected diameter of its bounding sphere from the `sizes` pose, in reference pixels.
    float SizePx = 0.0f;
    Mathematics::Vector3 Position;
};

/// The objects of the prop scene: per kind, a row of three objects for each of `kPropRowSizesPx`. Each
/// (kind, size) row is a column of its own, 4 degrees apart, so no row hides another.
struct PropLayout
{
    /// The distance from the origin to the farthest object along X or Z, in meters.
    float HalfExtent = 0.0f;
    std::vector<PropPlacement> Objects;
};

/// The sphere the renderer bounds `mesh` with: the sphere around the box of its vertices.
PropSphere MeshSphere(const BenchMesh& mesh);

/// The distance at which a sphere of `radius` spans `sizePx` pixels of the reference view.
float ReferenceDistanceForSize(float radius, float sizePx);

PropLayout LayoutProps(const std::array<PropSphere, kPropKindCount>& spheres);

/// The building scene's poses stand on the side of the building whose horizontal direction from the
/// building is this many degrees from +X toward +Z. The sun's shadows then fall across the view.
inline constexpr float kBuildingPoseBearingDegrees = 30.0f;

/// The texel width, in meters, of the cascade that holds the building at the poses `cascade0` to
/// `cascade3`, read in a 16:9 view with a vertical field of view of 60 degrees, the default shadow
/// settings and 2,048 texel cascades (twice each cascade's half extent over 2,048).
inline constexpr std::array<float, 4> kCascadeTexelWidths = {0.04296875f, 0.09375f, 0.15625f, 0.21875f};

/// The bounding sphere diameters of each cascade's casters, in that cascade's texels.
inline constexpr std::array<float, 3> kCasterSizesInTexels = {0.5f, 1.0f, 2.0f};

/// One small caster of the building scene: a crate scaled so its bounding sphere is `SizeInTexels`
/// texels of cascade `Cascade` across, standing on y = 0 at `Position`.
struct CasterPlacement
{
    std::uint32_t Cascade = 0;
    float SizeInTexels = 0.0f;
    float Scale = 1.0f;
    Mathematics::Vector3 Position;
};

/// The small casters of the building scene: for each cascade, one per `kCasterSizesInTexels`, in a row
/// across the poses' view on the side away from the building's shadow, so each stands at the building's
/// depth in every pose. `crate` is the sphere of the crate mesh.
std::vector<CasterPlacement> LayoutCascadeCasters(const PropSphere& crate);

} // namespace GameEngine::ForestBench
