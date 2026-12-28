#pragma once

#include "ECS/ECS.h"
#include "TerrainECS/TerrainColorMap/TerrainColorMap.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <memory>
#include <span>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Components
{
struct Terrain;
struct WorldTransform;
}

namespace GameEngine::TerrainECS
{

class TerrainModifierStackFrames;
class TerrainBakeFrame;
class TerrainService;
struct FrameGroundDirt;
struct ModifierStack;
struct ResolvedModifier;
struct TerrainData;
struct TiledRenderExtent;
struct TiledTerrainData;

// Keeps every planar terrain's colour map in step with its writers: the splat (through the
// splat-change markers every splat writer sets), the grass's ground write, the grass control
// field's region scales and the colour zones. Run by the modifier system after its bakes.
//
// An untiled terrain composes one map on its sample lattice. A tiled terrain composes one map
// per streamed tile on the tile's lattice; an atlas-backed one adds a coarse map over the whole
// terrain, composed on the coarse splat (whose unstreamed texels read splat layer 0), so the
// written soil continues past the resident window. A terrain whose unified textures fit composes
// a unified map assembled from the tiles.
//
// An edit composes the texels it reached: the map's record of its sources names them. A change of the ground
// write, the size or the place of the terrain composes every texel.
//
// While an interactive edit runs (a gizmo or inspector drag) the maps wait and recompose once it
// settles.
class TerrainColorMapBaker
{
public:
    // The ground write the terrain entity's grass asks for: on when the terrain is planar and its
    // TerrainGrass is present, enabled, places blades and has a Darken Ground above 0.
    static TerrainColorGroundWrite ResolveGroundWrite(const ECS::World& world, ECS::EntityHandle terrainEntity);

    // The compose inputs of an untiled terrain whose lattice corner sits at (originX, originZ), with the exact world
    // positions of its columns and rows (FillExactGridAxes; empty inside the near band).
    static TerrainColorComposeInputs SingleTerrainInputs(const TerrainData& data, float32 originX, float32 originZ,
                                                         std::span<const float64> exactX,
                                                         std::span<const float64> exactZ,
                                                         const TerrainColorGroundWrite& write,
                                                         std::span<const ResolvedModifier> zones);

    // What a map composed from these inputs depends on besides its splat: a change of any of them
    // recomposes the whole map. `zonesStamp` folds every colour zone's state.
    static uint64 InputsStamp(const TerrainColorComposeInputs& inputs, uint64 grassFieldVersion, uint64 zonesStamp);

    // The zones' state `zonesStamp` of a stack in `frame`, with the frame's anchor and exact corner: a terrain that
    // moves by whole sectors keeps its frame corner and moves its zones in the frame, and a terrain that moves by less
    // than a 32-bit step moves its exact positions, so the map composes again.
    static uint64 FrameZonesStamp(uint64 zonesStamp, const TerrainBakeFrame& frame);

    // Recompose an untiled terrain's map where its inputs or its splat changed, and consume the
    // terrain's splat-change markers.
    static void UpdateSingle(TerrainData& data, const TerrainColorComposeInputs& inputs, uint64 stamp);

    // Composes each planar terrain's map from the colour zones of the stack in its bake frame (`frames`). A tile
    // composes again only over the splat rect it records, and a large compose runs in row bands on `pool`; a null
    // pool composes on the calling thread.
    void Update(ECS::World& world, TerrainService& service, const TerrainModifierStackFrames& frames,
                JobSystem::WorkStealingThreadPool* pool);

private:
    friend struct TerrainColorMapBakerTestAccess;

    struct TiledState
    {
        uint64 Revision = ~0ull;
        uint64 Stamp = 0;
        // The newest gather whose colour zones are those that the maps show, so no older gather stays alive.
        std::shared_ptr<const ModifierStack> Stack;
    };

    // Composes the map of one terrain that the query of Update reaches.
    void UpdateTerrain(ECS::World& world, TerrainService& service, const TerrainModifierStackFrames& frames,
                       ECS::EntityHandle entity, const Components::Terrain& terrain,
                       const Components::WorldTransform& transform, JobSystem::WorkStealingThreadPool* pool);

    // Composes the maps of a tiled terrain from the zones of `stack` (in the terrain's bake frame) and writes into
    // `state` what they compose from. A change of the splat, the grass or a zone composes only the texels it reached.
    // `state` is an entry of m_Tiled, so the function adds no entry to m_Tiled and erases none.
    void UpdateTiledTerrain(TiledTerrainData& tiled, TiledState& state, const TerrainService& service,
                            const TerrainBakeFrame& frame, const TerrainColorGroundWrite& write,
                            const std::shared_ptr<const ModifierStack>& stack,
                            JobSystem::WorkStealingThreadPool* pool);

    // Makes `state` hold the gathered stack of `stack` and writes into `dirt` the ground where its zones differ from
    // those that the maps show. False when that ground is not known: there was no stack, or no difference was found.
    static bool TakeZoneChanges(TiledState& state, const std::shared_ptr<const ModifierStack>& stack,
                                const TerrainService& service, const TerrainBakeFrame& frame, FrameGroundDirt& dirt);

    // Composes the coarse map of an atlas-backed terrain on its coarse splat (m_CoarseSplat). `exactX` and
    // `exactZ` receive the exact axes of the coarse lattice; the caller owns their buffers.
    void ComposeCoarseMap(TiledTerrainData& tiled, const TerrainBakeFrame& frame, const TiledRenderExtent& extent,
                          const TerrainColorGrassSource& terrainGrassSource, const TerrainColorGroundWrite& write,
                          std::span<const ResolvedModifier> zones, std::vector<float64>& exactX,
                          std::vector<float64>& exactZ);

    FlatMap<uint64, TiledState> m_Tiled;
    // The keys of the tiled terrains that the current update reaches. The list keeps its buffer from one
    // update to the next.
    std::vector<uint64> m_Live;
    std::vector<uint8> m_CoarseSplat;
};

} // namespace GameEngine::TerrainECS
