#pragma once

#include "Rendering/Core/BarrierMapping.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"

#include <cstdint>
#include <optional>

namespace GameEngine::Testing
{
struct CascadeCommandCounts
{
    uint32_t Heads;
    uint32_t Static;
    uint32_t Dynamic;

    static std::optional<CascadeCommandCounts> Read(Rendering::IDevice& device, Rendering::BufferHandle buffer)
    {
        const auto* counts = static_cast<const uint32_t*>(device.MapBuffer(buffer));
        if (!counts)
            return std::nullopt;
        const CascadeCommandCounts result{counts[0], counts[1], counts[2]};
        device.UnmapBuffer(buffer);
        return result;
    }
};

// Copy the even head, static and dynamic counts after scatter. The caller maps the three words after submission.
inline void CopyCascadeCommandCounts(Rendering::RenderGraph::RGFrame& frame, Rendering::RenderGraph::RGBuffer ordering,
                                     const Rendering::GPUDrawStreamBuilder::BatchDrawRange& range,
                                     Rendering::BufferHandle destination)
{
    using namespace Rendering;
    using namespace Rendering::RenderGraph;
    const auto read = frame.ImportExternalBuffer("CascadeCounts", destination);
    frame.AddPass(
        "ReadCascadeCounts", 0,
        [&](RGPassBuilder& p)
        {
            p.Read(ordering);
            p.Write(read, RGBufferWrite::CopyDst);
        },
        [range, destination](RGContext& ctx)
        {
            ctx.Cmd->Barrier(ResourceBarrier::CreateMemoryBarrier(
                static_cast<uint64_t>(PipelineStageMask::Transfer)
                    | static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                static_cast<uint64_t>(PipelineStageMask::Transfer),
                static_cast<uint64_t>(ResourceAccessMask::TransferWrite)
                    | static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
                static_cast<uint64_t>(ResourceAccessMask::TransferRead)));
            size_t offset = 0;
            for (const auto& segment : {range.even, range.evenStatic, range.evenDynamic})
            {
                ctx.Cmd->CopyBuffer(range.countBuffer, destination, sizeof(uint32_t), segment.countByteOffset, offset);
                offset += sizeof(uint32_t);
            }
        });
    frame.MarkOutput(read);
}
} // namespace GameEngine::Testing
