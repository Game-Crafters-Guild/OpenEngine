#include "Engine/Rendering/SkinnedPoseChoice.h"

#include "Engine/Rendering/GPUAnimationDataStore.h"
#include "Engine/Rendering/MaterialDeformationMargins.h"
#include "Rendering/Common/Frustum.h"
#include "Rendering/Core/GPUCulling.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"

#include <algorithm>
#include <vector>

namespace GameEngine { namespace Engine { namespace Renderer {

namespace
{
// One slice of one cull dispatch, as frustum_culling.comp reads it from GPUCullingData.
struct CullSlice
{
    std::span<const Rendering::Vector4, 6> Planes;
    Mathematics::Vector3Int OriginSector{0, 0, 0};
    float Margin = Rendering::kCullMarginConservative;
    bool Shadow = false;
    uint32_t LayerBits = 0;
    uint32_t FirstRow = 0;
    uint32_t EndRow = 0;
};

// False only when the row is out of the slice's candidate range, or wholly outside one plane, or when a shadow slice
// drops it by its layers or its pass. A color slice keeps a row that its view hides: the selection outline and the
// motion vectors read that pose with no layer or pass test.
bool SliceMayKeep(const Rendering::GPUInstance& row, uint32_t rowIndex, float deformedRadius, const CullSlice& slice)
{
    if (rowIndex < slice.FirstRow || rowIndex >= slice.EndRow)
        return false;
    if (slice.Shadow &&
        ((row.renderLayerMask & slice.LayerBits) == 0u || !Rendering::InstanceInShadowPass(row.flags, false)))
        return false;
    const Rendering::Vector3 center = Rendering::SectorLocalPointRelativeTo(
        row.boundingCenter, row.sectorPacked[0], row.sectorPacked[1], slice.OriginSector);
    return !Rendering::SphereOutsidePlanes(center, deformedRadius * slice.Margin, slice.Planes);
}

CullSlice SliceOfView(const Rendering::ViewCullingInput& view, uint32_t rowCount)
{
    CullSlice slice{.Planes = view.frustumPlanes};
    slice.OriginSector = view.originSector;
    slice.Shadow = view.cascadeIndex != Rendering::kCullingCascadeIndexNone;
    slice.LayerBits = view.renderLayerMask.Bits;
    slice.FirstRow = view.firstInstance;
    slice.EndRow = std::min(rowCount, view.firstInstance + view.instanceCount);
    return slice;
}

CullSlice SliceOfGroup(const Rendering::CascadeCullingGroup& group, uint32_t cascade, uint32_t rowCount)
{
    CullSlice slice{.Planes = group.frustumPlanes[cascade]};
    slice.OriginSector = group.originSector;
    slice.Margin = Rendering::CascadeGroupSliceMargin(group, cascade);
    slice.Shadow = group.shadowCasterDispatch;
    slice.LayerBits = group.renderLayerMask.Bits;
    slice.FirstRow = group.firstInstance;
    slice.EndRow = std::min(rowCount, group.firstInstance + group.instanceCount);
    return slice;
}

bool AnySliceMayKeep(const Rendering::GPUInstance& row, uint32_t rowIndex, uint32_t rowCount,
                     const Rendering::GPUCullingPipeline& culling, std::span<const float> margins)
{
    const float radius = DeformedCullRadius(row, margins);
    for (const Rendering::ViewCullingInput& view : culling.GetSubmittedViews())
        if (SliceMayKeep(row, rowIndex, radius, SliceOfView(view, rowCount)))
            return true;
    for (const Rendering::CascadeCullingGroup& group : culling.GetSubmittedCascadeGroups())
        for (uint32_t cascade = 0; cascade < group.cascadeCount; ++cascade)
            if (SliceMayKeep(row, rowIndex, radius, SliceOfGroup(group, cascade, rowCount)))
                return true;
    return false;
}
} // namespace

void SkinnedPoseChoice::KeepPosesOfCulledRows(std::span<const GPUAnimInstance> records,
                                              const Rendering::GPUScene& scene,
                                              const Rendering::GPUCullingPipeline& culling)
{
    if (!Begin(records))
        return;
    const std::vector<Rendering::GPUInstance>& rows = scene.GetInstances();
    const uint32_t rowCount = static_cast<uint32_t>(rows.size());
    const std::span<const float> margins = culling.GetMaterialDeformationMargins();
    for (const uint32_t rowIndex : scene.GetSkinnedRows())
    {
        const Rendering::GPUInstance& row = rows[rowIndex];
        // Each range has one record. A row of a pose that is kept already, or that no record of the choice
        // writes (a CPU pose, a retargeted one), needs no test.
        if (!IsUndecided(row.skinPaletteOffset))
            continue;
        if (AnySliceMayKeep(row, rowIndex, rowCount, culling, margins))
            Keep(row.skinPaletteOffset);
    }
}

void SkinnedPoseChoice::BeginFrame()
{
    m_Current ^= 1u;
    FrameChoice& frame = Current();
    frame.Recorded.Clear();
    frame.Kept.Clear();
    frame.RecordCount = 0;
    frame.Active = false;
    frame.EveryPoseWritten = false;
    ++m_FrameNumber;
    m_Flushed = false;
    m_LateDispatchDeclared = false;
    m_SkippedAtFlush = 0;
}

bool SkinnedPoseChoice::Begin(std::span<const GPUAnimInstance> records)
{
    // A reader of every pose in the last frame can read again in this frame after the dispatch ran (in a later
    // frame stream). Write every pose while it reads, so it needs no late dispatch.
    if (m_EveryPoseFrame != kNoFrame && m_FrameNumber - m_EveryPoseFrame <= 1u)
        return false;
    FrameChoice& frame = Current();
    frame.Recorded.Clear();
    frame.Kept.Clear();
    for (const GPUAnimInstance& record : records)
        frame.Recorded.Insert(record.atlasOutputOffset);
    frame.RecordCount = static_cast<uint32>(records.size());
    frame.Active = true;
    return true;
}

bool SkinnedPoseChoice::IsUndecided(uint32 offset) const
{
    const FrameChoice& frame = Current();
    return frame.Active && frame.Recorded.Contains(offset) && !frame.Kept.Contains(offset);
}

void SkinnedPoseChoice::Keep(uint32 offset)
{
    Current().Kept.Insert(offset);
}

bool SkinnedPoseChoice::Writes(uint32 recordIndex, uint32 offset) const
{
    const FrameChoice& frame = Current();
    return !frame.Active || EveryPoseRequiredThisFrame() || recordIndex >= frame.RecordCount ||
           frame.Kept.Contains(offset);
}

bool SkinnedPoseChoice::WasLeftOut(uint32 recordIndex, uint32 offset) const
{
    const FrameChoice& frame = Current();
    return frame.Active && recordIndex < frame.RecordCount && !frame.Kept.Contains(offset);
}

bool SkinnedPoseChoice::Skips(const FrameChoice& frame, uint32 offset)
{
    return frame.Active && !frame.EveryPoseWritten && frame.Recorded.Contains(offset) && !frame.Kept.Contains(offset);
}

bool SkinnedPoseChoice::IsSkippedThisFrame(uint32 offset) const
{
    // A claim before the dispatch makes it write every record; a claim after it declares the late dispatch.
    return !EveryPoseRequiredThisFrame() && Skips(Current(), offset);
}

bool SkinnedPoseChoice::WasSkippedLastFrame(uint32 offset) const
{
    return Skips(Last(), offset);
}

bool SkinnedPoseChoice::RequireEveryPose()
{
    m_EveryPoseFrame = m_FrameNumber;
    if (!m_Flushed || m_SkippedAtFlush == 0u || m_LateDispatchDeclared)
        return false;
    m_LateDispatchDeclared = true;
    return true;
}

void SkinnedPoseChoice::MarkFlushed(uint32 skipped)
{
    m_Flushed = true;
    m_SkippedAtFlush = skipped;
    if (skipped == 0u)
        Current().EveryPoseWritten = true;
}

void SkinnedPoseChoice::MarkSkippedWritten()
{
    Current().EveryPoseWritten = true;
}

}}} // namespace GameEngine::Engine::Renderer
