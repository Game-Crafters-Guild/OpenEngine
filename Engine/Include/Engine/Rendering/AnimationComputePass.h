#pragma once

#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/Device.h"

#include <vector>

namespace GameEngine { namespace Engine { namespace Renderer {

class GPUAnimationDataStore;

// Render graph compute pass that dispatches the GPU animation skinning shader.
// One dispatch per frame for all accumulated animation instances.
// Writes skin matrices directly into the SkinPaletteAtlas SSBO.
class AnimationComputePass final {
public:
    void SetComputeShader(const std::vector<uint8_t>& spirv) { m_ComputeShader = spirv; }
    void SetDataStore(GPUAnimationDataStore* store) { m_DataStore = store; }

    // Set the atlas buffer handle for the current frame (called before compile).
    void SetAtlasBuffer(GameEngine::Rendering::BufferHandle atlas) { m_AtlasBuffer = atlas; }

    void Declare(GameEngine::Rendering::RenderGraph::RGFrame& frame,
                 GameEngine::Rendering::RenderGraph::RGBuffer atlas);
    // Declares one dispatch of the records that this frame's dispatch left out (FlushSkippedInstances), for a
    // reader of every pose that declares after the frame's dispatch ran.
    void DeclareSkipped(GameEngine::Rendering::RenderGraph::RGFrame& frame,
                        GameEngine::Rendering::RenderGraph::RGBuffer atlas);

private:
    friend struct AnimationComputePassTestAccess;

    // Dispatch one group for every instance written this frame.
    void RecordDispatch(GameEngine::Rendering::IDevice* dev,
                        GameEngine::Rendering::CommandList* cl,
                        GameEngine::Rendering::BufferHandle atlasBuf);
    // Dispatch one group for every record that the frame's dispatch left out.
    void RecordSkippedDispatch(GameEngine::Rendering::IDevice* dev,
                               GameEngine::Rendering::CommandList* cl,
                               GameEngine::Rendering::BufferHandle atlasBuf);
    // Binds the store's tables, the `instanceCount` records at the instance ring offset and the atlas, and
    // dispatches one group per record.
    void RecordRecords(GameEngine::Rendering::IDevice* dev,
                       GameEngine::Rendering::CommandList* cl,
                       GameEngine::Rendering::BufferHandle atlasBuf, uint32_t instanceCount);
    std::vector<uint8_t> m_ComputeShader;
    GPUAnimationDataStore* m_DataStore = nullptr;
    GameEngine::Rendering::BufferHandle m_AtlasBuffer;

    GameEngine::Rendering::ComputePipelineId m_PipelineId{};
};

}}} // namespace GameEngine::Engine::Renderer
