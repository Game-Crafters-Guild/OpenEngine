#include "TerrainGrass/GrassPlacementElisionInputs.h"

#include "Terrain/TerrainTypes.h"

#include <cstddef>

namespace GameEngine::TerrainGrass
{

namespace
{

// Length-prefixed, so a span that shrank while its remaining bytes stayed equal cannot compare
// equal to the longer one it followed.
void AppendSpan(Rendering::ElisionInputBlob& blob, std::span<const uint8> bytes)
{
    blob.Append(static_cast<uint64>(bytes.size()));
    blob.AppendBytes(bytes.data(), bytes.size());
}

// The wind pass reads the current parameters even when the view keeps its placement.
// Skip just the wind strength and the three consecutive response fields in each uploaded row.
void AppendPlacementRows(Rendering::ElisionInputBlob& blob, std::span<const uint8> rows)
{
    using Row = Terrain::TerrainGPUParams;
    constexpr size_t kStrength = offsetof(Row, GrassWindStrength);
    constexpr size_t kLayer = offsetof(Row, GrassLayerIndex);
    constexpr size_t kRestingLean = offsetof(Row, GrassWindRestingLean);
    constexpr size_t kSegments = offsetof(Row, GrassBladeSegments);
    static_assert(kLayer - kStrength == sizeof(float32));
    static_assert(kSegments - kRestingLean == 3u * sizeof(float32));

    if (rows.size() % sizeof(Row) != 0)
    {
        AppendSpan(blob, rows);
        return;
    }

    blob.Append(static_cast<uint64>(rows.size()));
    while (!rows.empty())
    {
        blob.AppendBytes(rows.data(), kStrength);
        blob.AppendBytes(rows.data() + kLayer, kRestingLean - kLayer);
        blob.AppendBytes(rows.data() + kSegments, sizeof(Row) - kSegments);
        rows = rows.subspan(sizeof(Row));
    }
}

} // namespace

void BuildGrassPlacementElisionBlob(const GrassPlacementElisionInputs& inputs,
                                    Rendering::ElisionInputBlob& blob)
{
    AppendSpan(blob, inputs.PlaceParams);

    // Field by field: GrassPlacementPlan carries padding, and padding bytes are indeterminate.
    blob.Append(inputs.Plan.Params.NearDensity);
    blob.Append(inputs.Plan.Params.FarRadius);
    blob.Append(inputs.Plan.Params.Falloff);
    blob.Append(inputs.Plan.Params.Seed);
    blob.Append(inputs.Plan.CellSpan);
    blob.Append(inputs.Plan.CellCount);
    blob.Append(inputs.Plan.PlannedCandidates);
    blob.Append(inputs.Plan.Capacity);
    blob.Append(inputs.Plan.Lod1StartDistance);
    blob.Append(static_cast<uint8>(inputs.Plan.RangeReduced ? 1u : 0u));

    AppendPlacementRows(blob, inputs.TerrainParams);
    AppendSpan(blob, inputs.TerrainMaterials);
    blob.Append(inputs.TerrainContentEpoch);

    blob.Append(inputs.SurfacePageIdentity);
    blob.Append(inputs.PageDeviceEpoch);
    blob.Append(inputs.PageWindowSerial);
    blob.Append(inputs.SurfacePlanes);

    blob.Append(static_cast<uint64>(inputs.SeededIndirectWords.size()));
    for (const uint32 word : inputs.SeededIndirectWords)
        blob.Append(word);
}

} // namespace GameEngine::TerrainGrass
