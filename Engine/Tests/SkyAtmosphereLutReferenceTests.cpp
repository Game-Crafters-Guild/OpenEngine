// The sky's three LUTs, run on a real device, against a CPU reference of the same atmosphere.
//
// The transmittance, multiscatter and sky-view passes (sky_*_lut.comp) are dispatched exactly as
// SkyRenderNode dispatches them, with SkyRenderer::FillAtmosphere's constants and a white
// unit sun, and their texels are compared against a double-precision integral of the same model:
// Rayleigh and Mie densities with their scale heights, Mie absorption and the ozone layer, Rayleigh
// and the aerosol's three-lobe phase, the sun's transmittance integrated
// to the top of the atmosphere and 0 where the planet is in the way (Hillaire 2020's earthShadow),
// and Hillaire's multiple scattering Psi_ms = L2 / (1 - fms) with the isotropic phase on both sphere
// integrals. The reference integrates each step analytically and uses many more steps than the
// LUTs, so it is the integral the LUTs approximate, not a transcription of their arithmetic.
//
// Skips ONLY without a Vulkan device. A missing staged shader FAILS: this target builds them.

#include <gtest/gtest.h>

#include "EngineTestShaderSetup.h"
#include "Mathematics/HalfFloat.h"
#include "Mathematics/Interpolation.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Sky/AtmosphereTransmittance.h"
#include "Rendering/Sky/SkyAerosol.h"
#include "Rendering/Sky/SkyIrradianceTable.h"
#include "Rendering/Sky/SkyPlanet.h"
#include "Rendering/Sky/SkyRenderer.h"
#include "Rendering/Sky/SkySystemConfig.h"
#include "Rendering/Sky/SkyViewLutAltitude.h"
#include "Types/ColorUtils.h"

#include "SkyEyeFrameReference.h"
#include "TestDeviceHelper.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

using Rgb = std::array<double, 3>;

constexpr double kPi = 3.14159265358979323846;

// SkyRenderer::Config's LUT sizes.
constexpr uint32_t kTransmittanceWidth = 256u;
constexpr uint32_t kTransmittanceHeight = 64u;
constexpr uint32_t kMultiscatterSize = 32u;
constexpr uint32_t kSkyViewSize = 256u;

// The sky-view LUT's production format for the SPIR-V kernels these tests dispatch.
const TextureFormat kSkyViewFormat = SkyRenderer::SkyViewLutFormat(ShaderSourceKind::SpirV);

// The camera stands 3 m above the ground, on the planet's +Y axis.
constexpr double kCameraHeight = 3.0;

// ---------------------------------------------------------------------------------------------
// The CPU reference.

struct Atmosphere
{
    double PlanetRadius = 0.0;
    double TopRadius = 0.0;
    double RayleighScaleHeight = 0.0;
    double MieScaleHeight = 0.0;
    Rgb BetaRayleigh{};
    Rgb BetaMie{};
    Rgb MieAbsorption{};
    Rgb OzoneAbsorption{};
    double OzoneCenterHeight = 0.0;
    double OzoneHalfWidth = 0.0;
    Rgb GroundAlbedo{};
};

Atmosphere FromGpu(const AtmosphereParametersGPU& a)
{
    Atmosphere atmo;
    atmo.PlanetRadius = a.planetRadius;
    atmo.TopRadius = a.atmosphereRadius;
    atmo.RayleighScaleHeight = a.rayleighScaleHeight;
    atmo.MieScaleHeight = a.mieScaleHeight;
    for (int c = 0; c < 3; ++c)
    {
        atmo.BetaRayleigh[c] = a.betaRayleigh[c];
        atmo.BetaMie[c] = a.betaMie[c];
        atmo.MieAbsorption[c] = a.mieAbsorption[c];
        atmo.OzoneAbsorption[c] = a.ozoneAbsorption[c];
        atmo.GroundAlbedo[c] = a.groundAlbedo[c];
    }
    atmo.OzoneCenterHeight = a.ozoneCenterHeight;
    atmo.OzoneHalfWidth = a.ozoneHalfWidth;
    return atmo;
}

struct AtmosphereRaySpan
{
    double Start = 0.0;
    double End = 0.0;
    bool HitsAtmosphere = false;
};

// Forward [Start, End] span inside the atmosphere shell for a ray from radius r along zenith cosine mu.
AtmosphereRaySpan AtmosphereSpan(const Atmosphere& a, double r, double mu)
{
    const double rMu = r * mu;
    const double shell = (r - a.TopRadius) * (r + a.TopRadius);
    const double disc = rMu * rMu - shell;
    if (r > a.TopRadius)
    {
        if (mu >= 0.0 || disc <= 0.0)
            return {};
        const double sFar = -rMu + std::sqrt(disc);
        return {shell / sFar, sFar, true};
    }
    const double sFar = std::max(0.0, -rMu + std::sqrt(std::max(disc, 0.0)));
    return {0.0, sFar, sFar > 0.0};
}

double DistanceToTop(const Atmosphere& a, double r, double mu)
{
    return AtmosphereSpan(a, r, mu).End;
}

// Nearest forward distance to the ground, or a negative value when the ray misses it.
double DistanceToGround(const Atmosphere& a, double r, double mu)
{
    const double rMu = r * mu;
    const double disc = rMu * rMu - (r - a.PlanetRadius) * (r + a.PlanetRadius);
    if (mu >= 0.0 || disc < 0.0)
        return -1.0;
    return -rMu - std::sqrt(disc);
}

struct Medium
{
    Rgb ScatterRayleigh{};
    Rgb ScatterMie{};
    Rgb Extinction{};
};

// Rayleigh and Mie scattering on their exponential profiles, Mie absorption on the Mie profile,
// ozone absorption on its tent.
Medium MediumAt(const Atmosphere& a, double h)
{
    const double dr = std::exp(-h / a.RayleighScaleHeight);
    const double dm = std::exp(-h / a.MieScaleHeight);
    const double dozone = std::max(0.0, 1.0 - std::fabs(h - a.OzoneCenterHeight) / a.OzoneHalfWidth);
    Medium m;
    for (int c = 0; c < 3; ++c)
    {
        m.ScatterRayleigh[c] = a.BetaRayleigh[c] * dr;
        m.ScatterMie[c] = a.BetaMie[c] * dm;
        m.Extinction[c] = m.ScatterRayleigh[c] + (a.BetaMie[c] + a.MieAbsorption[c]) * dm +
                          a.OzoneAbsorption[c] * dozone;
    }
    return m;
}

// Transmittance from radius r along zenith cosine mu to the top of the atmosphere, 0 when the
// planet is in the way. Integrates 512 midpoint steps in double precision across the shell span.
Rgb TransmittanceToTop(const Atmosphere& a, double r, double mu)
{
    if (DistanceToGround(a, r, mu) >= 0.0)
        return {0.0, 0.0, 0.0};
    const AtmosphereRaySpan span = AtmosphereSpan(a, r, mu);
    if (!span.HitsAtmosphere)
        return {1.0, 1.0, 1.0};
    constexpr int kSteps = 512;
    const double ds = (span.End - span.Start) / kSteps;
    Rgb tau{};
    for (int i = 0; i < kSteps; ++i)
    {
        const double s = span.Start + (i + 0.5) * ds;
        const Medium m = MediumAt(a, std::sqrt(r * r + s * s + 2.0 * r * mu * s) - a.PlanetRadius);
        for (int c = 0; c < 3; ++c)
            tau[c] += m.Extinction[c] * ds;
    }
    Rgb t{};
    for (int c = 0; c < 3; ++c)
        t[c] = std::exp(-tau[c]);
    return t;
}

// Hillaire 2020's Psi_ms at radius r for a sun at zenith cosine muSun, per unit sun illuminance:
// the second-order luminance L2 and the transfer fms, both integrated over the sphere of directions
// with the uniform-area weight and the isotropic phase, summed as L2 / (1 - fms). The sphere and
// path sampling are the LUT pass's (8 x 8 directions, 32 analytic steps); the sun's transmittance
// is exact, so the comparison isolates the normalisation and the planet's shadow. A direction that
// ends on the planet adds the sunlight the ground reflects up it (Lambertian, GroundAlbedo).
Rgb PsiMs(const Atmosphere& a, double r, double muSun)
{
    const double sinSun = std::sqrt(std::max(0.0, 1.0 - muSun * muSun));
    const double sun[3] = {sinSun, muSun, 0.0};
    constexpr int kSqrt = 8;
    constexpr int kSteps = 32;
    Rgb l2{};
    Rgb fms{};
    // Reflecting across the sun's XY plane negates only z. The path lengths, altitude,
    // sun zenith and ground bounce agree for each pair. Integrate one ray with both weights.
    static_assert(kSqrt % 2 == 0);
    constexpr int kAzimuthSamples = kSqrt / 2;
    for (int iAz = 0; iAz < kAzimuthSamples; ++iAz)
        for (int iZen = 0; iZen < kSqrt; ++iZen)
        {
            const double cosZ = (iZen + 0.5) / kSqrt * 2.0 - 1.0;
            const double sinZ = std::sqrt(std::max(0.0, 1.0 - cosZ * cosZ));
            const double phi = (iAz + 0.5) / kSqrt * 2.0 * kPi;
            const double dir[3] = {sinZ * std::cos(phi), cosZ, sinZ * std::sin(phi)};
            double tEnd = DistanceToTop(a, r, cosZ);
            const double tGround = DistanceToGround(a, r, cosZ);
            if (tGround >= 0.0)
                tEnd = std::min(tEnd, tGround);
            const double dt = tEnd / kSteps;
            Rgb path{1.0, 1.0, 1.0};
            for (int i = 0; i < kSteps; ++i)
            {
                const double t = (i + 0.5) * dt;
                const double p[3] = {dir[0] * t, r + dir[1] * t, dir[2] * t};
                const double rp = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
                const Medium m = MediumAt(a, rp - a.PlanetRadius);
                const double sunZenith = (p[0] * sun[0] + p[1] * sun[1] + p[2] * sun[2]) / rp;
                const Rgb toSun = TransmittanceToTop(a, rp, sunZenith);
                for (int c = 0; c < 3; ++c)
                {
                    const double scatter = m.ScatterRayleigh[c] + m.ScatterMie[c];
                    const double stepT = std::exp(-m.Extinction[c] * dt);
                    const double integral = scatter * (1.0 - stepT) / m.Extinction[c];
                    l2[c] += path[c] * integral * toSun[c] / (4.0 * kPi);
                    fms[c] += path[c] * integral;
                    path[c] *= stepT;
                }
            }
            // The ground's Lambertian bounce of the sun, up a ray that ends on the planet.
            if (tGround >= 0.0)
            {
                const double g[3] = {dir[0] * tGround, r + dir[1] * tGround, dir[2] * tGround};
                const double rg = std::sqrt(g[0] * g[0] + g[1] * g[1] + g[2] * g[2]);
                const double groundSunCos = (g[0] * sun[0] + g[1] * sun[1] + g[2] * sun[2]) / rg;
                const Rgb toSun = TransmittanceToTop(a, a.PlanetRadius, groundSunCos);
                for (int c = 0; c < 3; ++c)
                    l2[c] += path[c] * toSun[c] * std::max(groundSunCos, 0.0) * a.GroundAlbedo[c] / kPi;
            }
        }
    const double weight = 4.0 * kPi / (kAzimuthSamples * kSqrt) / (4.0 * kPi);
    Rgb psi{};
    for (int c = 0; c < 3; ++c)
        psi[c] = l2[c] * weight / (1.0 - fms[c] * weight);
    return psi;
}

// GE_SkyAerosolPhase: the three-lobe Henyey-Greenstein fit to the OPAC continental aerosol's Mie phase.
double HenyeyGreenstein(double g, double cosTheta)
{
    const double d = 1.0 + g * g - 2.0 * g * cosTheta;
    return (1.0 - g * g) / (4.0 * kPi * d * std::sqrt(d));
}

double AerosolPhase(double cosTheta)
{
    return 0.0362 * HenyeyGreenstein(0.9795, cosTheta) + 0.9530 * HenyeyGreenstein(0.6503, cosTheta) +
           0.0108 * HenyeyGreenstein(-0.7055, cosTheta);
}

// Radiance reaching the camera along dir (planet-local, +Y up) per unit sun illuminance: single
// scattering over singleScatterSteps even analytic steps, plus multiple scattering through Psi_ms over
// 128 analytic steps growing quadratically from where the ray enters the air when withMultiscatter
// (Psi_ms varies slowly along the ray, the aerosol near the ground does not). The scattering angle
// is the same at every step, so miePhase, when given, is the aerosol's phase at it in place of
// AerosolPhase.
Rgb SkyRadiance(const Atmosphere& a, const double dir[3], const double sun[3], int singleScatterSteps,
                bool withMultiscatter, double cameraHeight = kCameraHeight,
                std::optional<double> miePhase = std::nullopt)
{
    const double r0 = a.PlanetRadius + cameraHeight;
    const double mu = dir[1];
    const AtmosphereRaySpan span = AtmosphereSpan(a, r0, mu);
    if (!span.HitsAtmosphere)
        return {0.0, 0.0, 0.0};
    const double tStart = span.Start;
    double tEnd = span.End;
    const double tGround = DistanceToGround(a, r0, mu);
    if (tGround >= 0.0)
        tEnd = std::min(tEnd, tGround);
    const double marchSpan = tEnd - tStart;
    if (marchSpan <= 0.0)
        return {0.0, 0.0, 0.0};

    const double cosTheta = dir[0] * sun[0] + dir[1] * sun[1] + dir[2] * sun[2];
    const double phaseRayleigh = 3.0 / (16.0 * kPi) * (1.0 + cosTheta * cosTheta);
    const double phaseMie = miePhase ? *miePhase : AerosolPhase(cosTheta);

    Rgb radiance{};
    for (int pass = 0; pass < (withMultiscatter ? 2 : 1); ++pass)
    {
        const bool single = pass == 0;
        const int steps = single ? singleScatterSteps : 128;
        Rgb path{1.0, 1.0, 1.0};
        for (int i = 0; i < steps; ++i)
        {
            const double u0 = static_cast<double>(i) / steps;
            const double u1 = static_cast<double>(i + 1) / steps;
            const double t0 = tStart + (single ? u0 * marchSpan : u0 * u0 * marchSpan);
            const double dt = single ? marchSpan / steps : (u1 * u1 - u0 * u0) * marchSpan;
            const double t = t0 + 0.5 * dt;
            const double p[3] = {dir[0] * t, r0 + dir[1] * t, dir[2] * t};
            const double rp = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
            const Medium m = MediumAt(a, rp - a.PlanetRadius);
            const double sunZenith = (p[0] * sun[0] + p[1] * sun[1] + p[2] * sun[2]) / rp;
            Rgb source{};
            if (single)
            {
                const Rgb toSun = TransmittanceToTop(a, rp, sunZenith);
                for (int c = 0; c < 3; ++c)
                    source[c] = (m.ScatterRayleigh[c] * phaseRayleigh + m.ScatterMie[c] * phaseMie) * toSun[c];
            }
            else
            {
                const Rgb psi = PsiMs(a, rp, sunZenith);
                for (int c = 0; c < 3; ++c)
                    source[c] = (m.ScatterRayleigh[c] + m.ScatterMie[c]) * psi[c];
            }
            for (int c = 0; c < 3; ++c)
            {
                const double stepT = std::exp(-m.Extinction[c] * dt);
                radiance[c] += path[c] * source[c] * (1.0 - stepT) / m.Extinction[c];
                path[c] *= stepT;
            }
        }
    }
    return radiance;
}

// The direction a sky-view LUT texel centre stores (GE_SkyViewLutUvToDir, with optional
// ContinueHorizon fold), in the planet-local frame: east = +X, up = +Y, north = +Z.
void SkyViewTexelDirection(const Atmosphere& a, uint32_t x, uint32_t y, double out[3],
                           double cameraHeight = kCameraHeight, bool foldBelowHorizon = true)
{
    const double u = (x + 0.5) / kSkyViewSize;
    const double v = (y + 0.5) / kSkyViewSize;
    const double az = (u - 0.5) * 2.0 * kPi;
    const double s = v * 2.0 - 1.0;
    const double e = 0.5 + 0.5 * (s < 0.0 ? -1.0 : 1.0) * s * s;
    const double elev = (e - 0.5) * kPi;
    out[0] = std::cos(elev) * std::cos(az);
    out[1] = std::sin(elev);
    out[2] = std::cos(elev) * std::sin(az);
    if (!foldBelowHorizon)
        return;
    const double radiusRatio = a.PlanetRadius / (a.PlanetRadius + cameraHeight);
    const double foldSin = -std::sqrt(std::max(0.0, 1.0 - radiusRatio * radiusRatio)) + 0.002;
    if (out[1] < foldSin)
    {
        const double foldCos = std::sqrt(1.0 - foldSin * foldSin);
        out[0] = foldCos * std::cos(az);
        out[1] = foldSin;
        out[2] = foldCos * std::sin(az);
    }
}

// The sky-view row whose texel centre sits nearest to a signed elevation in degrees.
uint32_t SkyViewRowAtSignedElevation(double elevationDegrees)
{
    const double delta = elevationDegrees / 180.0;
    const double s = std::copysign(std::sqrt(2.0 * std::fabs(delta)), delta);
    const long row = std::lround(0.5 * (s + 1.0) * kSkyViewSize - 0.5);
    return static_cast<uint32_t>(std::clamp<long>(row, 0, static_cast<long>(kSkyViewSize - 1u)));
}

// The sky-view row whose texel centres sit closest above the given elevation.
uint32_t SkyViewRowAtElevation(double elevationDegrees)
{
    const double e = 0.5 + elevationDegrees / 180.0;
    const double s = std::sqrt(2.0 * (e - 0.5));
    return static_cast<uint32_t>((0.5 * (s + 1.0)) * kSkyViewSize);
}

std::string Describe(const Rgb& v)
{
    std::ostringstream text;
    text << std::setprecision(4) << "(" << v[0] << ", " << v[1] << ", " << v[2] << ")";
    return text.str();
}

// Compare transmittance channels in optical depth (-ln T). Below the smallest fp16 normal,
// require only that the LUT is below it too.
void ExpectOpticalDepthMatches(const Rgb& got, const Rgb& expected, double r, double mu)
{
    constexpr double kHalfSmallestNormal = 6.103515625e-5;
    for (int c = 0; c < 3; ++c)
    {
        if (expected[c] < kHalfSmallestNormal)
        {
            EXPECT_LT(got[c], kHalfSmallestNormal)
                << "r " << r << " mu " << mu << " channel " << c << ": LUT " << Describe(got);
            continue;
        }
        EXPECT_GT(got[c], 0.0) << "r " << r << " mu " << mu << " channel " << c << ": LUT " << Describe(got)
                               << ", exact " << Describe(expected);
        if (got[c] <= 0.0)
            continue;
        const double depth = -std::log(expected[c]);
        EXPECT_NEAR(-std::log(got[c]), depth, depth * 0.015 + 1e-3)
            << "r " << r << " mu " << mu << " channel " << c << ": LUT " << Describe(got) << ", exact "
            << Describe(expected);
    }
}

// ---------------------------------------------------------------------------------------------
// The device side: the three passes as SkyRenderNode runs them.

class SkyAtmosphereLutReferenceTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";

        SkyRenderer::FillAtmosphere(m_AtmoGpu, SkyPlanet{}, SkyAerosol::CrispDay());
        m_Atmo = FromGpu(m_AtmoGpu);

        m_TransmittancePipe = MakePipeline("sky_transmittance_lut", m_TransmittanceLayout,
                                           {{0, DescriptorType::StorageImage}, {1, DescriptorType::UniformBuffer}}, 0);
        m_MultiscatterPipe = MakePipeline("sky_multiscatter_lut", m_MultiscatterLayout,
                                          {{0, DescriptorType::StorageImage},
                                           {1, DescriptorType::CombinedImageSampler},
                                           {2, DescriptorType::UniformBuffer}},
                                          0);
        m_SkyViewPipe = MakePipeline("sky_view_lut", m_SkyViewLayout,
                                     {{0, DescriptorType::StorageImage},
                                      {1, DescriptorType::CombinedImageSampler},
                                      {2, DescriptorType::UniformBuffer},
                                      {3, DescriptorType::UniformBuffer},
                                      {4, DescriptorType::CombinedImageSampler}},
                                     0, kSkyViewFormat);
        m_LookupPipe = MakePipeline("sky_transmittance_lookup_probe", m_LookupLayout,
                                    {{0, DescriptorType::CombinedImageSampler}, {1, DescriptorType::StorageBuffer}},
                                    sizeof(float) * 4u);
        m_MsLookupPipe = MakePipeline("sky_multiscatter_lookup_probe", m_MsLookupLayout,
                                      {{0, DescriptorType::CombinedImageSampler}, {1, DescriptorType::StorageBuffer}},
                                      sizeof(float) * 4u);
        m_TablePipe = MakePipeline("sky_irradiance_table", m_TableLayout,
                                   {{0, DescriptorType::StorageBuffer},
                                    {1, DescriptorType::CombinedImageSampler},
                                    {2, DescriptorType::UniformBuffer},
                                    {4, DescriptorType::CombinedImageSampler}},
                                   0);

        SamplerDesc sd{};
        sd.minFilter = 1;
        sd.magFilter = 1;
        sd.addressModeU = 2;
        sd.addressModeV = 2;
        m_Sampler = m_Device->CreateSampler(sd);
        ASSERT_TRUE(m_Sampler.IsValid());

        m_Transmittance = MakeLut(kTransmittanceWidth, kTransmittanceHeight, "Transmittance");
        m_Multiscatter = MakeLut(kMultiscatterSize, kMultiscatterSize, "Multiscatter");
        m_NoMultiscatter = MakeLut(kMultiscatterSize, kMultiscatterSize, "NoMultiscatter");
        m_SkyView = MakeLut(kSkyViewSize, kSkyViewSize, "SkyView", kSkyViewFormat);

        m_AtmoUbo = MakeBuffer(sizeof(AtmosphereParametersGPU), static_cast<uint32_t>(BufferUsage::Uniform),
                               BufferMemoryUsage::Upload, "Atmosphere");
        m_SkyUbo = MakeBuffer(sizeof(SkyUBOGPU), static_cast<uint32_t>(BufferUsage::Uniform),
                              BufferMemoryUsage::Upload, "Sky");
        Upload(m_AtmoUbo, &m_AtmoGpu, sizeof(m_AtmoGpu));

        RunTransmittanceAndMultiscatter();
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        for (TextureHandle t : m_Textures)
            m_Device->DestroyTexture(t);
        for (BufferHandle b : m_Buffers)
            m_Device->DestroyBuffer(b);
        if (m_Sampler.IsValid())
            m_Device->DestroySampler(m_Sampler);
        m_Device->Shutdown();
    }

    PipelineHandle MakePipeline(const char* shader, DescriptorSetLayoutDesc& layout,
                                std::vector<std::pair<uint32_t, DescriptorType>> bindings, uint32_t pushBytes,
                                TextureFormat storageFormat = TextureFormat::R16G16B16A16_FLOAT)
    {
        const std::string rel = std::string("Shaders/") + shader + ".comp.spv";
        const std::filesystem::path path = GameEngine::Testing::EngineTestShaderPathResolver(rel);
        EXPECT_FALSE(path.empty()) << rel << " was not built into the build directory";
        if (path.empty())
            return {};
        const std::vector<uint8_t> spv = Utils::ReadFile(path.string());
        EXPECT_FALSE(spv.empty()) << path.string();

        layout.debugName = shader;
        for (const auto& [binding, type] : bindings)
        {
            DescriptorBinding b{};
            b.binding = binding;
            b.type = type;
            b.count = 1;
            b.shaderStages = kShaderStageCompute;
            if (type == DescriptorType::StorageImage)
                b.storageTexelFormat = static_cast<uint32_t>(storageFormat);
            if (type == DescriptorType::CombinedImageSampler)
                b.imageFilterableFloat = true;
            layout.bindings.push_back(b);
        }
        ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(spv);
        cd.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(layout));
        if (pushBytes > 0u)
        {
            cd.PushConstants.Size = pushBytes;
            cd.PushConstants.StageMask = kShaderStageCompute;
        }
        cd.DebugName = shader;
        const PipelineHandle pipe = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(cd));
        EXPECT_TRUE(pipe.IsValid()) << shader;
        return pipe;
    }

    TextureHandle MakeLut(uint32_t w, uint32_t h, const char* name,
                          TextureFormat format = TextureFormat::R16G16B16A16_FLOAT)
    {
        TextureDesc d{};
        d.width = w;
        d.height = h;
        d.format = static_cast<uint32_t>(format);
        d.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess) |
                  static_cast<uint32_t>(TextureUsage::ShaderResource) |
                  static_cast<uint32_t>(TextureUsage::TransferSrc) | static_cast<uint32_t>(TextureUsage::TransferDst);
        d.debugName = name;
        const TextureHandle t = m_Device->CreateTexture(d);
        m_Textures.push_back(t);
        return t;
    }

    BufferHandle MakeBuffer(size_t bytes, uint32_t usage, BufferMemoryUsage memory, const char* name)
    {
        BufferDesc bd{};
        bd.size = bytes;
        bd.usage = usage;
        bd.memoryUsage = memory;
        bd.debugName = name;
        const BufferHandle b = m_Device->CreateBuffer(bd);
        m_Buffers.push_back(b);
        return b;
    }

    void Upload(BufferHandle b, const void* data, size_t bytes)
    {
        void* mapped = m_Device->MapBuffer(b);
        ASSERT_NE(mapped, nullptr);
        std::memcpy(mapped, data, bytes);
        m_Device->UnmapBuffer(b);
    }

    DescriptorSetHandle MakeSet(const DescriptorSetLayoutDesc& layout)
    {
        DescriptorSetDesc dsDesc{};
        dsDesc.layout = layout;
        dsDesc.transient = true;
        dsDesc.debugName = layout.debugName;
        return m_Device->CreateDescriptorSet(dsDesc);
    }

    void Submit(const std::function<void(CommandList&)>& record)
    {
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        record(*cl);
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
    }

    void RunTransmittanceAndMultiscatter()
    {
        const DescriptorSetHandle transDs = MakeSet(m_TransmittanceLayout);
        m_Device->UpdateStorageImageBinding(transDs, 0, m_Transmittance);
        m_Device->UpdateBufferBinding(transDs, 1, m_AtmoUbo, 0, sizeof(AtmosphereParametersGPU));
        const DescriptorSetHandle msDs = MakeSet(m_MultiscatterLayout);
        m_Device->UpdateStorageImageBinding(msDs, 0, m_Multiscatter);
        m_Device->UpdateCombinedImageSamplerBinding(msDs, 1, m_Transmittance, m_Sampler);
        m_Device->UpdateBufferBinding(msDs, 2, m_AtmoUbo, 0, sizeof(AtmosphereParametersGPU));

        const size_t zeroBytes = static_cast<size_t>(kMultiscatterSize) * kMultiscatterSize * 4u * sizeof(uint16_t);
        const BufferHandle zeros = MakeBuffer(zeroBytes, static_cast<uint32_t>(BufferUsage::TransferSrc),
                                              BufferMemoryUsage::Upload, "Zeros");
        const std::vector<uint8_t> zero(zeroBytes, 0u);
        Upload(zeros, zero.data(), zeroBytes);

        Submit([&](CommandList& cl) {
            cl.Barrier(ResourceBarrier::CreateTextureBarrier(m_Transmittance, ResourceState::Undefined,
                                                             ResourceState::UnorderedAccess));
            cl.SetPipeline(m_TransmittancePipe);
            cl.BindDescriptorSet(0, transDs, m_TransmittancePipe);
            cl.Dispatch(kTransmittanceWidth / 8u, kTransmittanceHeight / 8u, 1u);
            cl.Barrier(ResourceBarrier::CreateTextureBarrier(m_Transmittance, ResourceState::UnorderedAccess,
                                                             ResourceState::ShaderResource));
            cl.Barrier(ResourceBarrier::CreateTextureBarrier(m_Multiscatter, ResourceState::Undefined,
                                                             ResourceState::UnorderedAccess));
            cl.SetPipeline(m_MultiscatterPipe);
            cl.BindDescriptorSet(0, msDs, m_MultiscatterPipe);
            cl.Dispatch(kMultiscatterSize / 8u, kMultiscatterSize / 8u, 1u);
            cl.Barrier(ResourceBarrier::CreateTextureBarrier(m_Multiscatter, ResourceState::UnorderedAccess,
                                                             ResourceState::ShaderResource));
            cl.Barrier(ResourceBarrier::CreateTextureBarrier(m_NoMultiscatter, ResourceState::Undefined,
                                                             ResourceState::CopyDest));
            cl.CopyBufferToTextureSubresource(zeros, m_NoMultiscatter, 0u, 0u, kMultiscatterSize, kMultiscatterSize, 0u);
            cl.Barrier(ResourceBarrier::CreateTextureBarrier(m_NoMultiscatter, ResourceState::CopyDest,
                                                             ResourceState::ShaderResource));
        });
    }

    // Reads an rgba16f or rgba32f texture back as rgb doubles, row-major.
    std::vector<Rgb> ReadBack(TextureHandle tex, uint32_t w, uint32_t h,
                              TextureFormat format = TextureFormat::R16G16B16A16_FLOAT)
    {
        const bool wide = format == TextureFormat::R32G32B32A32_FLOAT;
        const size_t channelBytes = wide ? sizeof(float) : sizeof(uint16_t);
        const size_t bytes = static_cast<size_t>(w) * h * 4u * channelBytes;
        const BufferHandle readback = MakeBuffer(bytes, static_cast<uint32_t>(BufferUsage::TransferDst),
                                                 BufferMemoryUsage::Readback, "Readback");
        Submit([&](CommandList& cl) {
            cl.Barrier(ResourceBarrier::CreateTextureBarrier(tex, ResourceState::ShaderResource,
                                                             ResourceState::CopySource));
            cl.CopyTextureSubresourceToBuffer(tex, 0u, 0u, readback, w, h);
            cl.Barrier(ResourceBarrier::CreateTextureBarrier(tex, ResourceState::CopySource,
                                                             ResourceState::ShaderResource));
        });
        std::vector<uint8_t> raw(bytes);
        const void* mapped = m_Device->MapBuffer(readback);
        EXPECT_NE(mapped, nullptr);
        if (mapped)
            std::memcpy(raw.data(), mapped, bytes);
        m_Device->UnmapBuffer(readback);
        std::vector<Rgb> out(static_cast<size_t>(w) * h);
        for (size_t i = 0; i < out.size(); ++i)
            for (size_t c = 0; c < 3u; ++c)
            {
                const size_t offset = (i * 4u + c) * channelBytes;
                if (wide)
                {
                    float value = 0.0f;
                    std::memcpy(&value, raw.data() + offset, sizeof(value));
                    out[i][c] = value;
                }
                else
                {
                    uint16_t half = 0u;
                    std::memcpy(&half, raw.data() + offset, sizeof(half));
                    out[i][c] = Mathematics::HalfToFloat(half);
                }
            }
        return out;
    }

    // Runs the sky-view pass for a white sun of the given intensity along sunDir, and a white unit
    // moon along moonDir when one is given, for a camera cameraHeight up, and returns its texels.
    std::vector<Rgb> RunSkyView(const double sunDir[3], bool withMultiscatter, double cameraHeight = kCameraHeight,
                                float sunIntensity = 1.0f, const double* moonDir = nullptr)
    {
        SkyUBOGPU sky{};
        sky.cameraPosition[1] = static_cast<float>(cameraHeight);
        for (int c = 0; c < 3; ++c)
        {
            sky.sunDirection[c] = static_cast<float>(sunDir[c]);
            sky.sunColor[c] = 1.0f;
            sky.moonDirection[c] = moonDir ? static_cast<float>(moonDir[c]) : 0.0f;
        }
        sky.sunIntensity = sunIntensity;
        sky.moonIntensity = moonDir ? 1.0f : 0.0f;
        Upload(m_SkyUbo, &sky, sizeof(sky));

        const DescriptorSetHandle ds = MakeSet(m_SkyViewLayout);
        m_Device->UpdateStorageImageBinding(ds, 0, m_SkyView);
        m_Device->UpdateCombinedImageSamplerBinding(ds, 1, m_Transmittance, m_Sampler);
        m_Device->UpdateBufferBinding(ds, 2, m_AtmoUbo, 0, sizeof(AtmosphereParametersGPU));
        m_Device->UpdateBufferBinding(ds, 3, m_SkyUbo, 0, sizeof(SkyUBOGPU));
        m_Device->UpdateCombinedImageSamplerBinding(ds, 4, withMultiscatter ? m_Multiscatter : m_NoMultiscatter,
                                                    m_Sampler);
        Submit([&](CommandList& cl) {
            cl.Barrier(ResourceBarrier::CreateTextureBarrier(m_SkyView, ResourceState::Undefined,
                                                             ResourceState::UnorderedAccess));
            cl.SetPipeline(m_SkyViewPipe);
            cl.BindDescriptorSet(0, ds, m_SkyViewPipe);
            cl.Dispatch(kSkyViewSize / 8u, kSkyViewSize / 8u, 1u);
            cl.Barrier(ResourceBarrier::CreateTextureBarrier(m_SkyView, ResourceState::UnorderedAccess,
                                                             ResourceState::ShaderResource));
        });
        return ReadBack(m_SkyView, kSkyViewSize, kSkyViewSize, kSkyViewFormat);
    }

    // Runs sky_irradiance_table.comp over the multiscatter-lit sky for its first `heights` rows and
    // returns its cells; the cells of the rows it does not run are 0.
    SkyIrradianceTable RunSkyIrradianceTable(uint32_t heights = kSkyIrradianceTableHeights)
    {
        constexpr size_t kBytes = sizeof(float) * 4u * kSkyIrradianceTableCells;
        BufferDesc bd{};
        bd.size = kBytes;
        bd.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferDst);
        bd.memoryUsage = BufferMemoryUsage::Readback;
        bd.flags = BufferCreateFlags::PersistentlyMapped;
        bd.debugName = "SkyIrradianceTable";
        const BufferHandle data = m_Device->CreateBuffer(bd);
        m_Buffers.push_back(data);
        const DescriptorSetHandle ds = MakeSet(m_TableLayout);
        m_Device->UpdateStorageBufferBinding(ds, 0, data, 0, kBytes);
        m_Device->UpdateCombinedImageSamplerBinding(ds, 1, m_Transmittance, m_Sampler);
        m_Device->UpdateBufferBinding(ds, 2, m_AtmoUbo, 0, sizeof(AtmosphereParametersGPU));
        m_Device->UpdateCombinedImageSamplerBinding(ds, 4, m_Multiscatter, m_Sampler);
        Submit([&](CommandList& cl) {
            cl.SetPipeline(m_TablePipe);
            cl.BindDescriptorSet(0, ds, m_TablePipe);
            cl.Dispatch(kSkyIrradianceTableEntries, heights, 1u);
        });
        std::array<float, 4u * kSkyIrradianceTableCells> raw{};
        const void* mapped = m_Device->MapBuffer(data);
        EXPECT_NE(mapped, nullptr);
        if (mapped)
            std::memcpy(raw.data(), mapped, kBytes);
        m_Device->UnmapBuffer(data);
        SkyIrradianceTable table{};
        for (uint32_t i = 0; i < heights * kSkyIrradianceTableEntries; ++i)
            table[i] = ColorLinear(raw[i * 4u + 0], raw[i * 4u + 1], raw[i * 4u + 2]);
        return table;
    }

    // The transmittance LUT read through GE_SkyTransmittanceToTop at each (r, mu).
    std::vector<Rgb> LookUpTransmittance(const std::vector<std::array<double, 2>>& queries)
    {
        const float pc[4] = {m_AtmoGpu.planetRadius, m_AtmoGpu.atmosphereRadius, static_cast<float>(queries.size()),
                             0.0f};
        return RunLookupProbe(m_LookupPipe, m_LookupLayout, m_Transmittance, queries, pc);
    }

    // A lookup probe: each query's two values in, the texture read through the shaders' mapping out.
    std::vector<Rgb> RunLookupProbe(PipelineHandle pipe, const DescriptorSetLayoutDesc& layout, TextureHandle lut,
                                    const std::vector<std::array<double, 2>>& queries, const float (&pc)[4])
    {
        const size_t bytes = queries.size() * 4u * sizeof(float);
        BufferDesc bd{};
        bd.size = bytes;
        bd.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferSrc) |
                   static_cast<uint32_t>(BufferUsage::TransferDst);
        bd.memoryUsage = BufferMemoryUsage::Readback;
        bd.flags = BufferCreateFlags::PersistentlyMapped;
        bd.debugName = "LookupProbe";
        const BufferHandle data = m_Device->CreateBuffer(bd);
        m_Buffers.push_back(data);
        std::vector<float> in(queries.size() * 4u, 0.0f);
        for (size_t i = 0; i < queries.size(); ++i)
        {
            in[i * 4u + 0] = static_cast<float>(queries[i][0]);
            in[i * 4u + 1] = static_cast<float>(queries[i][1]);
        }
        m_Device->UpdateBuffer(data, 0, bytes, in.data());
        const DescriptorSetHandle ds = MakeSet(layout);
        m_Device->UpdateCombinedImageSamplerBinding(ds, 0, lut, m_Sampler);
        m_Device->UpdateStorageBufferBinding(ds, 1, data, 0, bytes);
        Submit([&](CommandList& cl) {
            cl.SetPipeline(pipe);
            cl.BindDescriptorSet(0, ds, pipe);
            cl.SetPushConstants(pc);
            cl.Dispatch(static_cast<uint32_t>((queries.size() + 63u) / 64u), 1u, 1u);
        });
        std::vector<float> out(queries.size() * 4u);
        const void* mapped = m_Device->MapBuffer(data);
        EXPECT_NE(mapped, nullptr);
        if (mapped)
            std::memcpy(out.data(), mapped, bytes);
        m_Device->UnmapBuffer(data);
        std::vector<Rgb> result(queries.size());
        for (size_t i = 0; i < queries.size(); ++i)
            result[i] = {out[i * 4u + 0], out[i * 4u + 1], out[i * 4u + 2]};
        return result;
    }

    std::unique_ptr<IDevice> m_Device;
    AtmosphereParametersGPU m_AtmoGpu{};
    Atmosphere m_Atmo{};
    DescriptorSetLayoutDesc m_TransmittanceLayout{};
    DescriptorSetLayoutDesc m_MultiscatterLayout{};
    DescriptorSetLayoutDesc m_SkyViewLayout{};
    DescriptorSetLayoutDesc m_LookupLayout{};
    DescriptorSetLayoutDesc m_MsLookupLayout{};
    PipelineHandle m_TransmittancePipe{};
    PipelineHandle m_MultiscatterPipe{};
    PipelineHandle m_SkyViewPipe{};
    PipelineHandle m_LookupPipe{};
    PipelineHandle m_MsLookupPipe{};
    DescriptorSetLayoutDesc m_TableLayout{};
    PipelineHandle m_TablePipe{};
    SamplerHandle m_Sampler{};
    TextureHandle m_Transmittance{};
    TextureHandle m_Multiscatter{};
    TextureHandle m_NoMultiscatter{};
    TextureHandle m_SkyView{};
    BufferHandle m_AtmoUbo{};
    BufferHandle m_SkyUbo{};
    std::vector<TextureHandle> m_Textures;
    std::vector<BufferHandle> m_Buffers;
};

void SunDirection(double elevationDegrees, double out[3])
{
    const double e = elevationDegrees * kPi / 180.0;
    out[0] = std::cos(e);
    out[1] = std::sin(e);
    out[2] = 0.0;
}

// The binary16 encoding of a small non-negative integer (exact below 2048): 2^e x (1 + m / 1024).
uint16_t HalfOfSmallInteger(uint32_t n)
{
    if (n == 0u)
        return 0u;
    uint32_t e = 0u;
    while ((n >> (e + 1u)) != 0u)
        ++e;
    const uint32_t mantissa = (n - (1u << e)) << (10u - e);
    return static_cast<uint16_t>(((e + 15u) << 10u) | mantissa);
}

// |actual / expected - 1| per channel, the largest of the three.
double WorstRatioError(const Rgb& actual, const Rgb& expected)
{
    double worst = 0.0;
    for (int c = 0; c < 3; ++c)
        worst = std::max(worst, std::fabs(actual[c] / expected[c] - 1.0));
    return worst;
}

// The sine of the elevation at sky-view LUT row edge v (the inverse of SkyViewRowAtElevation's map).
double SkyViewRowEdgeSine(double v)
{
    const double s = v * 2.0 - 1.0;
    return std::sin((s < 0.0 ? -1.0 : 1.0) * s * s * 0.5 * kPi);
}

// The irradiance on a level face from the sky-view LUT's upper hemisphere: each texel's radiance times
// its cos-weighted solid angle, daz * (sin^2 el1 - sin^2 el0) / 2. The rows from v = 0.5 up start at
// local elevation 0 at any eye height (GE_SkyViewLutUvToDir does not depend on the height).
Rgb IntegrateSkyViewIrradiance(const std::vector<Rgb>& skyView)
{
    Rgb irradiance{0.0, 0.0, 0.0};
    const double azimuthStep = 2.0 * kPi / kSkyViewSize;
    for (uint32_t y = kSkyViewSize / 2u; y < kSkyViewSize; ++y)
    {
        const double sin0 = SkyViewRowEdgeSine(static_cast<double>(y) / kSkyViewSize);
        const double sin1 = SkyViewRowEdgeSine(static_cast<double>(y + 1u) / kSkyViewSize);
        const double weight = azimuthStep * (sin1 * sin1 - sin0 * sin0) * 0.5;
        for (uint32_t x = 0; x < kSkyViewSize; ++x)
            for (int c = 0; c < 3; ++c)
                irradiance[c] += skyView[static_cast<size_t>(y) * kSkyViewSize + x][c] * weight;
    }
    return irradiance;
}

// The sun cosine entry `index` of the sky irradiance table holds.
float SkyIrradianceTableSunCosine(uint32_t index)
{
    const float t = static_cast<float>(index) / static_cast<float>(kSkyIrradianceTableEntries - 1u);
    const float s = -kSkyIrradianceSunCosineFloorRoot + t * (1.0f + kSkyIrradianceSunCosineFloorRoot);
    return s * std::abs(s);
}

ColorLinear LerpRgb(const ColorLinear& a, const ColorLinear& b, float t)
{
    return ColorLinear(Math::Lerp(a.r, b.r, t), Math::Lerp(a.g, b.g, t), Math::Lerp(a.b, b.b, t));
}

// The table at sun cosine `sunCosine` and height `heightShare` (the height over the atmosphere's
// thickness), bilinear as ibl.glsl reads it, clamped to the table's ends.
ColorLinear SampleSkyIrradianceTable(const SkyIrradianceTable& table, float sunCosine, float heightShare)
{
    const float s = std::copysign(std::sqrt(std::abs(sunCosine)), sunCosine);
    const float position = Math::Clamp01((s + kSkyIrradianceSunCosineFloorRoot) /
                                         (1.0f + kSkyIrradianceSunCosineFloorRoot)) *
                           static_cast<float>(kSkyIrradianceTableEntries - 1u);
    const uint32_t lower = std::min(static_cast<uint32_t>(position), kSkyIrradianceTableEntries - 2u);
    const float f = position - static_cast<float>(lower);
    const float rowPosition =
        std::sqrt(Math::Clamp01(heightShare)) * static_cast<float>(kSkyIrradianceTableHeights - 1u);
    const uint32_t row = std::min(static_cast<uint32_t>(rowPosition), kSkyIrradianceTableHeights - 2u);
    const float g = rowPosition - static_cast<float>(row);
    const uint32_t nearCell = row * kSkyIrradianceTableEntries + lower;
    const uint32_t farCell = nearCell + kSkyIrradianceTableEntries;
    return LerpRgb(LerpRgb(table[nearCell], table[nearCell + 1u], f), LerpRgb(table[farCell], table[farCell + 1u], f), g);
}

} // namespace

// The transmittance the sky reads at the horizon from 3 m: the LUT's edge column is the grazing
// ray, so a read there returns the grazing path, not a mix of it with a short path into the ground
// (0.59/0.50/0.47 against the exact 0.156/0.017/0.0001), and a sun below the horizon reads 0.
TEST_F(SkyAtmosphereLutReferenceTest, TheTransmittanceLookupMatchesTheIntegralAtTheHorizonAndShadowsBelowIt)
{
    const double r = m_Atmo.PlanetRadius + kCameraHeight;
    const std::vector<std::array<double, 2>> queries = {{r, 0.5}, {r, 0.05}, {r, 0.0}, {r, -0.02}};
    const std::vector<Rgb> got = LookUpTransmittance(queries);
    ASSERT_EQ(got.size(), queries.size());
    for (size_t i = 0; i < 3u; ++i)
    {
        const Rgb expected = TransmittanceToTop(m_Atmo, r, queries[i][1]);
        // Compared as optical depth, -ln T: a transmittance's relative error is its optical depth's
        // absolute error, so blue at the horizon (depth 9.8, T 5e-5) reads 4.7 % off in T from a
        // 0.5 % error in depth, the bilinear read across the grazing columns. That error grows with
        // the aerosol near the ground: measured worst 0.5 % in pristine air and 1.2 % through the
        // default crisp day's aerosol (green at the horizon, depth 9.6, T 7e-5); the absolute term
        // covers fp16 near T = 1. Through the default aerosol the grazing ray from the ground carries
        // blue at an optical depth over 14, and through a typical day's (0.15) every channel at 16 to
        // 23 (T 1e-7 to 1e-10), below fp16's smallest normal value: there the LUT has to read as dark
        // as fp16 can hold, no more.
        ExpectOpticalDepthMatches(got[i], expected, r, queries[i][1]);
    }
    for (int c = 0; c < 3; ++c)
        EXPECT_EQ(got[3][c], 0.0) << "a sun 1.1 degrees below the horizon reaches the camera through the planet: "
                                  << Describe(got[3]);
}

// Psi_ms, the multiple-scattering LUT, against Hillaire's normalisation: both sphere integrals carry
// the uniform-area weight and the isotropic phase, so L2 is 1 / (4 pi) of a sum weighted by the
// solid angle alone. The texels span a high sun, a low sun and a sun below the horizon (where only
// the air the planet does not shadow is lit), on the ground (the lowest row) and at 9.7 km.
TEST_F(SkyAtmosphereLutReferenceTest, TheMultiscatterLutIsHillairesPsi)
{
    const std::vector<Rgb> lut = ReadBack(m_Multiscatter, kMultiscatterSize, kMultiscatterSize);
    const double shell = m_Atmo.TopRadius - m_Atmo.PlanetRadius;
    const std::array<std::array<uint32_t, 2>, 5> texels = {{{26u, 0u}, {17u, 0u}, {14u, 0u}, {26u, 3u}, {20u, 3u}}};
    for (const auto& [x, y] : texels)
    {
        // The LUT's texel centres span the full range (the half-texel inset).
        const double muSun = static_cast<double>(x) / (kMultiscatterSize - 1u) * 2.0 - 1.0;
        const double r = m_Atmo.PlanetRadius + static_cast<double>(y) / (kMultiscatterSize - 1u) * shell;
        const Rgb expected = PsiMs(m_Atmo, r, muSun);
        const Rgb& actual = lut[static_cast<size_t>(y) * kMultiscatterSize + x];
        EXPECT_LT(WorstRatioError(actual, expected), 0.03)
            << "texel (" << x << ", " << y << ") sun zenith cosine " << muSun << ", height " << (r - m_Atmo.PlanetRadius)
            << " m: LUT " << Describe(actual) << ", Hillaire " << Describe(expected);
    }
}

// Under a hazy day's aerosol (optical depth 0.11 at single-scattering albedo 0.9) the multiple
// scattering on the ground and 9.7 km up, sun 48 degrees high, with the ground's bounce at the
// default albedo 0.3: without the bounce the LUT holds 0.28x (ground) to 0.41x (9.7 km) of this.
TEST_F(SkyAtmosphereLutReferenceTest, UnderHazeTheMultiscatterLutCarriesTheGroundsBounce)
{
    for (int c = 0; c < 3; ++c)
    {
        m_AtmoGpu.betaMie[c] = 8.333e-5f;
        m_AtmoGpu.mieAbsorption[c] = 9.259e-6f;
    }
    m_Atmo = FromGpu(m_AtmoGpu);
    Upload(m_AtmoUbo, &m_AtmoGpu, sizeof(m_AtmoGpu));
    RunTransmittanceAndMultiscatter();
    const std::vector<Rgb> lut = ReadBack(m_Multiscatter, kMultiscatterSize, kMultiscatterSize);
    const double shell = m_Atmo.TopRadius - m_Atmo.PlanetRadius;
    for (const uint32_t y : {0u, 3u})
    {
        constexpr uint32_t x = 27u;
        const double muSun = static_cast<double>(x) / (kMultiscatterSize - 1u) * 2.0 - 1.0;
        const double r = m_Atmo.PlanetRadius + static_cast<double>(y) / (kMultiscatterSize - 1u) * shell;
        const Rgb expected = PsiMs(m_Atmo, r, muSun);
        const Rgb& actual = lut[static_cast<size_t>(y) * kMultiscatterSize + x];
        EXPECT_LT(WorstRatioError(actual, expected), 0.03)
            << "row " << y << ": LUT " << Describe(actual) << ", Hillaire with the ground " << Describe(expected);
    }
}

// The sky-view march's single scattering at the horizon, multiple scattering left out: each step's
// in-scatter integrated against the transmittance from the step's start. Weighted by the
// transmittance after the step, the 17.7 km horizon steps come out at 0.95/0.88/0.73 of the integral.
TEST_F(SkyAtmosphereLutReferenceTest, TheSkyViewSingleScatterMatchesTheIntegralAtTheHorizon)
{
    double sun[3];
    SunDirection(41.6, sun);
    const std::vector<Rgb> lut = RunSkyView(sun, false);
    const uint32_t horizonRow = kSkyViewSize / 2u;
    for (const uint32_t column : {kSkyViewSize / 2u, 0u})
    {
        double dir[3];
        SkyViewTexelDirection(m_Atmo, column, horizonRow, dir);
        const Rgb expected = SkyRadiance(m_Atmo, dir, sun, 4096, false);
        const Rgb& actual = lut[static_cast<size_t>(horizonRow) * kSkyViewSize + column];
        EXPECT_LT(WorstRatioError(actual, expected), 0.03)
            << "column " << column << " (toward the sun is " << kSkyViewSize / 2u << "): LUT " << Describe(actual)
            << ", integral " << Describe(expected);
    }
}

// The horizon 90 degrees from the sun at 10 h, against the integral with the Mie theory phase of the
// OPAC continental aerosol there (0.02526 per steradian at 90.5 degrees, Hess, Koepke and Schult
// 1998; the computation is in the sky follow-on evidence, mie_opac.py). The aerosol's side scatter
// is what lifts the horizon around the sky: the Cornette-Shanks lobe at g 0.8 the sky used before
// scatters 0.0078 there, and under the pristine aerosol it left this horizon 10 % (red) to 3 % (blue)
// under the integral. Measured 1.3 % under the default crisp day's aerosol.
TEST_F(SkyAtmosphereLutReferenceTest, TheAerosolScattersToTheSideAsMieTheoryDoes)
{
    double sun[3];
    SunDirection(41.6, sun);
    const std::vector<Rgb> lut = RunSkyView(sun, false);
    const uint32_t horizonRow = kSkyViewSize / 2u;
    const uint32_t sideColumn = kSkyViewSize * 3u / 4u; // 90.7 degrees of azimuth from the sun
    double dir[3];
    SkyViewTexelDirection(m_Atmo, sideColumn, horizonRow, dir);
    const double cosTheta = dir[0] * sun[0] + dir[1] * sun[1] + dir[2] * sun[2];
    ASSERT_NEAR(std::acos(cosTheta) * 180.0 / kPi, 90.5, 0.1);
    constexpr double kOpacMiePhaseAt90_5 = 0.02526;
    const Rgb expected = SkyRadiance(m_Atmo, dir, sun, 4096, false, kCameraHeight, kOpacMiePhaseAt90_5);
    const Rgb& actual = lut[static_cast<size_t>(horizonRow) * kSkyViewSize + sideColumn];
    EXPECT_LT(WorstRatioError(actual, expected), 0.03)
        << "LUT " << Describe(actual) << ", integral with the Mie phase " << Describe(expected);
}

// The sun 2 degrees below the horizon: the planet shadows the near-ground air, so only the air high
// enough to still see the sun scatters it. Without the shadow the horizon toward the sun is 22x
// (red) to 19000x (blue) brighter than this.
TEST_F(SkyAtmosphereLutReferenceTest, ASunBelowTheHorizonIsShadowedByThePlanet)
{
    double sun[3];
    SunDirection(-2.0, sun);
    const std::vector<Rgb> lut = RunSkyView(sun, false);
    for (const uint32_t row : {kSkyViewSize / 2u, SkyViewRowAtElevation(10.0)})
    {
        double dir[3];
        SkyViewTexelDirection(m_Atmo, kSkyViewSize / 2u, row, dir);
        const Rgb expected = SkyRadiance(m_Atmo, dir, sun, 4096, false);
        const Rgb& actual = lut[static_cast<size_t>(row) * kSkyViewSize + kSkyViewSize / 2u];
        for (int c = 0; c < 3; ++c)
            EXPECT_NEAR(actual[c], expected[c], expected[c] * 0.03 + 1e-6)
                << "row " << row << " channel " << c << ": LUT " << Describe(actual) << ", integral "
                << Describe(expected);
    }
}

// The whole chain at the horizon and 10 degrees up, with the multiscatter LUT the pass reads: what
// the sky draws there for the Basic 3D template's 10 h sun. Before the model was fixed this was 2 to
// 5 times the integral and blue where the integral is near-white. Under the default crisp day's
// aerosol, with the ground's bounce at albedo 0.3, the worst channel is 1.1 % off, 10 degrees up
// (2.1 % under a typical day's, optical depth 0.15).
// Without the multiscatter LUT's
// half-texel inset its lowest row sits 1.6 km up, the near-ground samples of the horizon ray read
// the multiple scattering of thinner air, and the horizon's blue comes out 5.7 % over the integral
// (17 % under a hazy day's aerosol).
TEST_F(SkyAtmosphereLutReferenceTest, TheSkyViewRadianceMatchesTheIntegralWithMultipleScattering)
{
    double sun[3];
    SunDirection(41.6, sun);
    const std::vector<Rgb> lut = RunSkyView(sun, true);
    for (const uint32_t row : {kSkyViewSize / 2u, SkyViewRowAtElevation(10.0)})
    {
        double dir[3];
        SkyViewTexelDirection(m_Atmo, kSkyViewSize / 2u, row, dir);
        const Rgb expected = SkyRadiance(m_Atmo, dir, sun, 4096, true);
        const Rgb& actual = lut[static_cast<size_t>(row) * kSkyViewSize + kSkyViewSize / 2u];
        EXPECT_LT(WorstRatioError(actual, expected), 0.03)
            << "row " << row << ": LUT " << Describe(actual) << ", integral " << Describe(expected);
    }
}

// The moon lights the night sky as the sun lights the day, from its own direction through the same
// transmittance, phases and multiple scattering, in the colour of the moon's light
// (SkySystemConfig::moonColor). The sun 30 degrees under contributes nothing, so the night sky toward the
// moon at the horizon and 10 degrees up is the moon's integral alone.
TEST_F(SkyAtmosphereLutReferenceTest, TheMoonLightsTheNightSkyFromItsOwnDirection)
{
    double sun[3];
    SunDirection(-30.0, sun);
    const double moonElevation = 40.0 * kPi / 180.0;
    const double moon[3] = {-std::cos(moonElevation), std::sin(moonElevation), 0.0};
    const ColorLinear moonColor = Rendering::SkySystemConfig{}.moonColor;
    const std::vector<Rgb> lut = RunSkyView(sun, true, kCameraHeight, 1.0f, moon);
    for (const uint32_t row : {kSkyViewSize / 2u, SkyViewRowAtElevation(10.0)})
    {
        double dir[3];
        SkyViewTexelDirection(m_Atmo, 0u, row, dir);
        Rgb expected = SkyRadiance(m_Atmo, dir, moon, 4096, true);
        expected[0] *= moonColor.r;
        expected[1] *= moonColor.g;
        expected[2] *= moonColor.b;
        const Rgb& actual = lut[static_cast<size_t>(row) * kSkyViewSize];
        EXPECT_LT(WorstRatioError(actual, expected), 0.03)
            << "row " << row << ": LUT " << Describe(actual) << ", the moon's integral " << Describe(expected);
    }
}

// In the twilight band both bodies light the sky in the same bake: the sun 6 degrees under and the
// moon 25 degrees up on the opposite side. Scattering is linear in each source, so the two-source
// bake is the sum of the sun's bake and the moon's bake at every texel; the moon's share must be a
// real part of the sky there, or the sum would hold for a bake that drops the moon.
TEST_F(SkyAtmosphereLutReferenceTest, InTheTwilightBandTheSkyIsTheSumOfTheSunsAndTheMoonsLight)
{
    double sun[3];
    SunDirection(-6.0, sun);
    const double moonElevation = 25.0 * kPi / 180.0;
    const double moon[3] = {std::cos(moonElevation), std::sin(moonElevation), 0.0};
    const std::vector<Rgb> both = RunSkyView(sun, true, kCameraHeight, 1.0f, moon);
    const std::vector<Rgb> sunOnly = RunSkyView(sun, true, kCameraHeight, 1.0f);
    const std::vector<Rgb> moonOnly = RunSkyView(sun, true, kCameraHeight, 0.0f, moon);

    double worst = 0.0;
    size_t worstTexel = 0;
    for (size_t texel = 0; texel < both.size(); ++texel)
        for (int c = 0; c < 3; ++c)
        {
            const double sum = sunOnly[texel][c] + moonOnly[texel][c];
            const double error = std::abs(both[texel][c] - sum) / std::max(sum, 1e-30);
            if (error > worst)
            {
                worst = error;
                worstTexel = texel;
            }
        }
    const size_t zenith = static_cast<size_t>(SkyViewRowAtElevation(89.0)) * kSkyViewSize;
    const double moonShareAtZenith = moonOnly[zenith][1] / std::max(both[zenith][1], 1e-30);
    EXPECT_LT(worst, 1e-4) << "texel " << worstTexel << ": both " << Describe(both[worstTexel]) << ", sun "
                           << Describe(sunOnly[worstTexel]) << " + moon " << Describe(moonOnly[worstTexel]);
    EXPECT_GT(moonShareAtZenith, 0.05) << "the moon's share of the zenith's green, " << moonShareAtZenith
                                       << ", is too small for the sum to say anything about the moon";
}

// A camera 30 km up sees the sky down to the planet's horizon, 5.6 degrees below the horizontal:
// 3 degrees down, the view ray grazes the air 21 km up. A bake that folds every texel below the
// horizontal up to it reads the thin air above the camera there instead, 0.26x to 0.31x this.
TEST_F(SkyAtmosphereLutReferenceTest, AtAltitudeTheSkyViewReachesDownToThePlanetsHorizon)
{
    constexpr double kAltitude = 30000.0;
    double sun[3];
    SunDirection(41.6, sun);
    const std::vector<Rgb> lut = RunSkyView(sun, false, kAltitude);
    // The row whose texel centre sits nearest 3 degrees below the horizontal (the inverse of the
    // sky-view LUT's elevation warp).
    const double s = -std::sqrt(2.0 * 3.0 / 180.0);
    const uint32_t row = static_cast<uint32_t>(std::lround(0.5 * (s + 1.0) * kSkyViewSize - 0.5));
    for (const uint32_t column : {kSkyViewSize / 2u, 0u})
    {
        double dir[3];
        SkyViewTexelDirection(m_Atmo, column, row, dir, kAltitude);
        ASSERT_LT(dir[1], -0.05) << "row " << row << " is not below the horizontal";
        const Rgb expected = SkyRadiance(m_Atmo, dir, sun, 4096, false, kAltitude);
        const Rgb& actual = lut[static_cast<size_t>(row) * kSkyViewSize + column];
        EXPECT_LT(WorstRatioError(actual, expected), 0.03)
            << "column " << column << " (toward the sun is " << kSkyViewSize / 2u << "): LUT " << Describe(actual)
            << ", integral " << Describe(expected);
    }
}

// Every texel below the horizon stores its own azimuth's horizon, down to the nadir: on the ground
// and at 30 km the bottom row equals the row just below the planet's horizon. A fold that raised y
// and renormalised turned the texels near the nadir, whose horizontal part is tiny, toward the
// zenith on the ground and toward the nadir at altitude.
TEST_F(SkyAtmosphereLutReferenceTest, TheTexelsNearTheNadirHoldTheirAzimuthsHorizon)
{
    double sun[3];
    SunDirection(41.6, sun);
    for (const double altitude : {kCameraHeight, 30000.0})
    {
        const std::vector<Rgb> lut = RunSkyView(sun, false, altitude);
        // 6 degrees below the horizontal: below the planet's horizon at both altitudes.
        const double s = -std::sqrt(2.0 * 6.0 / 180.0);
        const uint32_t foldedRow = static_cast<uint32_t>(std::lround(0.5 * (s + 1.0) * kSkyViewSize - 0.5));
        for (const uint32_t column : {kSkyViewSize / 2u, kSkyViewSize / 4u})
        {
            const Rgb& nadir = lut[column];
            const Rgb& folded = lut[static_cast<size_t>(foldedRow) * kSkyViewSize + column];
            EXPECT_LT(WorstRatioError(nadir, folded), 0.01)
                << "altitude " << altitude << " m, column " << column << ": bottom row " << Describe(nadir)
                << ", row " << foldedRow << " " << Describe(folded);
        }
    }
}

// The sky-view march reads the multiscatter LUT at the texel the bake wrote for its height and sun:
// with a LUT whose every texel holds its own column and row, a read at the parameters a texel
// centre stands for (the ground row at height 0, the top row at the top) returns that texel
// exactly. A reader that maps the height straight onto [0, 1] lands between rows: on the ground it
// reads the multiple scattering baked for 1.6 km up.
TEST_F(SkyAtmosphereLutReferenceTest, TheSkyViewReadsTheMultiscatterTexelTheBakeWrote)
{
    // rgba16f like the real LUT: always filterable, and it holds the indices 0 to 31 exactly.
    const size_t texels = static_cast<size_t>(kMultiscatterSize) * kMultiscatterSize;
    std::vector<uint16_t> values(texels * 4u);
    for (uint32_t y = 0; y < kMultiscatterSize; ++y)
        for (uint32_t x = 0; x < kMultiscatterSize; ++x)
        {
            uint16_t* t = values.data() + (static_cast<size_t>(y) * kMultiscatterSize + x) * 4u;
            t[0] = HalfOfSmallInteger(x);
            t[1] = HalfOfSmallInteger(y);
            t[2] = HalfOfSmallInteger(0u);
            t[3] = HalfOfSmallInteger(1u);
        }
    const TextureHandle indexed = MakeLut(kMultiscatterSize, kMultiscatterSize, "IndexedMultiscatter");
    const BufferHandle upload = MakeBuffer(values.size() * sizeof(uint16_t),
                                           static_cast<uint32_t>(BufferUsage::TransferSrc), BufferMemoryUsage::Upload,
                                           "IndexedUpload");
    Upload(upload, values.data(), values.size() * sizeof(uint16_t));
    Submit([&](CommandList& cl) {
        cl.Barrier(ResourceBarrier::CreateTextureBarrier(indexed, ResourceState::Undefined, ResourceState::CopyDest));
        cl.CopyBufferToTextureSubresource(upload, indexed, 0u, 0u, kMultiscatterSize, kMultiscatterSize, 0u);
        cl.Barrier(ResourceBarrier::CreateTextureBarrier(indexed, ResourceState::CopyDest, ResourceState::ShaderResource));
    });

    std::vector<std::array<double, 2>> queries;
    std::vector<std::array<uint32_t, 2>> want;
    for (const uint32_t y : {0u, 1u, 7u, 16u, kMultiscatterSize - 1u})
        for (const uint32_t x : {0u, 13u, kMultiscatterSize - 1u})
        {
            const double sunCos = static_cast<double>(x) / (kMultiscatterSize - 1u) * 2.0 - 1.0;
            const double height = static_cast<double>(y) / (kMultiscatterSize - 1u);
            queries.push_back({sunCos, height});
            want.push_back({x, y});
        }
    const float pc[4] = {static_cast<float>(queries.size()), 0.0f, 0.0f, 0.0f};
    const std::vector<Rgb> got = RunLookupProbe(m_MsLookupPipe, m_MsLookupLayout, indexed, queries, pc);
    ASSERT_EQ(got.size(), queries.size());
    for (size_t i = 0; i < got.size(); ++i)
    {
        EXPECT_NEAR(got[i][0], want[i][0], 0.01) << "sun cosine " << queries[i][0] << ": read column " << got[i][0];
        EXPECT_NEAR(got[i][1], want[i][1], 0.01)
            << "height " << queries[i][1] << " of the shell: read row " << got[i][1] << ", the bake wrote row "
            << want[i][1] << " there";
    }
}

// A moonless night sky is about 1.7e-4 cd/m2 (Leinert et al. 1998): 8.4e-7 scene-linear on the
// 203-nit anchor, below binary16's smallest normal, 6.1e-5. The sky-view march is linear in the
// sun's intensity, so a sun dimmed until the zenith texel holds that level makes the real pass
// write a night radiance into the LUT. Every texel must then read back as the day sky times the
// dimming, within 1 %. A binary16 LUT keeps such values only as subnormals, 6e-8 apart (about 7 %
// of the zenith's level), or flushes them to 0.
TEST_F(SkyAtmosphereLutReferenceTest, ANightRadianceBelowTheHalfFloatFloorReadsBackWithinOnePercent)
{
    constexpr double kNightZenithRadiance = 1.7e-4 / 203.0;
    constexpr double kHalfSmallestNormal = 6.103515625e-5;

    double sun[3];
    SunDirection(41.6, sun);
    const std::vector<Rgb> day = RunSkyView(sun, true);
    const Rgb& dayZenith = day[static_cast<size_t>(kSkyViewSize - 1u) * kSkyViewSize + kSkyViewSize / 2u];
    const double dimming = kNightZenithRadiance / std::max({dayZenith[0], dayZenith[1], dayZenith[2]});

    double brightest = 0.0;
    for (const Rgb& texel : day)
        brightest = std::max({brightest, texel[0], texel[1], texel[2]});
    ASSERT_LT(brightest * dimming, kHalfSmallestNormal) << "the dimmed sky must lie wholly below the binary16 floor";

    const std::vector<Rgb> night = RunSkyView(sun, true, kCameraHeight, static_cast<float>(dimming));
    double worst = 0.0;
    size_t worstTexel = 0u;
    size_t outside = 0u;
    for (size_t i = 0; i < day.size(); ++i)
    {
        if (day[i][0] <= 0.0 || day[i][1] <= 0.0 || day[i][2] <= 0.0)
            continue;
        const Rgb expected{day[i][0] * dimming, day[i][1] * dimming, day[i][2] * dimming};
        const double error = WorstRatioError(night[i], expected);
        if (error > 0.01)
            ++outside;
        if (error > worst)
        {
            worst = error;
            worstTexel = i;
        }
    }
    const Rgb& zenith = night[static_cast<size_t>(kSkyViewSize - 1u) * kSkyViewSize + kSkyViewSize / 2u];
    EXPECT_EQ(outside, 0u) << outside << " of " << day.size() << " texels are more than 1 % off; the worst, texel "
                           << worstTexel << ", is " << worst * 100.0 << " % off: read " << Describe(night[worstTexel])
                           << ". The zenith reads " << Describe(zenith) << " for " << kNightZenithRadiance;
}

// The sky irradiance table is the sky-view LUT's upper hemisphere integrated against the cosine:
// at three sun heights (near 5, 30 and 70 degrees) each channel is within 10 % of the LUT's integral
// for a camera at the table's 1 m lift.
TEST_F(SkyAtmosphereLutReferenceTest, TheSkyIrradianceTableIsTheSkyViewIntegratedOverTheUpperHemisphere)
{
    const SkyIrradianceTable table = RunSkyIrradianceTable();
    for (const double elevationDegrees : {5.0, 30.0, 70.0})
    {
        const double target = std::sin(elevationDegrees * kPi / 180.0);
        uint32_t entry = 0u;
        for (uint32_t i = 1; i < kSkyIrradianceTableEntries; ++i)
            if (std::fabs(SkyIrradianceTableSunCosine(i) - target) <
                std::fabs(SkyIrradianceTableSunCosine(entry) - target))
                entry = i;
        const double mu = SkyIrradianceTableSunCosine(entry);
        const double sunDir[3] = {std::sqrt(1.0 - mu * mu), mu, 0.0};
        const Rgb expected = IntegrateSkyViewIrradiance(RunSkyView(sunDir, true, 1.0));
        const Rgb actual{table[entry].r, table[entry].g, table[entry].b};
        EXPECT_LT(WorstRatioError(actual, expected), 0.10)
            << "entry " << entry << " (sun cosine " << mu << ") reads " << Describe(actual) << ", the LUT's integral is "
            << Describe(expected);
    }
}

// The table's light grows with the sun's height, and with the sun 20 degrees under the horizon it is
// the planet's shadow: no more than 1e-4 of the noon light.
TEST_F(SkyAtmosphereLutReferenceTest, TheSkyIrradianceTableGrowsWithTheSunAndIsDarkAtItsLowestEntry)
{
    const SkyIrradianceTable table = RunSkyIrradianceTable();
    for (uint32_t i = 1; i < kSkyIrradianceTableEntries; ++i)
        EXPECT_GE(ColorUtils::LinearRec709Luminance(table[i]), ColorUtils::LinearRec709Luminance(table[i - 1u]))
            << "entry " << i << " (sun cosine " << SkyIrradianceTableSunCosine(i) << ")";
    const float noon = ColorUtils::LinearRec709Luminance(table[kSkyIrradianceTableEntries - 1u]);
    EXPECT_GT(noon, 0.0f);
    EXPECT_LE(ColorUtils::LinearRec709Luminance(table.front()), 1.0e-4f * noon)
        << "the lowest entry (sun cosine " << SkyIrradianceTableSunCosine(0u) << ") reads "
        << ColorUtils::LinearRec709Luminance(table.front());
}

// The lighting cubes as sky_capture_cube.frag bakes them: the sky over the bake eye's zenith along
// the eye's up, and under the horizon the ground lit by the world sun as the eye sees it.
namespace
{
// The capture's ground, in the cubes' units (E / pi): albedo times the sky's irradiance only.
constexpr float kBakeGroundAlbedo = 0.3f;
// The irradiance convolution reads a box-blurred mip, so the near-horizon samples of the +Y lobe
// carry this share of the ground's radiance.
constexpr float kBakeGroundLeak = 0.01f;
struct SkyLightBake
{
    const char* Name;
    ColorLinear CubeUp;      // the irradiance cube at +Y
    ColorLinear CubeGrazing; // the prefilter cube at a grazing reflection: half sky, half ground
    float SunCosine = 1.0f;  // the sun's cosine at the bake eye: the environment block's column holds the table at it
    float HeightShare = 0.0f; // the bake eye's height over the atmosphere's thickness
};

ColorLinear Scaled(const ColorLinear& c, float s)
{
    return ColorLinear(c.r * s, c.g * s, c.b * s);
}

ColorLinear Sum(const ColorLinear& a, const ColorLinear& b)
{
    return ColorLinear(a.r + b.r, a.g + b.g, a.b + b.b);
}

// The sun cosine sky_capture_cube.frag lights its ground with: the world sun at the bake eye's up.
float CaptureGroundSunCosine(const Mathematics::Vector3& sunWS, const Mathematics::Vector3& eyeUpWS)
{
    return Mathematics::Vector3::Dot(sunWS, eyeUpWS.NormalizeOr(Mathematics::Vector3(0.0f, 1.0f, 0.0f)));
}

// A bake for an eye whose up makes `eyeAngleDegrees` with the sun.
SkyLightBake BakeAt(const char* name, const SkyIrradianceTable& irradiance, const Mathematics::Vector3& sunWS,
                    float eyeAngleDegrees)
{
    const Mathematics::Vector3 side =
        Mathematics::Vector3::Cross(sunWS, Mathematics::Vector3(1.0f, 0.0f, 0.0f)).NormalizeOr(Mathematics::Vector3(0.0f, 0.0f, 1.0f));
    const float angle = static_cast<float>(eyeAngleDegrees * kPi / 180.0);
    const Mathematics::Vector3 eyeUp = (sunWS * std::cos(angle) + side * std::sin(angle)).NormalizeOr(sunWS);
    const ColorLinear sky = SampleSkyIrradianceTable(irradiance, Mathematics::Vector3::Dot(eyeUp, sunWS), 0.0f);
    const ColorLinear ground =
        Scaled(SampleSkyIrradianceTable(irradiance, CaptureGroundSunCosine(sunWS, eyeUp), 0.0f), kBakeGroundAlbedo);
    return {name, Sum(sky, Scaled(ground, kBakeGroundLeak)), Scaled(Sum(sky, ground), 0.5f),
            Mathematics::Vector3::Dot(eyeUp, sunWS)};
}

// The table's term at sun cosine `mu` and height share `heightShare` for a direction with `upShare`: the ground
// row blended into the height's row by the up share (GE_SkyLightTarget, GE_SkyLightBakeTarget).
ColorLinear SkyLightTerm(const SkyIrradianceTable& irradiance, float mu, float heightShare, float upShare)
{
    const ColorLinear ground = SampleSkyIrradianceTable(irradiance, mu, 0.0f);
    const ColorLinear height = SampleSkyIrradianceTable(irradiance, mu, heightShare);
    return ColorLinear(ground.r + (height.r - ground.r) * upShare, ground.g + (height.g - ground.g) * upShare,
                       ground.b + (height.b - ground.b) * upShare);
}

// sky_light.glsl's kSkyLightTermMin: the least a channel of the bake eye's term divides by.
constexpr float kSkyLightTermMin = 1.0e-30f;

// One channel of GE_SkyLightShaped: the read times the point's term over the bake eye's term and the floor's share,
// at most kSkyLightShapeMax times the point's term.
float ShapedChannel(float read, float target, float held, float floorShare)
{
    return std::min(read * (target / std::max(held, kSkyLightTermMin)) * floorShare, kSkyLightShapeMax * target);
}

// sky_light.glsl's sky light (GE_SkyLightShaped) at sun cosine `mu`, height share `heightShare` and up share
// `upShare`: a cube read times the point's term over the bake eye's term, the bake eye's term at least the floor in
// luminance, at most kSkyLightShapeMax times the point's term; with the cubes under the floor, the point's term.
ColorLinear ShadedSkyLight(const SkyIrradianceTable& irradiance, const SkyLightBake& bake, const ColorLinear& read,
                           float mu, float heightShare, float upShare)
{
    const ColorLinear target = SkyLightTerm(irradiance, mu, heightShare, upShare);
    const ColorLinear held = SkyLightTerm(irradiance, bake.SunCosine, bake.HeightShare, upShare);
    const float floorLuminance = SkyLightCubeFloorLuminance(irradiance);
    if (ColorUtils::LinearRec709Luminance(bake.CubeUp) < floorLuminance)
        return target;
    const float floorShare = std::min(ColorUtils::LinearRec709Luminance(held) / floorLuminance, 1.0f);
    return ColorLinear(ShapedChannel(read.r, target.r, held.r, floorShare),
                       ShapedChannel(read.g, target.g, held.g, floorShare),
                       ShapedChannel(read.b, target.b, held.b, floorShare));
}

// Meters: sky_irradiance_table.comp's eyes sit this far over each row's height (GE_SKY_IRRADIANCE_TABLE_LIFT).
constexpr float kTableLiftMeters = 1.0f;

// One channel of GE_SkyLightLifted: the read plus the read times the point's term over the bake's term, less 1, times
// the floor's share of the bake term's luminance.
float LiftedChannel(float read, float target, float baked, float floorShare)
{
    return read +
           read * std::min((target - baked) / std::max(baked, kSkyLightTermMin) * floorShare, kSkyLightShapeMax - 1.0f);
}

// sky_light.glsl's sky light on a flat planet at sun cosine `mu`, `heightMeters` over the sea level and up share
// `upShare`: the cubes, baked `bakeMeters` over the sea level, lifted by the table from the bake's height
// to the point's.
ColorLinear LiftedSkyLight(const SkyIrradianceTable& irradiance, const ColorLinear& read, float mu, float heightMeters,
                           float bakeMeters, float thickness, float upShare)
{
    const ColorLinear target = SkyLightTerm(irradiance, mu, (heightMeters - kTableLiftMeters) / thickness, upShare);
    const ColorLinear baked = SkyLightTerm(irradiance, mu, (bakeMeters - kTableLiftMeters) / thickness, upShare);
    const float floorShare =
        std::min(ColorUtils::LinearRec709Luminance(baked) / SkyLightCubeFloorLuminance(irradiance), 1.0f);
    return ColorLinear(LiftedChannel(read.r, target.r, baked.r, floorShare),
                       LiftedChannel(read.g, target.g, baked.g, floorShare),
                       LiftedChannel(read.b, target.b, baked.b, floorShare));
}

// The height over the sea level, in meters, the flat planet's lighting bakes at for a camera over a
// ground `groundMeters` high: the surface eye's y.
float FlatBakeMeters(float groundMeters)
{
    const SkyPlanet flat;
    const float bakeAltitude = SkyLightingBakeAltitude(groundMeters, 0.0f);
    return ResolveSurfaceSkyViewLutEye(Mathematics::Vector3(-7300.0f, groundMeters + 135.0f, -600.0f), flat,
                                       bakeAltitude)
        .Position.y;
}
} // namespace

// With the bake eye over the day side, square to the sun or over the night side, a day-limb point
// (sun 5 degrees up) takes within 15 % of its own sun angle's sky light, and under a night bake its
// grazing reflection too; a night point (sun 30 degrees under) takes under 5 % of the day-limb light.
TEST_F(SkyAtmosphereLutReferenceTest, TheSkyLightOfAPointFollowsItsOwnSunAngleWhereverTheCubesWereBaked)
{
    // The cubes' units: a sun of radiance 10 under an exposure trim of -2 EV.
    const SkyIrradianceTable irradiance =
        SkyLightIrradianceTable(RunSkyIrradianceTable(), ColorLinear(2.5f, 2.5f, 2.5f));
    const Mathematics::Vector3 sunWS = Mathematics::Vector3(0.2f, 0.9f, 0.4f).NormalizeOr(Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    const SkyLightBake bakes[] = {
        BakeAt("over the day side", irradiance, sunWS, 30.0f),
        BakeAt("square to the sun", irradiance, sunWS, 90.0f),
        BakeAt("over the night side", irradiance, sunWS, 180.0f),
    };
    const float dayLimb = std::sin(static_cast<float>(5.0 * kPi / 180.0));
    const float nightPoint = -0.5f;
    const float expected = ColorUtils::LinearRec709Luminance(SampleSkyIrradianceTable(irradiance, dayLimb, 0.0f));
    ASSERT_GT(expected, 0.0f);
    for (const SkyLightBake& bake : bakes)
    {
        const float limb = ColorUtils::LinearRec709Luminance(ShadedSkyLight(irradiance, bake, bake.CubeUp, dayLimb, 0.0f, 1.0f));
        const float night =
            ColorUtils::LinearRec709Luminance(ShadedSkyLight(irradiance, bake, bake.CubeUp, nightPoint, 0.0f, 1.0f));
        EXPECT_NEAR(limb / expected, 1.0f, 0.15f)
            << "bake " << bake.Name << ": the day-limb point reads " << limb << ", its own sun angle gives " << expected;
        EXPECT_LT(night, 0.05f * limb) << "bake " << bake.Name << ": the night point reads " << night
                                       << ", the day-limb point " << limb;
    }
    const SkyLightBake& nightBake = bakes[2];
    const float nightBakeGrazing =
        ColorUtils::LinearRec709Luminance(ShadedSkyLight(irradiance, nightBake, nightBake.CubeGrazing, dayLimb, 0.0f, 1.0f));
    EXPECT_NEAR(nightBakeGrazing / expected, 1.0f, 0.15f)
        << "bake over the night side: the cubes' sky is dark, so the grazing reflection is the flat term; it reads "
        << nightBakeGrazing << ", the flat term " << expected;
}

// Each height row of the table is the sky-view LUT's upper hemisphere at that row's height, integrated
// against the cosine: at rows 1, 3 and 5 (2, 18 and 51 km) and three sun heights (near 5, 30 and 70
// degrees) each channel is within 10 % of the LUT's integral for a camera at the row's eye.
TEST_F(SkyAtmosphereLutReferenceTest, EachHeightRowOfTheSkyIrradianceTableIsTheSkyViewIntegratedAtItsHeight)
{
    const SkyIrradianceTable table = RunSkyIrradianceTable();
    const double thickness = m_Atmo.TopRadius - m_Atmo.PlanetRadius;
    for (const uint32_t row : {1u, 3u, 5u})
    {
        const double share = static_cast<double>(row) / (kSkyIrradianceTableHeights - 1u);
        const double eyeHeight = 1.0 + thickness * share * share;
        for (const uint32_t entry : {17u, 24u, 29u})
        {
            const double mu = SkyIrradianceTableSunCosine(entry);
            const double sunDir[3] = {std::sqrt(1.0 - mu * mu), mu, 0.0};
            const Rgb expected = IntegrateSkyViewIrradiance(RunSkyView(sunDir, true, eyeHeight));
            const ColorLinear& cell = table[row * kSkyIrradianceTableEntries + entry];
            const Rgb actual{cell.r, cell.g, cell.b};
            EXPECT_LT(WorstRatioError(actual, expected), 0.10)
                << "row " << row << " (" << eyeHeight << " m), sun cosine " << mu << ": the table reads "
                << Describe(actual) << ", the LUT's integral is " << Describe(expected);
        }
    }
}

// The table's ground row is the table a ground-only bake writes, bit for bit: sea-level ground keeps
// its light. At height 0 the shaded light is the ground row's for every direction.
TEST_F(SkyAtmosphereLutReferenceTest, TheGroundRowIsTheGroundOnlyTableAndHoldsTheLightAtHeightZero)
{
    const SkyIrradianceTable groundOnly = RunSkyIrradianceTable(1u);
    const SkyIrradianceTable table = RunSkyIrradianceTable();
    for (uint32_t i = 0; i < kSkyIrradianceTableEntries; ++i)
        EXPECT_EQ(table[i], groundOnly[i]) << "entry " << i;
    const SkyIrradianceTable irradiance = SkyLightIrradianceTable(table, ColorLinear(2.5f, 2.5f, 2.5f));
    const SkyLightBake bake = BakeAt("over the day side", irradiance, Mathematics::Vector3(0.0f, 1.0f, 0.0f), 30.0f);
    for (const float mu : {-0.1f, 0.26f, 0.5f, 1.0f})
    {
        const ColorLinear up = ShadedSkyLight(irradiance, bake, bake.CubeGrazing, mu, 0.0f, 1.0f);
        for (const float upShare : {0.0f, 0.5f})
            EXPECT_EQ(ShadedSkyLight(irradiance, bake, bake.CubeGrazing, mu, 0.0f, upShare), up)
                << "sun cosine " << mu << ", up share " << upShare;
    }
}

// At the bake eye a sphere's planet light is the plain light for every normal while the bake eye's term's luminance
// is over the night floor, also where the cubes and the table disagree (up to 14 % at a 1 degree sun). Under the
// floor one factor scales the three channels; with the cubes' own luminance under it, the light is the table's term.
TEST_F(SkyAtmosphereLutReferenceTest, AtTheBakeEyeThePlanetLightIsThePlainLightUnlessTheCubesAreNight)
{
    const SkyIrradianceTable irradiance =
        SkyLightIrradianceTable(RunSkyIrradianceTable(), ColorLinear(2.5f, 2.5f, 2.5f));
    const float thickness = static_cast<float>(m_Atmo.TopRadius - m_Atmo.PlanetRadius);
    const float floorLuminance = SkyLightCubeFloorLuminance(irradiance);
    // The cubes' read over the table's term, per channel: the disagreement at P-600's equator and its reverse.
    const ColorLinear disagreements[] = {ColorLinear(1.0f / 0.856f, 1.0f / 0.919f, 1.0f / 0.989f),
                                         ColorLinear(0.8f, 1.1f, 1.3f)};
    const float degree = static_cast<float>(kPi / 180.0);
    bool reachedTheFloor = false;
    for (const float mu : {std::sin(-6.0f * degree), std::sin(-5.76f * degree), std::sin(-5.74f * degree),
                           std::sin(-5.7f * degree), std::sin(-5.5f * degree), std::sin(-4.0f * degree),
                           std::sin(-2.0f * degree), std::sin(1.0f * degree), std::sin(5.0f * degree), 0.5f, 1.0f})
        for (const float bakeMeters : {0.0f, 1088.0f, 20000.0f})
            for (const ColorLinear& disagreement : disagreements)
            {
                SkyLightBake bake{"the bake eye", ColorLinear{}, ColorLinear{}, mu,
                                  (bakeMeters - kTableLiftMeters) / thickness};
                const ColorLinear held = SkyLightTerm(irradiance, mu, bake.HeightShare, 1.0f);
                bake.CubeUp = ColorLinear(held.r * disagreement.r, held.g * disagreement.g, held.b * disagreement.b);
                if (bakeMeters == 1088.0f && &disagreement == &disagreements[0])
                {
                    std::ostringstream key;
                    key << "BakeTermAtSunCosine" << mu;
                    std::ostringstream value;
                    value << held.r << ", " << held.g << ", " << held.b << " (luminance "
                          << ColorUtils::LinearRec709Luminance(held) << ", floor " << floorLuminance << ")";
                    RecordProperty(key.str(), value.str());
                }
                const bool nightSky = ColorUtils::LinearRec709Luminance(bake.CubeUp) < floorLuminance;
                for (int step = 0; step <= 10; ++step)
                {
                    const float upShare = static_cast<float>(step) / 10.0f;
                    // The cubes' read for a normal with this up share: the table's term there, off by the
                    // disagreement, in a shape that grows toward the zenith.
                    const ColorLinear term = SkyLightTerm(irradiance, mu, bake.HeightShare, upShare);
                    const float shape = 0.5f + upShare;
                    const ColorLinear plain(term.r * disagreement.r * shape, term.g * disagreement.g * shape,
                                            term.b * disagreement.b * shape);
                    const ColorLinear planet = ShadedSkyLight(irradiance, bake, plain, mu, bake.HeightShare, upShare);
                    const float floorShare = std::min(ColorUtils::LinearRec709Luminance(term) / floorLuminance, 1.0f);
                    reachedTheFloor = reachedTheFloor || (!nightSky && floorShare < 1.0f);
                    const ColorLinear expected = nightSky ? term : Scaled(plain, floorShare);
                    for (float ColorLinear::*channel : {&ColorLinear::r, &ColorLinear::g, &ColorLinear::b})
                        EXPECT_NEAR(planet.*channel, expected.*channel, 1.0e-6f * expected.*channel)
                            << "sun cosine " << mu << ", bake " << bakeMeters << " m, up share " << upShare
                            << (nightSky ? ", night sky" : "");
                }
            }
    EXPECT_TRUE(reachedTheFloor) << "no case has the bake eye's term under the floor with cubes that are not night";
}

// A flat planet's lift is the cubes times the point's term over the bake term in every channel while the bake term's
// luminance is over the night floor, also where one channel of it is under the floor (the sun 5.5 degrees down).
TEST_F(SkyAtmosphereLutReferenceTest, AFlatPlanetsLiftKeepsEachChannelsRatioOverTheFloor)
{
    const SkyIrradianceTable irradiance =
        SkyLightIrradianceTable(RunSkyIrradianceTable(), ColorLinear(2.5f, 2.5f, 2.5f));
    const float thickness = static_cast<float>(m_Atmo.TopRadius - m_Atmo.PlanetRadius);
    const float floorLuminance = SkyLightCubeFloorLuminance(irradiance);
    const float degree = static_cast<float>(kPi / 180.0);
    const ColorLinear read(0.004f, 0.006f, 0.009f);
    bool reachedAChannelUnderTheFloor = false;
    for (const float mu : {std::sin(-5.5f * degree), std::sin(-4.0f * degree), std::sin(1.0f * degree)})
        for (const float bakeMeters : {0.0f, 1088.0f})
            for (const float pointMeters : {bakeMeters + 50.0f, bakeMeters + 400.0f})
                for (int step = 0; step <= 10; ++step)
                {
                    const float upShare = static_cast<float>(step) / 10.0f;
                    const ColorLinear target =
                        SkyLightTerm(irradiance, mu, (pointMeters - kTableLiftMeters) / thickness, upShare);
                    const ColorLinear baked =
                        SkyLightTerm(irradiance, mu, (bakeMeters - kTableLiftMeters) / thickness, upShare);
                    if (ColorUtils::LinearRec709Luminance(baked) < floorLuminance)
                        continue;
                    reachedAChannelUnderTheFloor = reachedAChannelUnderTheFloor ||
                                                   std::min({baked.r, baked.g, baked.b}) < floorLuminance;
                    const ColorLinear lifted =
                        LiftedSkyLight(irradiance, read, mu, pointMeters, bakeMeters, thickness, upShare);
                    const ColorLinear expected(read.r * std::min(target.r / baked.r, kSkyLightShapeMax),
                                               read.g * std::min(target.g / baked.g, kSkyLightShapeMax),
                                               read.b * std::min(target.b / baked.b, kSkyLightShapeMax));
                    for (float ColorLinear::*channel : {&ColorLinear::r, &ColorLinear::g, &ColorLinear::b})
                        EXPECT_NEAR(lifted.*channel, expected.*channel, 1.0e-5f * expected.*channel)
                            << "sun cosine " << mu << ", bake " << bakeMeters << " m, point " << pointMeters
                            << " m, up share " << upShare;
                }
    EXPECT_TRUE(reachedAChannelUnderTheFloor) << "no case has a channel of the bake term under the floor";
}

// At twilight (the table's sun entries 13 to 16, the sun 0.4 to 3.1 degrees up) each channel of the ground row
// and of row 1 is within 10 % of the LUT's integral. Records each error, and the error of the ratio of two
// adjacent entries: the planet light away from the bake eye is the cubes times such a ratio.
TEST_F(SkyAtmosphereLutReferenceTest, AtTwilightTheTableIsTheSkyViewIntegrated)
{
    const SkyIrradianceTable table = RunSkyIrradianceTable();
    const double thickness = m_Atmo.TopRadius - m_Atmo.PlanetRadius;
    for (const uint32_t row : {0u, 1u})
    {
        const double share = static_cast<double>(row) / (kSkyIrradianceTableHeights - 1u);
        const double eyeHeight = 1.0 + thickness * share * share;
        std::optional<Rgb> previousError;
        for (uint32_t entry = 13u; entry <= 16u; ++entry)
        {
            const double mu = SkyIrradianceTableSunCosine(entry);
            const double sunDir[3] = {std::sqrt(1.0 - mu * mu), mu, 0.0};
            const Rgb expected = IntegrateSkyViewIrradiance(RunSkyView(sunDir, true, eyeHeight));
            const ColorLinear& cell = table[row * kSkyIrradianceTableEntries + entry];
            const Rgb actual{cell.r, cell.g, cell.b};
            const Rgb error{actual[0] / expected[0] - 1.0, actual[1] / expected[1] - 1.0, actual[2] / expected[2] - 1.0};
            EXPECT_LT(WorstRatioError(actual, expected), 0.10)
                << "row " << row << ", entry " << entry << " (sun cosine " << mu << "): the table reads "
                << Describe(actual) << ", the LUT's integral is " << Describe(expected);
            std::ostringstream key;
            key << "Row" << row << "Entry" << entry << "Error";
            RecordProperty(key.str(), Describe(error));
            if (previousError)
            {
                const Rgb ratioError{(1.0 + error[0]) / (1.0 + (*previousError)[0]) - 1.0,
                                     (1.0 + error[1]) / (1.0 + (*previousError)[1]) - 1.0,
                                     (1.0 + error[2]) / (1.0 + (*previousError)[2]) - 1.0};
                std::ostringstream ratioKey;
                ratioKey << "Row" << row << "Entry" << entry - 1u << "To" << entry << "RatioError";
                RecordProperty(ratioKey.str(), Describe(ratioError));
            }
            previousError = error;
        }
    }
}

// A face at height takes the table at its own height on its up side and the ground row on its down
// side, monotonic between: at 10 km the up face has less sky light than the ground's, at 100 km (the
// atmosphere's top) almost none. Records the up face at 1, 3 and 8 km over the ground's.
TEST_F(SkyAtmosphereLutReferenceTest, AFaceAtHeightTakesItsHeightsSkyOnItsUpSideAndTheGroundsOnItsDownSide)
{
    const SkyIrradianceTable irradiance =
        SkyLightIrradianceTable(RunSkyIrradianceTable(), ColorLinear(2.5f, 2.5f, 2.5f));
    const SkyLightBake bake = BakeAt("over the day side", irradiance, Mathematics::Vector3(0.0f, 1.0f, 0.0f), 30.0f);
    // A cube that holds the table's light at the bake eye, so the faces read the table alone.
    const ColorLinear held = SampleSkyIrradianceTable(irradiance, bake.SunCosine, bake.HeightShare);
    const float thickness = static_cast<float>(m_Atmo.TopRadius - m_Atmo.PlanetRadius);
    const float mu = 0.5f;
    const float groundUp = ColorUtils::LinearRec709Luminance(SampleSkyIrradianceTable(irradiance, mu, 0.0f));
    ASSERT_GT(groundUp, 0.0f);
    for (const float heightMeters : {10.0e3f, 100.0e3f})
    {
        const float share = heightMeters / thickness;
        const float own = ColorUtils::LinearRec709Luminance(SampleSkyIrradianceTable(irradiance, mu, share));
        const float up = ColorUtils::LinearRec709Luminance(ShadedSkyLight(irradiance, bake, held, mu, share, 1.0f));
        const float down = ColorUtils::LinearRec709Luminance(ShadedSkyLight(irradiance, bake, held, mu, share, 0.0f));
        EXPECT_NEAR(up, own, 1.0e-4f * groundUp) << heightMeters << " m: the up face reads " << up << ", its row " << own;
        EXPECT_NEAR(down / groundUp, 1.0f, 1.0e-4f) << heightMeters << " m: the down face reads " << down;
        float previous = down;
        for (int step = 1; step <= 10; ++step)
        {
            const float upShare = static_cast<float>(step) / 10.0f;
            const float blended =
                ColorUtils::LinearRec709Luminance(ShadedSkyLight(irradiance, bake, held, mu, share, upShare));
            EXPECT_LE(blended, previous * (1.0f + 1.0e-5f)) << heightMeters << " m, up share " << upShare;
            previous = blended;
        }
        if (heightMeters < thickness)
            EXPECT_GT(own, 0.0f) << heightMeters << " m";
        EXPECT_LT(own, (heightMeters < thickness ? 0.9f : 1.0e-3f) * groundUp) << heightMeters << " m reads " << own;
    }
    const float lowMu = std::sin(static_cast<float>(15.0 * kPi / 180.0));
    for (const float sunMu : {1.0f, lowMu})
    {
        const float ground = ColorUtils::LinearRec709Luminance(SampleSkyIrradianceTable(irradiance, sunMu, 0.0f));
        for (const float heightMeters : {1.0e3f, 3.0e3f, 8.0e3f})
        {
            const float atHeight = ColorUtils::LinearRec709Luminance(
                SampleSkyIrradianceTable(irradiance, sunMu, heightMeters / thickness));
            std::ostringstream key;
            key << "UpFaceOverGround_mu" << std::fixed << std::setprecision(3) << sunMu << "_"
                << std::setprecision(0) << heightMeters << "m";
            std::ostringstream value;
            value << std::setprecision(4) << atHeight / ground;
            RecordProperty(key.str(), value.str());
        }
    }
}

// A flat planet's column (SkyIrradianceColumnAt) holds each height row at the frame's sun cosine as the
// sky light read the row per pixel (SampleSkyIrradianceTable at the row's own height), at entries, between
// entries and past both ends of the table.
TEST_F(SkyAtmosphereLutReferenceTest, AFlatPlanetsColumnIsTheTablesRowsAtTheSunCosine)
{
    const SkyIrradianceTable irradiance =
        SkyLightIrradianceTable(RunSkyIrradianceTable(), ColorLinear(2.5f, 2.5f, 2.5f));
    for (const float mu : {-0.5f, -0.1f, 0.01f, SkyIrradianceTableSunCosine(17u), 0.26f, 0.5f, 1.0f})
    {
        const SkyIrradianceColumn column = SkyIrradianceColumnAt(irradiance, mu);
        for (uint32_t row = 0; row < kSkyIrradianceTableHeights; ++row)
        {
            const float rowShare = static_cast<float>(row) / static_cast<float>(kSkyIrradianceTableHeights - 1u);
            const ColorLinear expected = SampleSkyIrradianceTable(irradiance, mu, rowShare * rowShare);
            for (float ColorLinear::*channel : {&ColorLinear::r, &ColorLinear::g, &ColorLinear::b})
                EXPECT_NEAR(column[row].*channel, expected.*channel, 1.0e-6f * std::abs(expected.*channel))
                    << "sun cosine " << mu << ", row " << row;
        }
    }
}

// A flat planet's ground at or under the table's lift keeps the cubes' read bit for bit, at every sun
// angle and for every direction.
TEST_F(SkyAtmosphereLutReferenceTest, AFlatPlanetsGroundAtSeaLevelKeepsTheCubesBitForBit)
{
    const SkyIrradianceTable irradiance =
        SkyLightIrradianceTable(RunSkyIrradianceTable(), ColorLinear(2.5f, 2.5f, 2.5f));
    const SkyLightBake bake = BakeAt("over the day side", irradiance, Mathematics::Vector3(0.0f, 1.0f, 0.0f), 30.0f);
    const float thickness = static_cast<float>(m_Atmo.TopRadius - m_Atmo.PlanetRadius);
    for (const float mu : {-0.1f, 0.26f, 0.5f, 1.0f})
        for (const float heightMeters : {-3.0f, 0.0f, 0.5f, kTableLiftMeters})
            for (const float upShare : {0.0f, 0.5f, 1.0f})
                for (const ColorLinear& read : {bake.CubeUp, bake.CubeGrazing})
                    EXPECT_EQ(LiftedSkyLight(irradiance, read, mu, heightMeters, 0.0f, thickness, upShare), read)
                        << "sun cosine " << mu << ", " << heightMeters << " m, up share " << upShare;
}

// A flat planet's ground at 1.9 km: its up face, under cubes baked at the sea level, reads the table at
// 1.9 km (between rows 0 and 1), within 10 % of the sky view integrated at 1.9 km. Records the sea-level
// sky over that height's: the light the ground takes without the height read.
TEST_F(SkyAtmosphereLutReferenceTest, AFlatPlanetsGroundAt1900MetersTakesTheSkyLightOfThatHeight)
{
    const SkyIrradianceTable table = RunSkyIrradianceTable();
    const float thickness = static_cast<float>(m_Atmo.TopRadius - m_Atmo.PlanetRadius);
    constexpr float kGroundMeters = 1900.0f;
    for (const uint32_t entry : {17u, 24u, 29u})
    {
        const float mu = SkyIrradianceTableSunCosine(entry);
        const ColorLinear seaLevel = SampleSkyIrradianceTable(table, mu, 0.0f);
        const ColorLinear own = SampleSkyIrradianceTable(table, mu, (kGroundMeters - kTableLiftMeters) / thickness);
        const ColorLinear up = LiftedSkyLight(table, seaLevel, mu, kGroundMeters, 0.0f, thickness, 1.0f);
        EXPECT_LT(WorstRatioError(Rgb{up.r, up.g, up.b}, Rgb{own.r, own.g, own.b}), 1.0e-5)
            << "sun cosine " << mu << ": the up face reads " << Describe(Rgb{up.r, up.g, up.b}) << ", the table at "
            << kGroundMeters << " m " << Describe(Rgb{own.r, own.g, own.b});
        const double sunDir[3] = {std::sqrt(1.0 - static_cast<double>(mu) * mu), mu, 0.0};
        const Rgb expected = IntegrateSkyViewIrradiance(RunSkyView(sunDir, true, kGroundMeters));
        EXPECT_LT(WorstRatioError(Rgb{own.r, own.g, own.b}, expected), 0.10)
            << "sun cosine " << mu << ": the table at " << kGroundMeters << " m reads "
            << Describe(Rgb{own.r, own.g, own.b}) << ", the LUT's integral is " << Describe(expected);
        std::ostringstream key;
        key << "FlatGround1900mSeaLevelOverOwn_mu" << std::fixed << std::setprecision(3) << mu;
        std::ostringstream value;
        value << std::setprecision(4)
              << ColorUtils::LinearRec709Luminance(seaLevel) / ColorUtils::LinearRec709Luminance(own);
        RecordProperty(key.str(), value.str());
    }
}

// Over the Showcase lake (1,838 m) the lighting bakes at the lake's bake height. A point at that height
// reads the cubes bit for bit, at every sun angle and for every direction.
TEST_F(SkyAtmosphereLutReferenceTest, APointAtTheBakesHeightReadsTheCubesBitForBit)
{
    const SkyIrradianceTable irradiance =
        SkyLightIrradianceTable(RunSkyIrradianceTable(), ColorLinear(2.5f, 2.5f, 2.5f));
    const SkyLightBake bake = BakeAt("over the day side", irradiance, Mathematics::Vector3(0.0f, 1.0f, 0.0f), 30.0f);
    const float thickness = static_cast<float>(m_Atmo.TopRadius - m_Atmo.PlanetRadius);
    constexpr float kLakeMeters = 1838.0f;
    const float bakeMeters = FlatBakeMeters(kLakeMeters);
    const float pointMeters = SkyLightingBakeAltitude(kLakeMeters, 0.0f);
    ASSERT_GT(pointMeters, 0.0f) << "the lake bakes at the sea level; the check is void";
    for (const float mu : {-0.1f, 0.26f, 0.5f, 1.0f})
        for (const float upShare : {0.0f, 0.5f, 1.0f})
            for (const ColorLinear& read : {bake.CubeUp, bake.CubeGrazing})
                EXPECT_EQ(LiftedSkyLight(irradiance, read, mu, pointMeters, bakeMeters, thickness, upShare), read)
                    << "sun cosine " << mu << ", up share " << upShare << ": the bake stands at " << bakeMeters
                    << " m, the point at " << pointMeters << " m";
}

namespace
{
Rgb ToRgb(const ColorLinear& c)
{
    return Rgb{c.r, c.g, c.b};
}

ColorLinear ToColor(const Rgb& c)
{
    return ColorLinear(static_cast<float>(c[0]), static_cast<float>(c[1]), static_cast<float>(c[2]));
}
} // namespace

namespace
{
// The sky-view texels a mirror `mirrorMeters` high reflects: toward the sun's glow (5 degrees from the
// sun) and toward the horizon opposite the sun.
std::array<size_t, 2> MirrorTexels(const Atmosphere& atmo, const double sun[3], double mirrorMeters)
{
    size_t glow = 0u;
    double glowMiss = 1.0e9;
    const uint32_t horizonRow = SkyViewRowAtElevation(2.0);
    size_t antiSun = static_cast<size_t>(horizonRow) * kSkyViewSize;
    double antiSunCosine = 2.0;
    for (uint32_t y = 0u; y < kSkyViewSize; ++y)
        for (uint32_t x = 0u; x < kSkyViewSize; ++x)
        {
            double dir[3];
            SkyViewTexelDirection(atmo, x, y, dir, mirrorMeters);
            const double cosine = dir[0] * sun[0] + dir[1] * sun[1] + dir[2] * sun[2];
            const size_t index = static_cast<size_t>(y) * kSkyViewSize + x;
            const double miss = std::fabs(std::acos(std::clamp(cosine, -1.0, 1.0)) * 180.0 / kPi - 5.0);
            if (dir[1] > 0.02 && miss < glowMiss)
            {
                glowMiss = miss;
                glow = index;
            }
            if (y == horizonRow && cosine < antiSunCosine)
            {
                antiSunCosine = cosine;
                antiSun = index;
            }
        }
    return {glow, antiSun};
}

// The share of the up hemisphere in the sky light toward sky-view texel `index` seen from `mirrorMeters`.
float MirrorUpShare(const Atmosphere& atmo, size_t index, double mirrorMeters)
{
    double dir[3];
    SkyViewTexelDirection(atmo, static_cast<uint32_t>(index % kSkyViewSize), static_cast<uint32_t>(index / kSkyViewSize),
                          dir, mirrorMeters);
    return static_cast<float>(0.5 + 0.5 * dir[1]);
}
} // namespace

// At the worst gap from the bake (half a step plus the margin), the cubes lifted to a mirror read within
// 3 % of the mirror's own sky toward the sun's glow and the anti-sun horizon: sea level and 1,838 m, sun
// cosine 0.08 and 0.41. Records the error per meter of gap.
TEST_F(SkyAtmosphereLutReferenceTest, AMirrorAtTheWorstGapFromTheBakeReflectsItsOwnSky)
{
    const SkyIrradianceTable table = RunSkyIrradianceTable();
    const float thickness = static_cast<float>(m_Atmo.TopRadius - m_Atmo.PlanetRadius);
    constexpr float kLakeMeters = 1838.0f;
    const float gap = 0.5f * kSkyLightingBakeStepMeters + kSkyLightingBakeMarginMeters;
    RecordProperty("MirrorWorstGapMeters", std::to_string(gap));
    for (const double mu : {0.08, 0.41})
    {
        double sun[3];
        SunDirection(std::asin(mu) * 180.0 / kPi, sun);
        const float sunCosine = static_cast<float>(mu);
        for (const float groundMeters : {0.0f, kLakeMeters})
        {
            const float bakeMeters = FlatBakeMeters(groundMeters);
            const std::vector<Rgb> baked = RunSkyView(sun, true, std::max<double>(bakeMeters, kCameraHeight));
            for (const float side : {1.0f, -1.0f})
            {
                const float mirrorMeters = bakeMeters + side * gap;
                if (mirrorMeters < 0.0f)
                    continue;
                const std::vector<Rgb> own = RunSkyView(sun, true, std::max<double>(mirrorMeters, kCameraHeight));
                const std::array<size_t, 2> texels = MirrorTexels(m_Atmo, sun, mirrorMeters);
                for (size_t t = 0u; t < texels.size(); ++t)
                {
                    const size_t index = texels[t];
                    const float upShare = MirrorUpShare(m_Atmo, index, mirrorMeters);
                    const Rgb atBake = ToRgb(LiftedSkyLight(table, ToColor(baked[index]), sunCosine, mirrorMeters,
                                                            bakeMeters, thickness, upShare));
                    const double error = WorstRatioError(atBake, own[index]);
                    const char* name = t == 0u ? "glow" : "antisun";
                    EXPECT_LT(error, 0.03) << name << ", sun cosine " << mu << ": baked at " << bakeMeters
                                           << " m, the mirror at " << mirrorMeters << " m reads " << Describe(atBake)
                                           << ", the sky at the mirror " << Describe(own[index]);
                    std::ostringstream key;
                    key << "MirrorErrorPerMeter_ground" << static_cast<int>(groundMeters) << "_"
                        << (side > 0.0f ? "above" : "below") << "_" << name << "_mu" << std::fixed
                        << std::setprecision(2) << mu;
                    std::ostringstream value;
                    value << std::setprecision(4) << error / gap;
                    RecordProperty(key.str(), value.str());
                }
            }
        }

        const std::vector<Rgb> seaLevel = RunSkyView(sun, true, kCameraHeight);
        const std::vector<Rgb> lake = RunSkyView(sun, true, kLakeMeters);
        const std::array<size_t, 2> texels = MirrorTexels(m_Atmo, sun, kLakeMeters);
        for (size_t t = 0u; t < texels.size(); ++t)
        {
            const size_t index = texels[t];
            const float upShare = MirrorUpShare(m_Atmo, index, kLakeMeters);
            const Rgb atSeaLevel = ToRgb(
                LiftedSkyLight(table, ToColor(seaLevel[index]), sunCosine, kLakeMeters, 0.0f, thickness, upShare));
            std::ostringstream key;
            key << "LakeMirrorSeaLevelBakeMiss_" << (t == 0u ? "glow" : "antisun") << "_mu" << std::fixed
                << std::setprecision(2) << mu;
            std::ostringstream value;
            value << std::setprecision(4) << WorstRatioError(atSeaLevel, lake[index]);
            RecordProperty(key.str(), value.str());
        }
    }
}

namespace
{
using SkyLightFrame = std::array<Mathematics::Vector3, 3>;

// `v` turned by the shortest arc from the unit `from` to the unit `to` (sky_light.glsl GE_SkyLightTurn).
Mathematics::Vector3 TurnByShortestArc(const Mathematics::Vector3& v, const Mathematics::Vector3& from,
                                       const Mathematics::Vector3& to)
{
    const Mathematics::Vector3 axis = Mathematics::Vector3::Cross(from, to);
    const float cosine = Mathematics::Vector3::Dot(from, to);
    return v * cosine + Mathematics::Vector3::Cross(axis, v) +
           axis * (Mathematics::Vector3::Dot(axis, v) / std::max(1.0f + cosine, 1.0e-6f));
}

// The frame a point reads the sky in: the eye's east, up and north, turned by the shortest arc from the
// eye's up to the point's (GE_SkyLightToCube turns the direction, and the cubes hold the eye's sky on that frame).
SkyLightFrame PointFrame(const Mathematics::Vector3& eyeUp, const Mathematics::Vector3& up)
{
    const GameEngine::Tests::SkyEyeFrame eye = GameEngine::Tests::ResolveSkyEyeFrame(eyeUp);
    return {TurnByShortestArc(eye.East, eyeUp, up), up, TurnByShortestArc(eye.North, eyeUp, up)};
}

// The rotation angle, in radians, between two frames.
float FrameTurn(const SkyLightFrame& a, const SkyLightFrame& b)
{
    float trace = 0.0f;
    for (int i = 0; i < 3; ++i)
        trace += Mathematics::Vector3::Dot(a[i], b[i]);
    return std::acos(std::clamp((trace - 1.0f) * 0.5f, -1.0f, 1.0f));
}
} // namespace

// The frame a point reads the cubes in turns smoothly over every point within 80 degrees of the bake
// eye, for eyes at the +Y top, beside the +Z pole and between: between points 0.25 degrees apart it
// never turns by more than twice that step.
TEST(SkyLightPointFrame, TurnsSmoothlyOverEveryPointAroundTheBakeEye)
{
    const Mathematics::Vector3 eyes[] = {
        Mathematics::Vector3(0.0f, 1.0f, 0.0f),
        Mathematics::Vector3(0.0f, 0.17f, 0.985f).NormalizeOr(Mathematics::Vector3(0.0f, 0.0f, 1.0f)),
        Mathematics::Vector3(0.3f, 0.8f, 0.5f).NormalizeOr(Mathematics::Vector3(0.0f, 1.0f, 0.0f)),
    };
    const float step = static_cast<float>(0.25 * kPi / 180.0);
    for (const Mathematics::Vector3& eyeUp : eyes)
    {
        const Mathematics::Vector3 side = Mathematics::Vector3::Cross(eyeUp, Mathematics::Vector3(0.6f, 0.0f, 0.8f))
                                              .NormalizeOr(Mathematics::Vector3(1.0f, 0.0f, 0.0f));
        const Mathematics::Vector3 other = Mathematics::Vector3::Cross(side, eyeUp);
        constexpr int kAzimuths = 1440; // 0.25 degrees: no ring step is longer than `step`
        std::vector<SkyLightFrame> ring(kAzimuths, PointFrame(eyeUp, eyeUp));
        float worst = 0.0f;
        for (int i = 1; i <= 320; ++i)
        {
            const float angle = step * static_cast<float>(i);
            for (int k = 0; k < kAzimuths; ++k)
            {
                const float azimuth = static_cast<float>(2.0 * kPi * k / kAzimuths);
                const Mathematics::Vector3 toward = side * std::cos(azimuth) + other * std::sin(azimuth);
                const Mathematics::Vector3 up = (eyeUp * std::cos(angle) + toward * std::sin(angle)).NormalizeOr(eyeUp);
                const SkyLightFrame frame = PointFrame(eyeUp, up);
                worst = std::max(worst, FrameTurn(ring[k], frame));
                if (k > 0)
                    worst = std::max(worst, FrameTurn(ring[k - 1], frame));
                ring[k] = frame;
            }
        }
        EXPECT_LE(worst, 2.0f * step) << "eye up (" << eyeUp.x << ", " << eyeUp.y << ", " << eyeUp.z
                                      << "): the frame turns " << worst * 180.0f / static_cast<float>(kPi)
                                      << " degrees in one step";
    }
}

// At a low sun the table is redder than at noon, since the low sun's light crosses more air.
TEST_F(SkyAtmosphereLutReferenceTest, TheSkyIrradianceTableIsRedderAtALowSun)
{
    const SkyIrradianceTable table = RunSkyIrradianceTable();
    const ColorLinear noon = table[kSkyIrradianceTableEntries - 1u];
    const ColorLinear low = SampleSkyIrradianceTable(table, std::sin(static_cast<float>(2.0 * kPi / 180.0)), 0.0f);
    ASSERT_GT(low.b, 0.0f);
    ASSERT_GT(noon.b, 0.0f);
    EXPECT_GT(low.r / low.b, noon.r / noon.b) << "the sky at a sun 2 degrees up reads " << low.r << ", " << low.g
                                               << ", " << low.b;
}

// From 400 km orbit, vacuum rays return 1, atmospheric limb chords match the chord integral,
// planet-occluded rays return 0, and transmittance is continuous across r = TopRadius.
TEST_F(SkyAtmosphereLutReferenceTest, SpaceTransmittanceMatchesVacuumLimbAndPlanetShadow)
{
    const double rOrbit = m_Atmo.PlanetRadius + 400000.0;
    const std::vector<std::array<double, 2>> queries = {
        {rOrbit, 0.5},
        {rOrbit, -0.15},
        {rOrbit, -0.3347},
        {rOrbit, -0.310},
        {rOrbit, -0.50},
        {m_Atmo.TopRadius - 1.0, -0.16},
        {m_Atmo.TopRadius + 1.0, -0.16},
        {m_Atmo.TopRadius - 1.0, 0.5},
        {m_Atmo.TopRadius + 1.0, 0.5},
    };
    const std::vector<Rgb> got = LookUpTransmittance(queries);
    ASSERT_EQ(got.size(), queries.size());

    for (const size_t vacuumIdx : {size_t{0u}, size_t{1u}, size_t{7u}, size_t{8u}})
        for (int c = 0; c < 3; ++c)
            EXPECT_NEAR(got[vacuumIdx][c], 1.0, 1e-3)
                << "vacuum query " << vacuumIdx << " (r=" << queries[vacuumIdx][0] << ", mu=" << queries[vacuumIdx][1]
                << "): LUT " << Describe(got[vacuumIdx]);

    for (const size_t limbIdx : {size_t{2u}, size_t{3u}})
    {
        const Rgb expected = TransmittanceToTop(m_Atmo, queries[limbIdx][0], queries[limbIdx][1]);
        ExpectOpticalDepthMatches(got[limbIdx], expected, queries[limbIdx][0], queries[limbIdx][1]);
    }

    for (int c = 0; c < 3; ++c)
        EXPECT_EQ(got[4][c], 0.0) << "planet-shadowed space ray must return 0: " << Describe(got[4]);

    for (int c = 0; c < 3; ++c)
        EXPECT_NEAR(got[6][c], got[5][c], 2e-3)
            << "discontinuity across r = TopRadius +- 1 m at mu = -0.16: below " << Describe(got[5]) << ", above "
            << Describe(got[6]);
}

// Downward planet-hitting rays from space (200 km) and upper atmosphere (80 km) cluster steps at
// the dense ground aerosol and match the 4096-step double integral within 3 %.
TEST_F(SkyAtmosphereLutReferenceTest, DownwardViewFromSpaceMatchesIntegralThroughGroundAerosol)
{
    m_AtmoGpu.belowHorizonMode = 2u;
    Upload(m_AtmoUbo, &m_AtmoGpu, sizeof(m_AtmoGpu));

    double sun[3];
    SunDirection(20.0, sun);
    const uint32_t nadirRow = 0u;
    const uint32_t pitch45Row = SkyViewRowAtSignedElevation(-45.0);
    const uint32_t sunColumn = kSkyViewSize / 2u;

    for (const double altitude : {200000.0, 80000.0})
    {
        const std::vector<Rgb> lut = RunSkyView(sun, false, altitude);
        for (const uint32_t row : {nadirRow, pitch45Row})
        {
            double dir[3];
            SkyViewTexelDirection(m_Atmo, sunColumn, row, dir, altitude, false);
            ASSERT_GT(DistanceToGround(m_Atmo, m_Atmo.PlanetRadius + altitude, dir[1]), 0.0)
                << "altitude " << altitude << " row " << row << " must hit the planet";
            const Rgb expected = SkyRadiance(m_Atmo, dir, sun, 4096, false, altitude);
            const Rgb& actual = lut[static_cast<size_t>(row) * kSkyViewSize + sunColumn];
            EXPECT_LT(WorstRatioError(actual, expected), 0.03)
                << "altitude " << altitude << " m, row " << row << " (sinEl=" << dir[1] << "): LUT "
                << Describe(actual) << ", integral " << Describe(expected);
        }
        if (altitude > m_Atmo.TopRadius - m_Atmo.PlanetRadius)
        {
            // Above the shell, zenith rays hit the outer sphere behind the camera (tEnd <= tStart),
            // and horizontal rays miss it; both must write exact zero radiance.
            const uint32_t zenithRow = kSkyViewSize - 1u;
            const uint32_t horizontalRow = SkyViewRowAtSignedElevation(0.0);
            for (const uint32_t row : {zenithRow, horizontalRow})
            {
                const Rgb& vacuum = lut[static_cast<size_t>(row) * kSkyViewSize + sunColumn];
                for (int c = 0; c < 3; ++c)
                    EXPECT_EQ(vacuum[c], 0.0)
                        << "altitude " << altitude << " m, row " << row << " channel " << c << ": LUT "
                        << Describe(vacuum);
            }
        }
    }
}

// Orbital limb chords grazing dense perigee air (2-5 km) split steps at perigee and match the
// 4096-step double integral within 3 % across the twilight limb.
TEST_F(SkyAtmosphereLutReferenceTest, SpaceLimbChordMatchesIntegralAcrossPerigee)
{
    double sun[3];
    SunDirection(-17.5, sun);
    const uint32_t sunColumn = kSkyViewSize / 2u;

    // At 300 km in ContinueHorizon mode, row 71 folds to foldSin (perigee 4.1 km).
    constexpr double kOrbitAltitude = 300000.0;
    const std::vector<Rgb> lut300 = RunSkyView(sun, false, kOrbitAltitude);
    const double r300 = m_Atmo.PlanetRadius + kOrbitAltitude;
    const double foldSin300 = -std::sqrt(1.0 - (m_Atmo.PlanetRadius / r300) * (m_Atmo.PlanetRadius / r300)) + 0.002;
    const uint32_t limbRow300 = SkyViewRowAtSignedElevation(std::asin(foldSin300) * 180.0 / kPi - 0.5);
    double dir300[3];
    SkyViewTexelDirection(m_Atmo, sunColumn, limbRow300, dir300, kOrbitAltitude, true);
    const double perigee300 = r300 * std::sqrt(1.0 - dir300[1] * dir300[1]) - m_Atmo.PlanetRadius;
    ASSERT_GT(perigee300, 2000.0);
    ASSERT_LT(perigee300, 5000.0);
    const Rgb expected300 = SkyRadiance(m_Atmo, dir300, sun, 4096, false, kOrbitAltitude);
    const Rgb& actual300 = lut300[static_cast<size_t>(limbRow300) * kSkyViewSize + sunColumn];
    EXPECT_LT(WorstRatioError(actual300, expected300), 0.03)
        << "300 km limb (perigee " << perigee300 << " m): LUT " << Describe(actual300) << ", integral "
        << Describe(expected300);

    // At 290 km unfolded, row 72 grazes the air at a perigee of 2.1 km.
    m_AtmoGpu.belowHorizonMode = 2u;
    Upload(m_AtmoUbo, &m_AtmoGpu, sizeof(m_AtmoGpu));
    SunDirection(-17.0, sun);
    constexpr double kLowLimbAltitude = 290000.0;
    const std::vector<Rgb> lut290 = RunSkyView(sun, false, kLowLimbAltitude);
    const double r290 = m_Atmo.PlanetRadius + kLowLimbAltitude;
    constexpr uint32_t kLimbRow290 = 72u;
    double dir290[3];
    SkyViewTexelDirection(m_Atmo, sunColumn, kLimbRow290, dir290, kLowLimbAltitude, false);
    const double perigee290 = r290 * std::sqrt(1.0 - dir290[1] * dir290[1]) - m_Atmo.PlanetRadius;
    ASSERT_GT(perigee290, 2000.0);
    ASSERT_LT(perigee290, 3000.0);
    const Rgb expected290 = SkyRadiance(m_Atmo, dir290, sun, 4096, false, kLowLimbAltitude);
    const Rgb& actual290 = lut290[static_cast<size_t>(kLimbRow290) * kSkyViewSize + sunColumn];
    EXPECT_LT(WorstRatioError(actual290, expected290), 0.03)
        << "290 km limb (perigee " << perigee290 << " m): LUT " << Describe(actual290) << ", integral "
        << Describe(expected290);
}

// Inside the air at twilight, falling horizon rays gather their lit scattering near the eye across
// the shell; keep the folded horizon row within 3% of the 4096-step integral on channels whose sun
// transmittance at the eye exceeds the rgba16f smallest normal (6.1035e-5).
TEST_F(SkyAtmosphereLutReferenceTest, TwilightHorizonFromAltitudeMatchesIntegralNearEye)
{
    constexpr double kHalfSmallestNormal = 6.103515625e-5;
    const uint32_t foldedRow = SkyViewRowAtSignedElevation(-10.0);

    struct Probe
    {
        double Altitude;
        double SunElevationDegrees;
        std::vector<uint32_t> Columns;
    };
    const Probe probes[] = {
        {5000.0, -2.0, {0u, 64u}},
        {10000.0, -2.0, {0u, 64u}},
        {20000.0, -4.0, {0u, 64u}},
        {45000.0, -4.0, {0u}},
        {60000.0, -5.0, {0u}},
        {60000.0, -6.0, {0u}},
    };

    for (const Probe& probe : probes)
    {
        double sun[3];
        SunDirection(probe.SunElevationDegrees, sun);
        const Rgb sunTransAtEye = TransmittanceToTop(m_Atmo, m_Atmo.PlanetRadius + probe.Altitude, sun[1]);
        const std::vector<Rgb> lut = RunSkyView(sun, false, probe.Altitude);
        for (const uint32_t column : probe.Columns)
        {
            double dir[3];
            SkyViewTexelDirection(m_Atmo, column, foldedRow, dir, probe.Altitude, true);
            const Rgb expected = SkyRadiance(m_Atmo, dir, sun, 4096, false, probe.Altitude);
            const Rgb& actual = lut[static_cast<size_t>(foldedRow) * kSkyViewSize + column];
            int checkedChannels = 0;
            for (int c = 0; c < 3; ++c)
            {
                if (sunTransAtEye[c] < kHalfSmallestNormal)
                    continue;
                ++checkedChannels;
                const double relErr = std::fabs(actual[c] / expected[c] - 1.0);
                EXPECT_LT(relErr, 0.03)
                    << "altitude " << probe.Altitude << " m, sun " << probe.SunElevationDegrees
                    << " deg, col " << column << ", ch " << c << " (relErr=" << (relErr * 100.0)
                    << "%): LUT " << Describe(actual) << ", integral " << Describe(expected);
            }
            ASSERT_GT(checkedChannels, 0)
                << "altitude " << probe.Altitude << " m, sun " << probe.SunElevationDegrees
                << " deg, col " << column << ": no channel above fp16 transmittance normal floor";
        }
    }
}

// Each aerosol preset runs through the full GPU LUT chain (transmittance, multiscatter, sky-view)
// and matches the double-precision reference integral within 5% at both 10:00 (41.61 deg, default
// latitude 40 deg equinox) and 12:00 (50.0 deg). Moving from Pristine to Hazy increases zenith
// luminance (nits) and reduces the zenith blue-to-red ratio monotonically.
TEST_F(SkyAtmosphereLutReferenceTest, EachAerosolPresetMatchesTheDoublePrecisionReferenceAndOrdersZenithRadiance)
{
    constexpr double kReferenceWhiteNits = 203.0;
    constexpr double kShippedSunLux = 100000.0;
    constexpr double kSunElevationsDeg[2] = {41.6095, 50.0};
    constexpr const char* kHourLabels[2] = {"10h", "12h"};

    // CrispDay reproduces main's shipped Mie constants bit-for-bit at scale 1 (zero look regression).
    AtmosphereParametersGPU crispAtmo{};
    SkyRenderer::FillAtmosphere(crispAtmo, SkyPlanet{}, ResolveSkyAerosol(SkyAerosolPreset::CrispDay, 0.0f));
    EXPECT_EQ(crispAtmo.mieScaleHeight, 1200.0f);
    EXPECT_EQ(crispAtmo.betaMie[0], 3.20463e-5f);
    EXPECT_EQ(crispAtmo.betaMie[1], 4.5e-5f);
    EXPECT_EQ(crispAtmo.betaMie[2], 6.43085e-5f);
    EXPECT_EQ(crispAtmo.mieAbsorption[0], 3.56071e-6f);
    EXPECT_EQ(crispAtmo.mieAbsorption[1], 5.0e-6f);
    EXPECT_EQ(crispAtmo.mieAbsorption[2], 7.14539e-6f);

    // Pristine reproduces exact Hillaire 2020 table 1 Mie coefficients at scale 1 (bit-for-bit).
    AtmosphereParametersGPU pristineAtmo{};
    SkyRenderer::FillAtmosphere(pristineAtmo, SkyPlanet{}, ResolveSkyAerosol(SkyAerosolPreset::Pristine, 0.0f));
    for (int c = 0; c < 3; ++c)
    {
        EXPECT_EQ(pristineAtmo.betaMie[c], 3.996e-6f) << "channel " << c;
        EXPECT_EQ(pristineAtmo.mieAbsorption[c], 0.444e-6f) << "channel " << c;
    }

    const std::array<SkyAerosolPreset, 4> presets = {
        SkyAerosolPreset::Pristine,
        SkyAerosolPreset::CrispDay,
        SkyAerosolPreset::TypicalDay,
        SkyAerosolPreset::Hazy,
    };

    double prevNits[2] = {0.0, 0.0};
    double prevBlueToRed[2] = {1e9, 1e9};

    for (const SkyAerosolPreset preset : presets)
    {
        const std::string presetName(SkyAerosolPresetName(preset));
        const SkyAerosol aerosol = ResolveSkyAerosol(preset, 0.0f);
        SkyRenderer::FillAtmosphere(m_AtmoGpu, SkyPlanet{}, aerosol);
        m_Atmo = FromGpu(m_AtmoGpu);
        Upload(m_AtmoUbo, &m_AtmoGpu, sizeof(m_AtmoGpu));
        RunTransmittanceAndMultiscatter();

        // Under clear-day-anchored lux, the top-of-atmosphere solar source is held at CrispDay's lift
        // across all presets so adding haze dims the sun beam while keeping CrispDay unchanged.
        const float sunIntensity =
            static_cast<float>((kShippedSunLux / kReferenceWhiteNits) * SkySourceIlluminanceScale());

        for (int h = 0; h < 2; ++h)
        {
            double sun[3];
            SunDirection(kSunElevationsDeg[h], sun);
            const std::vector<Rgb> lut = RunSkyView(sun, true, kCameraHeight, sunIntensity);

            const uint32_t zenithCol = kSkyViewSize / 2u;
            const uint32_t zenithRow = kSkyViewSize - 1u;
            double dir[3];
            SkyViewTexelDirection(m_Atmo, zenithCol, zenithRow, dir);
            const Rgb refUnit = SkyRadiance(m_Atmo, dir, sun, 1024, true);
            const Rgb refScaled{refUnit[0] * sunIntensity, refUnit[1] * sunIntensity, refUnit[2] * sunIntensity};
            const Rgb& actual = lut[static_cast<size_t>(zenithRow) * kSkyViewSize + zenithCol];

            // 32x32 multiscatter LUT bilinear interpolation sits at ~4.1% on blue at Hazy (AOD 0.30, 12h).
            EXPECT_LT(WorstRatioError(actual, refScaled), 0.05)
                << presetName << " at " << kHourLabels[h] << ": LUT " << Describe(actual) << ", reference "
                << Describe(refScaled);

            const double nits = (0.2126 * actual[0] + 0.7152 * actual[1] + 0.0722 * actual[2]) * kReferenceWhiteNits;
            const double blueToRed = actual[2] / std::max(actual[0], 1e-30);
            RecordProperty(presetName + "_" + kHourLabels[h] + "_ZenithNits", std::to_string(nits));
            RecordProperty(presetName + "_" + kHourLabels[h] + "_ZenithBlueToRed", std::to_string(blueToRed));

            if (preset != SkyAerosolPreset::Pristine)
            {
                EXPECT_GT(nits, prevNits[h])
                    << presetName << " at " << kHourLabels[h] << " should brighten zenith over previous preset";
                EXPECT_LT(blueToRed, prevBlueToRed[h])
                    << presetName << " at " << kHourLabels[h] << " should lower zenith B:R over previous preset";
            }
            prevNits[h] = nits;
            prevBlueToRed[h] = blueToRed;
        }
    }
}

// Custom aerosol optical depth matches every named preset bit-for-bit at its anchor, clamps alpha
// outside [Pristine, Hazy], and changes Mie coefficients smoothly with zero jump around anchors.
TEST(SkyAerosolModel, CustomOpticalDepthInterpolatesContinuouslyAcrossPresetAnchors)
{
    const std::array<SkyAerosolPreset, 4> presets = {
        SkyAerosolPreset::Pristine,
        SkyAerosolPreset::CrispDay,
        SkyAerosolPreset::TypicalDay,
        SkyAerosolPreset::Hazy,
    };

    for (const SkyAerosolPreset preset : presets)
    {
        const SkyAerosol named = ResolveSkyAerosol(preset, 0.0f);
        const SkyAerosol customAtAnchor = ResolveSkyAerosol(SkyAerosolPreset::Custom, named.OpticalDepth550);
        EXPECT_EQ(customAtAnchor, named) << SkyAerosolPresetName(preset);

        AtmosphereParametersGPU atAnchor{};
        AtmosphereParametersGPU nudgedUp{};
        AtmosphereParametersGPU nudgedDown{};
        SkyRenderer::FillAtmosphere(atAnchor, SkyPlanet{}, named);
        SkyRenderer::FillAtmosphere(
            nudgedUp, SkyPlanet{}, ResolveSkyAerosol(SkyAerosolPreset::Custom, named.OpticalDepth550 + 0.0005f));
        SkyRenderer::FillAtmosphere(
            nudgedDown, SkyPlanet{}, ResolveSkyAerosol(SkyAerosolPreset::Custom, named.OpticalDepth550 - 0.0005f));

        // Every channel must move smoothly across the anchor rather than jumping on a preset switch.
        for (int c = 0; c < 3; ++c)
        {
            const float upDiff = std::fabs(nudgedUp.betaMie[c] - atAnchor.betaMie[c]);
            const float downDiff = std::fabs(nudgedDown.betaMie[c] - atAnchor.betaMie[c]);
            EXPECT_LT(upDiff, 0.12f * atAnchor.betaMie[c] + 1e-6f) << SkyAerosolPresetName(preset) << " c=" << c;
            EXPECT_LT(downDiff, 0.12f * atAnchor.betaMie[c] + 1e-6f) << SkyAerosolPresetName(preset) << " c=" << c;
        }
        // Moving off the anchor must actually change betaMie (not be ignored).
        EXPECT_NE(nudgedUp.betaMie[1], atAnchor.betaMie[1]) << SkyAerosolPresetName(preset);
    }

    EXPECT_FLOAT_EQ(SkyAerosol::Hazy().OpticalDepth550, 0.30f);
    EXPECT_FLOAT_EQ(SkyAerosolOpticalDepthForPreset(SkyAerosolPreset::Hazy), 0.30f);
    EXPECT_EQ(SkyAerosolPresetDescription(SkyAerosolPreset::Hazy), "Milky sky, faint shadows");
    EXPECT_NEAR(AngstromExponentForOpticalDepth(0.225f), 1.15f, 1e-5f);
    EXPECT_FLOAT_EQ(AngstromExponentForOpticalDepth(0.005f), SkyAerosol::kPristineAngstromExponent);
    EXPECT_FLOAT_EQ(AngstromExponentForOpticalDepth(0.50f), SkyAerosol::kHazyAngstromExponent);
    EXPECT_FLOAT_EQ(AngstromExponentForOpticalDepth(1.0f), SkyAerosol::kHazyAngstromExponent);
    EXPECT_FLOAT_EQ(SanitisedAerosolOpticalDepth(0.0f), SkyAerosol::kMinOpticalDepth);
    EXPECT_FLOAT_EQ(SanitisedAerosolOpticalDepth(10.0f), SkyAerosol::kMaxOpticalDepth);
    EXPECT_FLOAT_EQ(SanitisedAerosolOpticalDepth(std::numeric_limits<float>::quiet_NaN()),
                    SkyAerosol::kCrispDayOpticalDepth);
}
