#pragma once

// The sizes and limits of the instance row path that depend on the device: the instance row limit of the
// GPU scene, the culling's visibility buffer and the scatter's record arena. Internal to the module.

#include <cstdint>

namespace GameEngine
{
namespace Rendering
{

struct RenderingDeviceCapabilities;

/// The term that sets the instance row limit (ComputeInstanceRowLimit).
enum class InstanceRowLimitTerm : uint8_t
{
    Requested,           ///< The limit the caller asked for.
    EngineMaximum,       ///< GPUScene::kMaxInstanceRows.
    StorageBindingRange, ///< One storage-buffer binding of the instance table.
    DispatchWidth,       ///< The culling and scatter dispatches, one row per invocation.
    IndirectDrawCount,   ///< One indirect draw call, one record per row.
};

/// An instance row limit and the term that sets it.
struct InstanceRowLimit
{
    uint32_t Rows = 0;
    InstanceRowLimitTerm Term = InstanceRowLimitTerm::Requested;
};

/// The most instance rows a scene holds on a device with `capabilities`: the least of `requested`,
/// GPUScene::kMaxInstanceRows and each device limit of the row path. A tie keeps the earlier term of
/// InstanceRowLimitTerm. GPUScene::Initialize calls it.
InstanceRowLimit ComputeInstanceRowLimit(const RenderingDeviceCapabilities& capabilities, uint32_t requested);

/// The bytes of the culling's one visibility buffer that holds `entries` visibility entries of 4 B over
/// every slice of a frame, at least 4,096 B, in 64 bits. GPUCullingPipeline::EndFrameRG calls it.
uint64_t VisibilityBufferBytes(uint64_t entries);

/// The bytes of the draw records that `blocks` record blocks of `recordsPerBlock` records claim in the
/// scatter arena, in 64 bits. GPUDrawStreamBuilder::ScheduleUnifiedScatter calls it.
uint64_t ScatterArenaRecordBytes(uint32_t blocks, uint32_t recordsPerBlock);

} // namespace Rendering
} // namespace GameEngine
