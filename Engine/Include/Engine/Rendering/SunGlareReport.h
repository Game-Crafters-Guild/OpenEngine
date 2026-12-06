#pragma once

#include "Engine/Rendering/SunGlareRenderFeature.h"
#include "Mathematics/Vector3.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace GameEngine::Rendering
{
class RGReadbackTicket;
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{

/// Where SunGlareRenderNode stopped for a view: Drawn, or the first gate that returned before the draw.
enum class SunGlareGate : uint8_t
{
    Drawn,           ///< The node declared the glare pass.
    NoDevice,        ///< The render services have no device.
    NoSky,           ///< No sky feature, or no active sky settings.
    NoSunDisc,       ///< The sky draws no sun disc, or the sun has no intensity.
    NightFade,       ///< The night fade is at the cutoff or above.
    NoTransmittance, ///< The sky's transmittance table is not computed yet, or its import failed.
    NoCamera,        ///< The view's camera has no camera data.
    Orthographic,    ///< The view's projection is orthographic.
    NoTarget,        ///< The node's output texture does not resolve for the view.
    NoViewParams,    ///< The view has no ViewParams buffer.
    NoFeature,       ///< The glare feature failed to initialize.
    NoPipeline,      ///< No glare pipeline for the depth attachment's sample count.
    NoExposure,      ///< The view has no ExposureHistory buffer.
};

/// The gate's name as the get_sun_glare debug method reports it ("drawn", "nightFade", ...).
const char* SunGlareGateName(SunGlareGate gate);

/// The values that the shipped glare vertex stage derives, read back from the GPU.
struct SunGlareVertexTerms
{
    Mathematics::Vector3 SunTransmittance; ///< The transmittance table's value along the ray to the sun.
    float ScreenProbe = 1.0f;              ///< The scene depth probe; 1 when the probe is off (Params.w 0).
    float Casters = 1.0f;                  ///< The cascade term; 1 when the view has none (Horizon.w 0).
    float Scale = 0.0f; ///< The glare's scale: Params.x times min(ScreenProbe, Casters times Horizon.x).
};

/// One view of a report: the gate, and the glare pass's inputs when the node filled them.
struct SunGlareViewReport
{
    uint32_t ViewId = 0;
    SunGlareGate Gate = SunGlareGate::NoDevice;
    /// The push constants of the glare pass. Empty when the node returned before it filled them.
    std::optional<SunGlarePushConstants> PushConstants;
    /// The report pass's readback. Null when the node did not draw. A ticket gives its texels once.
    std::shared_ptr<Rendering::RGReadbackTicket> VertexTermsReadback;
    /// The decoded readback (ResolveSunGlareVertexTerms), kept for every reader of the report.
    std::optional<SunGlareVertexTerms> VertexTerms;
};

/// A request for a report, opened by SunGlareRenderFeature::OpenReport. While it is open, SunGlareRenderNode adds
/// one entry for each view that it declares. Call on the thread that declares the frame. The report has no lock
/// because only that thread reads and writes it.
struct SunGlareReport
{
    /// Set by the reader when it has the entries it needs: the node then adds no more.
    bool Closed = false;
    std::vector<SunGlareViewReport> Views;
};

/// Decodes each view's resolved readback into its VertexTerms, so every request that joined the report reads them.
/// Returns true when no readback is pending: each is decoded, has failed, or the view did not draw. Call on the
/// thread that declares the frame.
bool ResolveSunGlareVertexTerms(SunGlareReport& report);

} // namespace GameEngine::Engine::Renderer
