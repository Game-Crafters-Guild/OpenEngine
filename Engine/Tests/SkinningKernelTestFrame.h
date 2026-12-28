#pragma once

#include "ECSModules/Rendering/SkeletonStore.h"
#include "Engine/Rendering/GPUAnimationDataStore.h"
#include "Engine/Rendering/PerFrameWritePool.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"

#include <cstdint>

namespace GameEngine::Testing
{

// Loads the skinning kernel the way the first frame does: the render graph schedule asks for it. The kernel has to be
// staged beside the test executable (Assets/Shaders/animation_skinning.comp.spv).
inline void ScheduleOneSkinningFrame(Engine::Renderer::RenderServices& services, Rendering::IDevice& device)
{
    namespace RG = Rendering::RenderGraph;
    RG::RGResourcePool persistent(&device);
    RG::RGTransientPool transient(&device);
    RG::RGUploadRing ring(&device, 2, 262144);
    RG::RGFrame frame(&device, &persistent, &transient, &ring);
    frame.BeginFrame(0);
    services.ScheduleGpuSkinningAndRetarget(frame);
}

// The frame boundary of the skinning stores that RenderingLoop crosses before a frame's systems run: the write pool,
// the palette atlas, last frame's palette offsets, and the GPU animation instances and handled runtimes, so a runtime
// that the kernel posed last frame is not still marked in this one.
inline void BeginSkinningFrame(Engine::Renderer::RenderServices& services, uint32_t frameIndex)
{
    Engine::Renderer::SkeletonStore& store = Engine::Renderer::SkeletonStore::Instance();
    services.GetPerFrameWritePool().BeginFrame(frameIndex);
    services.GetSkinPaletteAtlas().BeginFrame(services.GetPerFrameWritePool(), store.GetLivePaletteBoneCount());
    store.RollPaletteOffsets();
    services.GetGPUAnimationDataStore().BeginFrame(frameIndex);
}

} // namespace GameEngine::Testing
