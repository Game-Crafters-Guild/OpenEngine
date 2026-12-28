#pragma once

#include "Mathematics/Vector3.h"
#include "Types/Types.h"

#include <span>
#include <string_view>

// One frame of the height pages, driven from the terrain extraction: per tiled terrain, the
// height-source decision (TerrainHeightIsPaged) and, when paged, its page requests; then one
// residency frame for every terrain, handed to the GPU side and the CBT's dirty rects.
namespace GameEngine::Rendering
{
class IDevice;
}

namespace GameEngine::Components
{
struct Terrain;
struct TerrainPlanetRelief;
}

namespace GameEngine::Mathematics
{
struct WorldPosition;
}

namespace GameEngine::ECS
{
struct EntityHandle;
}

namespace GameEngine::PageStreaming
{
struct GeneratedHeightLattice;
}

namespace GameEngine::TerrainECS
{

class TerrainService;
class TerrainRenderFeature;
class TerrainPageFeature;
struct TiledTerrainData;
struct TiledRenderExtent;
struct TerrainHandle;
struct PageRequestCamera;

/// The evaluated height lattice of a tiled terrain: its tile grid and the tile fill's noise or decoded
/// heightmap. The height pages and the surface pages read it. A heightmap lattice has no Heightmap: the
/// caller sets it from TerrainService::ResolveHeightmapMips.
PageStreaming::GeneratedHeightLattice MakeGeneratedHeightLattice(const TiledTerrainData& tiled);

/// The identity of a generated height lattice: equal for two lattices that make the same pages.
uint64 GeneratedHeightIdentity(const PageStreaming::GeneratedHeightLattice& lattice);

/// The height-source inputs of a tiled terrain and its page requests for the exact eyes `cameras` this
/// frame: its CPU pages whenever TerrainHeightHasCpuPages says so, and its GPU pages too when
/// TerrainHeightIsPaged does and there is a view; its surface pages over the wedges of `views` when
/// TerrainSurfaceIsPaged does. `renderTerrain` is the handle the CBT draws it
/// with; `name` is the entity's name for the log lines (empty: its render index);
/// `originY` and `heightScale` place its normalized heights in the world; `targetPixelError` is the
/// terrain's CBT split target; `focalScale` is the largest 1 / tan(vfov / 2) of the views (0 when
/// there is none: the CPU pages only). `device` decides the CBT arm: the narrow arm
/// (CBTDeviceRunsNarrowArm) binds no page table. A terrain this does not request in a frame stops
/// being paged at that frame's UpdateHeightPages. Sets `tiled`'s PageOverlayByteCap (the
/// platform's cap when the terrain has CPU pages, else zero) and logs OverlayRefusal when its
/// overlay is over the cap.
void RequestTiledTerrainPages(TerrainService& service, const Rendering::IDevice* device, TiledTerrainData& tiled,
                              const TiledRenderExtent& extent, const TerrainHandle& renderTerrain,
                              std::string_view name, float32 originY, float32 heightScale, float32 targetPixelError,
                              std::span<const Mathematics::WorldPosition> cameras,
                              std::span<const PageRequestCamera> views, float32 focalScale);

/// Requests the pages of planet entity `planet` for the exact eyes `cameras` and its surface pages over
/// `views`; `center` is its exact world position, which its query, its CPU windows and its page colliders
/// read. A headless host (`device == nullptr`) streams CPU pages only. With no camera or `focalScale` 0
/// the planet stays requested and requests no surface page.
void RequestPlanetHeightPages(TerrainService& service, const Rendering::IDevice* device, ECS::EntityHandle planet,
                              const Mathematics::WorldPosition& center, uint32 renderTerrain, std::string_view name,
                              const Components::Terrain& terrain,
                              const Components::TerrainPlanetRelief& relief,
                              std::span<const Mathematics::WorldPosition> cameras,
                              std::span<const PageRequestCamera> views, float32 focalScale);

/// After every terrain's requests: one residency frame (a terrain not requested this frame stops
/// being paged; `teleport` raises the per-frame upload cap to PageResidencyBudget::UploadsPerFrameTeleport),
/// its uploads and page tables published to `pages` (when non-null), and the rects whose height changed source
/// published into the CBT's dirty-rect accumulator of `terrainFeature` (when non-null), a planet's into
/// `service`'s sphere dirty union.
void UpdateHeightPages(TerrainService& service, TerrainRenderFeature* terrainFeature, TerrainPageFeature* pages,
                       uint64 frameIndex, float32 deltaSeconds, bool teleport, uint32 framesInFlight);

} // namespace GameEngine::TerrainECS
