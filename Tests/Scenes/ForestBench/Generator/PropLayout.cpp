#include "PropLayout.h"

#include "BenchMesh.h"

#include "Mathematics/Angle.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Transcendental.h"

#include <algorithm>
#include <cmath>

namespace GameEngine::ForestBench
{
namespace
{

using Mathematics::ToRadians;

// The column of row i (kind * 5 + size) is at -38 + 4 i degrees from +Z, inside a 16:9 view.
constexpr float kFirstColumnDegrees = -38.0f;
constexpr float kColumnStepDegrees = 4.0f;
// The three objects of a row stand this far apart on the row's circle around the eye.
constexpr float kObjectStepDegrees = 0.4f;

// The first cascade's casters stand this far from the building's center, past its ledges; each next
// cascade's row starts kCasterRowStep farther, and its casters stand kCasterStep apart. Meters.
constexpr float kFirstCasterOffset = 12.0f;
constexpr float kCasterRowStep = 4.0f;
constexpr float kCasterStep = 1.0f;

} // namespace

PropSphere MeshSphere(const BenchMesh& mesh)
{
    Mathematics::AABB box = Mathematics::AABB::Empty();
    for (const Mathematics::Vector3& point : mesh.Positions())
        box.Expand(point);
    const Mathematics::BoundingBox bounds = Mathematics::BoundingBox::FromMinMax(box.min, box.max);
    return {bounds.Radius(), bounds.center.y};
}

float ReferenceDistanceForSize(float radius, float sizePx)
{
    // A sphere at distance d spans 2 r / (2 d tan(fov / 2)) of the view's height.
    // The engine's own Sin and Cos give the same bytes on every platform.
    const float halfFov = ToRadians(0.5f * kReferenceVerticalFovDegrees);
    const float halfFovTangent = Math::Sin(halfFov) / Math::Cos(halfFov);
    return radius * kReferenceViewHeightPx / (halfFovTangent * sizePx);
}

PropLayout LayoutProps(const std::array<PropSphere, kPropKindCount>& spheres)
{
    PropLayout layout;
    for (std::uint32_t kind = 0; kind < kPropKindCount; ++kind)
    {
        const PropSphere& sphere = spheres[kind];
        for (std::uint32_t size = 0; size < kPropRowSizesPx.size(); ++size)
        {
            const float sizePx = kPropRowSizesPx[size];
            const float distance = ReferenceDistanceForSize(sphere.Radius, sizePx);
            // The eye and the sphere's center differ in height, so the ground distance is a little shorter.
            const float rise = sphere.CenterHeight - kSizesPoseEyeHeight;
            const float ground = std::sqrt(distance * distance - rise * rise);
            const float column =
                kFirstColumnDegrees + kColumnStepDegrees * static_cast<float>(kind * kPropRowSizesPx.size() + size);
            for (std::uint32_t object = 0; object < kPropObjectsPerRow; ++object)
            {
                const float offset = kObjectStepDegrees * (static_cast<float>(object) - 1.0f);
                const float angle = ToRadians(column + offset);
                const Mathematics::Vector3 position(ground * Math::Sin(angle), 0.0f, ground * Math::Cos(angle));
                layout.Objects.push_back({static_cast<PropKind>(kind), sizePx, position});
                layout.HalfExtent = std::max({layout.HalfExtent, std::fabs(position.x), std::fabs(position.z)});
            }
        }
    }
    return layout;
}

std::vector<CasterPlacement> LayoutCascadeCasters(const PropSphere& crate)
{
    // Across the view: at right angles to the poses' bearing, on the side away from the sun's shadows.
    const float bearing = ToRadians(kBuildingPoseBearingDegrees);
    const Mathematics::Vector3 across(Math::Sin(bearing), 0.0f, -Math::Cos(bearing));
    std::vector<CasterPlacement> casters;
    for (std::uint32_t cascade = 0; cascade < kCascadeTexelWidths.size(); ++cascade)
    {
        for (std::uint32_t size = 0; size < kCasterSizesInTexels.size(); ++size)
        {
            const float diameter = kCasterSizesInTexels[size] * kCascadeTexelWidths[cascade];
            const float offset = kFirstCasterOffset + kCasterRowStep * static_cast<float>(cascade) +
                                 kCasterStep * static_cast<float>(size);
            casters.push_back({cascade, kCasterSizesInTexels[size], diameter / (2.0f * crate.Radius), across * offset});
        }
    }
    return casters;
}

} // namespace GameEngine::ForestBench
