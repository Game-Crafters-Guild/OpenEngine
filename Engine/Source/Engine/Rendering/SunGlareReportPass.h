#pragma once

#include "Engine/Rendering/SunGlareRenderFeature.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"

#include <array>
#include <cstdint>
#include <memory>

namespace GameEngine::Rendering
{
class RGReadbackTicket;
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer::Pipeline
{
struct ViewDeclare;
struct PipelineBufferBindingRG;
} // namespace GameEngine::Engine::Renderer::Pipeline

namespace GameEngine::Engine::Renderer
{

/// The report pass of the sun glare (the get_sun_glare debug method): draws of the shipped glare vertex stage,
/// one texel each, that SunGlareRenderNode declares while a report is open.
class SunGlareReportPass
{
  public:
    /// The texels of the report pass: one draw writes one texel.
    static constexpr uint32_t kTexels = 3;

    /// The push constants of the draws. Draw 0 takes the glare pass's own push constants. Draws 1 and 2 set the
    /// sky's scale and the skyline to 1, and turn off the cascade term (draw 1) or the screen probe (draw 2), so the
    /// scale that the stage writes is the other term alone.
    static std::array<SunGlarePushConstants, kTexels> MakeDraws(const SunGlarePushConstants& glare);

    /// Declares the pass after the glare pass, bound as the glare pass binds it, and its readback: a 3x1 target drawn
    /// with MakeDraws(pc). `castersBufferBytes` is the size of the cascade term's buffer. Null without a report
    /// pipeline.
    static std::shared_ptr<Rendering::RGReadbackTicket> Declare(
        Pipeline::ViewDeclare& d, SunGlareRenderFeature& feature, uint32_t depthSamples,
        const SunGlarePushConstants& pc, Rendering::RenderGraph::RGTexture transmittance,
        Rendering::RenderGraph::RGTexture depth, Rendering::RenderGraph::RGBuffer casters,
        const Pipeline::PipelineBufferBindingRG& castersStandIn, uint32_t castersBufferBytes);
};

} // namespace GameEngine::Engine::Renderer
