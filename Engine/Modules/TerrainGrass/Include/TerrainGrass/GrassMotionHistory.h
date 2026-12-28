#pragma once

#include "Rendering/Camera/CameraTypes.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <array>
#include <optional>

namespace GameEngine::TerrainGrass
{

/// The terrain the placement of one frame stood its blades on, by the placement gate's inputs
/// (GrassPlacementElisionInputs): a change of any value can move the ground under a blade.
struct GrassTerrainEntry
{
    uint64 ContentEpoch = 0;
    uint64 SurfacePageIdentity = 0;
    uint64 PageDeviceEpoch = 0;
    uint64 PageWindowSerial = 0;

    bool operator==(const GrassTerrainEntry&) const = default;
};

/// What the grass of one view read in one frame: the frame, the terrain params element whose wind volumes the
/// wind kernel took, and the terrain under the blades.
struct GrassEndpointRecord
{
    /// RGFrame::FrameIndex of the view's frame stream (ViewTemporalSample::FrameIndex).
    uint64 FrameIndex = 0;
    /// The params ring element (TerrainRenderFeature::GetLastTerrainParamsSlot) and the extraction frame that wrote
    /// it (TerrainRenderFeature::GetTerrainParamsExtractionFrame).
    uint32 ParamsSlot = 0;
    uint32 ParamsExtractionFrame = 0;
    GrassTerrainEntry Terrain{};
};

/// The grass records of each view's last frames, so the previous motion endpoint of a view reads the wind volumes of
/// the frame that view last rendered, not of the last application frame. Two views that render at different frames
/// each keep their own records.
class GrassMotionHistory
{
public:
    /// Stores `current` for `viewId` and returns the view's record of frame `previousFrameIndex`, its previous
    /// rendered frame (ViewTemporalSample::FrameIndex). Empty when the view has no previous rendered frame or
    /// stored no record at that frame.
    std::optional<GrassEndpointRecord> Advance(Rendering::ViewId viewId, const GrassEndpointRecord& current,
                                               std::optional<uint64> previousFrameIndex);

private:
    // A view's last records. A declared frame can be abandoned before it renders, so the previous rendered frame
    // is not always the last record; a view that abandons more frames in a row than this loses its previous record.
    static constexpr uint32 kRecordsPerView = 4u;

    struct ViewRecords
    {
        std::array<GrassEndpointRecord, kRecordsPerView> Records{};
        std::array<bool, kRecordsPerView> Stored{};
        uint32 Next = 0;
    };
    FlatMap<Rendering::ViewId, ViewRecords> m_Views;
};

/// Whether the grass of `current` can form its previous endpoint from `previous`. The terrain under the blades is
/// the same: the previous endpoint stands a blade on this frame's ground, so a height edit or a page change refuses
/// it for one frame. The params element of `previous` still holds that frame's wind volumes: at most
/// kTerrainParamsMaxPreviousFrameGap extraction frames old, and not rewritten since
/// (`extractionFrameHeldByPreviousSlot` is GetTerrainParamsExtractionFrame of the previous slot, read now).
bool GrassPreviousEndpointUsable(const GrassEndpointRecord& previous, const GrassEndpointRecord& current,
                                 uint32 extractionFrameHeldByPreviousSlot);

} // namespace GameEngine::TerrainGrass
