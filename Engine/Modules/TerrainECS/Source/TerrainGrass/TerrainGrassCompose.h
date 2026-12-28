#pragma once

#include "TerrainECS/TerrainGrass/TerrainGrassField.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainGrass/TerrainGrassPatches.h"
#include "Types/Types.h"

#include <atomic>
#include <chrono>
#include <vector>

namespace JobSystem { class WorkStealingThreadPool; }

namespace GameEngine::TerrainECS
{

// Which grass field of a terrain a compose target names.
enum class TerrainGrassFieldOwner : uint8
{
    Single,       // TerrainData::GrassField
    TiledUnified, // TiledTerrainData::GrassUnifiedField
    TiledCoarse,  // TiledTerrainData::GrassCoarseField
    TiledTile     // TerrainTileData::GrassField of one tile
};

// One field of a grass compose. The request names the field by handle and never holds a pointer
// to terrain data, so a terrain or tile removed while the compose runs is simply not found when
// the result is applied.
struct TerrainGrassComposeTarget
{
    TerrainGrassFieldOwner Owner = TerrainGrassFieldOwner::Single;
    TerrainHandle Terrain{};    // Single
    TiledTerrainHandle Tiled{}; // the Tiled owners
    TileCoord Tile{};           // TiledTile
    // The gathered stack in the bake frame of the target's terrain, shared and never written again. The compose
    // reads its GrassModifiers: volumes with grass effects only, so no zone view, mask or rule row.
    std::shared_ptr<const ModifierStack> Stack;
    // The live field when the request was made. A field that no longer matches was replaced
    // meanwhile (a tile streamed out and back in), so the result does not describe it.
    uint64 SourceVersion = 0;
    bool SourceInitialized = false;
    // TiledUnified and TiledCoarse: TiledTerrainData::GrassRegionsActive for the requested stack,
    // set when the result swaps in.
    bool RegionsActive = false;
    // False when the field already shows the requested stack and only records it as applied.
    bool Compose = false;
    // The whole field rather than the texels under the edit.
    bool Entire = false;
    uint32 Width = 0;
    uint32 Height = 0;
    float32 SizeX = 0.0f;
    float32 SizeZ = 0.0f;
    float32 OriginX = 0.0f;
    float32 OriginZ = 0.0f;
    // The exact world position of each column and row, for a field past the near band (FillExactGridAxes).
    std::vector<float64> ExactX;
    std::vector<float64> ExactZ;
    // Entire: a copy of the live field with no pending upload, composed in place by the job.
    TerrainGrassField Field;
    // Not Entire: the texels under the edit, which the landing writes into the live field.
    TerrainGrassPatches Patches;
    std::chrono::duration<float64, std::milli> ComposeTime{};
};

// One grass compose: the fields it writes, the stack of each, and their results. Self-contained, so
// the job that composes it never reads the modifier system or the terrain service, which change or
// go away while it runs.
struct TerrainGrassComposeRequest
{
    std::vector<TerrainGrassComposeTarget> Targets;
};

// Composes every target that asks for it from the grass stack of the target (row bands across
// `jobs` when given). Once `abort` is set, it composes no further target. Legal on a pool worker.
void ComposeTerrainGrassRequest(TerrainGrassComposeRequest& request, JobSystem::WorkStealingThreadPool* jobs,
                                const std::atomic<bool>& abort);

// The live field a target names, or null when its terrain or tile is gone.
TerrainGrassField* FindTerrainGrassField(TerrainService& service, const TerrainGrassComposeTarget& target);

// Writes a composed target into the live field it was requested for: its patches, or its whole field. An upload still
// pending on the live field is kept: its rectangle joins the result's on the same lattice (a resized result already
// uploads whole).
void ApplyTerrainGrassComposeTarget(TerrainGrassComposeTarget& target, TerrainGrassField& live);

} // namespace GameEngine::TerrainECS
