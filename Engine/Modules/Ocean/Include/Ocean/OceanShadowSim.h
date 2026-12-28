#pragma once

#include "Engine/Rendering/CascadeEyeReaderSquare.h"
#include "Ocean/OceanCascadeArray.h"
#include "Ocean/OceanFrameStamp.h"
#include "Ocean/OceanInputDrawSource.h"
#include "Ocean/OceanSettingsAsset.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Types/FlatMap.h"
#include "Types/ScopedSubscription.h"
#include <memory>
#include <span>
#include <vector>

namespace GameEngine::Engine::Renderer
{
class ShadowMapRenderFeature;
}
namespace GameEngine::Engine::Renderer::Pipeline
{
struct ViewDeclare;
}
namespace GameEngine::Ocean
{
// Per-view histories: each engine view has its own directional shadow camera.
struct alignas(16) OceanShadowSamplingGPU
{
    OceanCascadeLayoutGPU Layout{};
    Mathematics::Vector4 Channels; // hard scale, soft scale, available, pad
};

class OceanShadowSim
{
  public:
    OceanShadowSim();
    ~OceanShadowSim();
    void SetSettings(const OceanShadowSettings &settings)
    {
        m_Settings = settings;
    }
    void SetInputs(std::vector<OceanInputDrawPacket> inputs)
    {
        m_Inputs = std::move(inputs);
    }
    // The field keeps what it reads around each eye, also in its first frame for a view, so it declares that square at
    // `seaLevel` for each of `views` that draws the world, and none when it is off or `hasOcean` is false. Call it in
    // each frame before the views fit; a null `shadows` declares nothing.
    void DeclareReaderSquares(Engine::Renderer::ShadowMapRenderFeature *shadows,
                              std::span<const Rendering::ViewDesc> views, float seaLevel, bool hasOcean);
    // Each view's history snaps to the view's exact eye in the frame of the view's own sector X and Z.
    // `anchor` is the frame of the inputs (SetInputs).
    bool DeclareForView(Engine::Renderer::Pipeline::ViewDeclare &d, const OceanParamsGPU &params,
                        const OceanAnchor &anchor);
    // `frame` is the render graph's RGFrame::FrameIndex(), the one DeclareForView stamped.
    bool FillSampling(Rendering::ViewId view, uint64 frame, OceanShadowSamplingGPU &out) const;
    Rendering::TextureHandle GetTexture(Rendering::ViewId view) const;
    Rendering::SamplerHandle GetSampler() const
    {
        return m_Sampler;
    }
    Rendering::RenderGraph::RGTexture ImportRG(Rendering::RenderGraph::RGFrame &frame,
                                               Rendering::ViewId view) const;

  private:
    struct History;
    bool Initialize(Rendering::IDevice *device);
    // Frees the released view's history (ViewRegistry::RegisterViewReleased).
    void ReleaseView(Rendering::ViewId view);
    Rendering::IDevice *m_Device = nullptr;
    Rendering::ComputePipelineId m_Pipeline{};
    Rendering::DescriptorSetLayoutDesc m_Layout{};
    Rendering::SamplerHandle m_Sampler{};
    bool m_LoadFailed = false;
    OceanShadowSettings m_Settings{};
    std::vector<OceanInputDrawPacket> m_Inputs;
    FlatMap<Rendering::ViewId, std::unique_ptr<History>> m_Histories;
    // Erases a view's history when the view is released; made at the first history.
    ScopedSubscription m_ViewReleased;
    // DeclareReaderSquares' list, kept so that a warm frame allocates nothing.
    std::vector<Engine::Renderer::CascadeEyeReaderSquare> m_ReaderSquares;
};
} // namespace GameEngine::Ocean
