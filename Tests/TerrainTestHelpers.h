#pragma once

#include "Core/CpuProfiler.h"
#include "TerrainECS/TerrainGpuBake.h"
#include "Types/Types.h"

#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::Mathematics
{
struct Vector3;
}

namespace GameEngine::ECS
{
struct EntityHandle;
}

namespace GameEngine::TerrainECS
{
class TerrainService;
struct TiledTerrainBase;
struct TiledTerrainData;
struct TiledTerrainHandle;
}

namespace GameEngine::Terrain
{
class HeightfieldData;
}

namespace GameEngine::Components
{
struct Terrain;
struct WorldTransform;
}

namespace GameEngine::TerrainTests
{

/// The relief of an untiled test terrain: fills `heightfield` with the fixture noise and seeds the same
/// samples as a decoded heightmap. A terrain that UseNoiseBaseHeightmap sets up rebakes any region back
/// to this relief. The Generated noise effect reaches tiled terrains only.
void SeedNoiseBaseHeightmap(TerrainECS::TerrainService& service, Terrain::HeightfieldData& heightfield);

/// Sets the base of `terrain` to the heightmap SeedNoiseBaseHeightmap seeds.
void UseNoiseBaseHeightmap(Components::Terrain& terrain);

/// Places the corner of tile (0, 0) of `tiled` at (cornerX, cornerZ) through its writer: a terrain of the
/// config's size, centered half that size from the corner. When the corner, the half size and their sum
/// are 32-bit values, the 32-bit corner is the corner too.
void PlaceTiledTerrainCorner(TerrainECS::TiledTerrainData& tiled, float64 cornerX, float64 cornerZ);

/// The base of a tiled test terrain under a Generated noise effect: the default stack, as the bake reads it.
TerrainECS::TiledTerrainBase GeneratedNoiseBase();

/// The transform of the entity of `terrain` with its corner on the corner of the tiled set `handle`: the position is
/// the terrain's center. The modifier system writes the set's corner from it, and gets back the corner the set holds.
Components::WorldTransform TransformOfATerrainWithItsCornerAt(TerrainECS::TiledTerrainHandle handle,
                                                              const Components::Terrain& terrain);

/// The height, in meters, planet `planet`'s layers add in unit direction `direction`: the level-0 term
/// SurfaceHeightQuery's spherical arm adds to the drawn pages. Zero when the planet has no layer.
float32 PlanetLayerHeight(const TerrainECS::TerrainService& service, ECS::EntityHandle planet,
                          const Mathematics::Vector3& direction);

/// The surface-rule noise at a point in world 32 bits (a frame with the anchor 0): the noise sampler that
/// EvaluateTerrainSurfaceRuleWeight takes.
float32 WorldRuleNoise(float32 worldX, float32 worldZ, float32 frequency, uint32 seed);

/// The CPU profiler's flat samples of one frame, by scope name, from every thread.
using ProfiledFrame = std::vector<std::pair<std::string_view, Profiling::CpuProfiler::Sample>>;

/// Turns the CPU profiler on and starts a frame. The first frame of the process makes the calling thread the
/// profiler's main thread.
void BeginProfiledFrame();

/// Ends the frame that BeginProfiledFrame started, turns the profiler off and returns that frame's samples.
/// A job's scope is in the frame in which the job ended.
ProfiledFrame EndProfiledFrame();

/// The sample of scope `name` in `frame`, or null when the scope did not run in that frame.
const Profiling::CpuProfiler::Sample* FindScope(const ProfiledFrame& frame, std::string_view name);

/// Forces the GPU height-bake test gate to `state` for the enclosing scope and clears the override on exit.
class ScopedGpuBakeOverride
{
public:
    explicit ScopedGpuBakeOverride(int state) { TerrainECS::SetGpuHeightBakeEnabledForTests(state); }
    ~ScopedGpuBakeOverride() { TerrainECS::SetGpuHeightBakeEnabledForTests(-1); }

    ScopedGpuBakeOverride(const ScopedGpuBakeOverride&) = delete;
    ScopedGpuBakeOverride& operator=(const ScopedGpuBakeOverride&) = delete;
};

} // namespace GameEngine::TerrainTests
