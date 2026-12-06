#pragma once

#include "Types/Types.h"

namespace GameEngine::Components { struct SplineExtrude; }
namespace GameEngine::ECS { class World; }
namespace GameEngine::Mathematics { struct AABB; struct WorldPosition; }
namespace GameEngine::TerrainECS { class TerrainModifierSystem; }

namespace GameEngine::SplineRecipes
{

// Conform rays start this far above the sample and probe straight down, in meters.
inline constexpr float32 kConformRayLift = 100.0f;
inline constexpr float32 kConformRayMaxDistance = 1000.0f;

// A digest of the terrain set in `reach` (GroundReach): per terrain that meets it, the pick inputs, the heightfield
// and the page source's identity; the planets' layers; with `modifierSystem`, the bakes in the reach. Mesh ground,
// a planet's radius and relief, the pages and the overlay are not in it. A null `modifierSystem` conforms by raycast.
[[nodiscard]] uint64 ConformTerrainSetRevision(ECS::World& world,
                                               const TerrainECS::TerrainModifierSystem* modifierSystem,
                                               const Mathematics::AABB& reach);

// How far from its centerline an extrude reads the ground, in meters: the strip with its shoulders,
// verges and offset, or the fill's search reach (MaxHalfWidth), and kGroundReadSlackMetres.
[[nodiscard]] float32 ExtrudeGroundReach(const Components::SplineExtrude& recipe);

// `frameBox`, a box in the build frame of `anchor`, as a 32-bit world box: the reach that the ground digests, the
// ground watch and the readiness compare with the terrains' 32-bit world rectangles. Each edge rounds once, by at
// most half a 32-bit step at its distance (15.6 mm at 300 km), inside kGroundReadSlackMetres and
// kConformHoldMarginMetres. With the anchor 0 it returns `frameBox` bit for bit.
[[nodiscard]] Mathematics::AABB WorldReachOf(const Mathematics::WorldPosition& anchor,
                                             const Mathematics::AABB& frameBox);

} // namespace GameEngine::SplineRecipes
