#include "Engine/Rendering/SunGlareReport.h"

#include "SunGlareReportPass.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Rendering/Core/Device.h"

#include <cstring>

namespace GameEngine::Engine::Renderer
{

const char* SunGlareGateName(SunGlareGate gate)
{
    switch (gate)
    {
    case SunGlareGate::Drawn:
        return "drawn";
    case SunGlareGate::NoDevice:
        return "noDevice";
    case SunGlareGate::NoSky:
        return "noSky";
    case SunGlareGate::NoSunDisc:
        return "noSunDisc";
    case SunGlareGate::NightFade:
        return "nightFade";
    case SunGlareGate::NoTransmittance:
        return "noTransmittance";
    case SunGlareGate::NoCamera:
        return "noCamera";
    case SunGlareGate::Orthographic:
        return "orthographic";
    case SunGlareGate::NoTarget:
        return "noTarget";
    case SunGlareGate::NoViewParams:
        return "noViewParams";
    case SunGlareGate::NoFeature:
        return "noFeature";
    case SunGlareGate::NoPipeline:
        return "noPipeline";
    case SunGlareGate::NoExposure:
        return "noExposure";
    }
    return "unknown";
}

namespace
{

// Reads the report pass's texels. Empty when the readback is not the report's 3x1 RGBA32F target, or when a texel
// still holds the clear value (a draw did not run).
std::optional<SunGlareVertexTerms> DecodeSunGlareVertexTerms(const Rendering::ViewReadbackResult& readback)
{
    constexpr size_t kTexelFloats = 4;
    constexpr uint32_t kTexels = SunGlareReportPass::kTexels;
    if (readback.format != Rendering::TextureFormat::R32G32B32A32_FLOAT || readback.width != kTexels ||
        readback.height != 1 || readback.pixels.size() < kTexels * kTexelFloats * sizeof(float))
        return std::nullopt;
    std::array<float, kTexels * kTexelFloats> texels{};
    std::memcpy(texels.data(), readback.pixels.data(), sizeof(texels));
    // The pass clears to -1; every value that a draw writes is 0 or more.
    for (uint32_t texel = 0; texel < kTexels; ++texel)
        if (!(texels[texel * kTexelFloats + 3] >= 0.0f))
            return std::nullopt;

    SunGlareVertexTerms terms{};
    terms.SunTransmittance = Mathematics::Vector3(texels[0], texels[1], texels[2]);
    terms.Scale = texels[3];
    terms.ScreenProbe = texels[1 * kTexelFloats + 3];
    terms.Casters = texels[2 * kTexelFloats + 3];
    return terms;
}

} // namespace

bool ResolveSunGlareVertexTerms(SunGlareReport& report)
{
    bool pending = false;
    for (SunGlareViewReport& view : report.Views)
    {
        if (view.VertexTerms || !view.VertexTermsReadback || view.VertexTermsReadback->IsConsumed())
            continue;
        Rendering::ViewReadbackResult texels;
        if (view.VertexTermsReadback->TryGet(texels))
            view.VertexTerms = DecodeSunGlareVertexTerms(texels);
        else if (!view.VertexTermsReadback->IsConsumed())
            pending = true;
    }
    return !pending;
}

} // namespace GameEngine::Engine::Renderer
