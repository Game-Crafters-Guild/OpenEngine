#pragma once

#include "Mathematics/Rect.h"
#include "Mathematics/Vector3.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "Types/Types.h"

#include <optional>
#include <vector>

namespace GameEngine::Components { struct SplineExtrude; struct SplinePlacement; }
namespace GameEngine::ECS { class World; }
namespace GameEngine::Spline { class SplineData; }
namespace GameEngine::TerrainECS { class TerrainModifierSystem; }

namespace GameEngine::SplineRecipes
{

// Conform rays start this far above the sample and probe straight down, in meters.
inline constexpr float32 kConformRayLift = 100.0f;
inline constexpr float32 kConformRayMaxDistance = 1000.0f;

// A world height in the frame whose anchor height is `anchorY`. An anchor at height 0 keeps the 32-bit value.
[[nodiscard]] inline float32 FrameHeight(float32 worldHeight, float64 anchorY)
{
    return anchorY == 0.0 ? worldHeight : static_cast<float32>(static_cast<float64>(worldHeight) - anchorY);
}

// The conform ray of `sample` over the heights of the terrains in its column, in the frame of `sample`: it lands on the
// highest ground at or below its start and above its end.
class ConformColumn
{
public:
    explicit ConformColumn(const Mathematics::Vector3& sample) : m_Sample(sample) {}

    // Adds the ground of one terrain. NaN is a hole.
    void Add(float32 height, bool coarse)
    {
        const float32 distance = m_Sample.y + kConformRayLift - height;
        if (!(distance >= 0.0f && distance < m_Distance))
            return;
        m_Distance = distance;
        m_Height = height;
        m_Coarse = coarse;
    }

    // The height that the ray lands on, counted in `tally`.
    std::optional<float32> Landing(ConformMissTally& tally) const
    {
        tally.Record(m_Height.has_value(), /*bvhPending*/ false, m_Sample);
        if (m_Height && m_Coarse)
            ++tally.CoarseHeights;
        return m_Height;
    }

private:
    Mathematics::Vector3 m_Sample;
    float32 m_Distance = kConformRayMaxDistance;
    std::optional<float32> m_Height;
    bool m_Coarse = false;
};

// A digest of the terrain set in `reach` (GroundReach): per terrain that meets it, the pick inputs, the heightfield
// and the page source's identity; the planets' layers; with `modifierSystem`, the bakes in the reach. Mesh ground,
// a planet's radius and relief, the pages and the overlay are not in it. A null `modifierSystem` conforms by raycast.
[[nodiscard]] uint64 ConformTerrainSetRevision(ECS::World& world,
                                               const TerrainECS::TerrainModifierSystem* modifierSystem,
                                               const Mathematics::AABB& reach);

// How far from its centerline an extrude reads the ground, in meters: the strip with its shoulders,
// verges and offset, or the fill's search reach (MaxHalfWidth), and kGroundReadSlackMetres.
[[nodiscard]] float32 ExtrudeGroundReach(const Components::SplineExtrude& recipe);

// How far from its centerline a placement reads the ground, in meters: its lateral offset and jitter, and
// kGroundReadSlackMetres.
[[nodiscard]] float32 PlacementGroundReach(const Components::SplinePlacement& recipe);

// The XZ areas, in the frame of `frameMatrix`, that a run of `data` reads the ground in, `reachMetres` wide on each side of
// it. One area for each segment: the box of a whole run that turns holds pages that no ray reads.
[[nodiscard]] std::vector<Mathematics::Rect> RunGroundAreas(const Spline::SplineData& data,
                                                            const Mathematics::Matrix4x4& frameMatrix,
                                                            float32 reachMetres);

// The surface revision of a Scene conform: the ground revision with the digest of the meshes under the run
// (SceneConformDigest::Value).
[[nodiscard]] uint64 WithSceneDigest(uint64 sceneDigest, uint64 groundRevision);

// `frameBox`, a box in the build frame of `anchor`, as a 32-bit world box: the reach that the ground digests, the
// ground watch and the readiness compare with the terrains' 32-bit world rectangles. Each edge rounds once, by at
// most half a 32-bit step at its distance (15.6 mm at 300 km), inside kGroundReadSlackMetres and
// kConformHoldMarginMetres. With the anchor 0 it returns `frameBox` bit for bit.
[[nodiscard]] Mathematics::AABB WorldReachOf(const Mathematics::WorldPosition& anchor,
                                             const Mathematics::AABB& frameBox);

} // namespace GameEngine::SplineRecipes
