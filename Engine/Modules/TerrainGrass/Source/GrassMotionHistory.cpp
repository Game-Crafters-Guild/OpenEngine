#include "TerrainGrass/GrassMotionHistory.h"

#include "TerrainECS/GrassWindVolumeRing.h"

namespace GameEngine::TerrainGrass
{

std::optional<GrassEndpointRecord> GrassMotionHistory::Advance(Rendering::ViewId viewId,
                                                               const GrassEndpointRecord& current,
                                                               std::optional<uint64> previousFrameIndex)
{
    ViewRecords& view = m_Views.GetOrInsert(viewId);
    std::optional<GrassEndpointRecord> previous;
    uint32 store = view.Next;
    for (uint32 slot = 0; slot < kRecordsPerView; ++slot)
    {
        if (!view.Stored[slot])
            continue;
        if (view.Records[slot].FrameIndex == previousFrameIndex)
            previous = view.Records[slot];
        // A second declare of the same frame replaces its record.
        if (view.Records[slot].FrameIndex == current.FrameIndex)
            store = slot;
    }
    view.Records[store] = current;
    view.Stored[store] = true;
    if (store == view.Next)
        view.Next = (view.Next + 1u) % kRecordsPerView;
    return previous;
}

bool GrassPreviousEndpointUsable(const GrassEndpointRecord& previous, const GrassEndpointRecord& current,
                                 uint32 extractionFrameHeldByPreviousSlot)
{
    if (previous.Terrain != current.Terrain)
        return false;
    if (extractionFrameHeldByPreviousSlot != previous.ParamsExtractionFrame)
        return false;
    // Unsigned: an element newer than this frame's wraps to a large gap and is refused.
    return current.ParamsExtractionFrame - previous.ParamsExtractionFrame <= kTerrainParamsMaxPreviousFrameGap;
}

} // namespace GameEngine::TerrainGrass
