// A sprite smaller than a pixel is drawn one pixel wide on that axis at opacity true area / drawn area
// (particle_billboard.glsl), and its procedural silhouette is its mean over the quad (gpu_fog_silhouette.glsl).
// Probes run that GLSL on the device; the tests compare the light of one frame with the sprite's true light.
#include <gtest/gtest.h>

#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"

#include "Components/Rendering/ParticleRenderer.h"
#include "GPUFogParticles/GPUFogParticlesMaterial.h"
#include "Particles/Rendering/ParticleMaterials.h"
#include "Platform/Shell.h"

#include "TestDeviceHelper.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

struct ProbePC
{
    float Params[4]; // the sample count, then the probe's own parameters
};

// One sprite as the probe saw it. Sizes are in metres; with PixelSize 1 they are in pixels.
struct Sprite
{
    float Width = 0.0f;
    float Height = 0.0f;
    float PixelSize = 1.0f;
    // The clip w, the projection's [1][1] and the raster height the probe derives a pixel's size from.
    float ClipW = 1.0f;
    float ProjectionScaleY = 1.0f;
    float RasterHeight = 1.0f;
    float DrawnWidth = -1.0f;
    float DrawnHeight = -1.0f;
    float OpacityScale = -1.0f;
    float DerivedPixelSize = -1.0f;
};

constexpr size_t kFloatsPerSprite = 12;

// One pixel centre inside a quad, as the silhouette probe saw it. HeldU and HeldV say which axes the silhouette
// holds; ShaderHoldsU and ShaderHoldsV are 1 where ParticleHeldAxes holds a quad of the drawn size, 0 where not.
struct HeldPixel
{
    float CentredU = 0.0f;
    float CentredV = 0.0f;
    bool HeldU = true;
    bool HeldV = true;
    float DrawnWidth = 1.0f;
    float DrawnHeight = 1.0f;
    float Silhouette = -1.0f;
    float ShaderHoldsU = -1.0f;
    float ShaderHoldsV = -1.0f;
};

constexpr size_t kFloatsPerHeldPixel = 12;

std::string ReadTextFile(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::in | std::ios::binary);
    if (!file.is_open())
        return {};
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

std::filesystem::path FindProbeSpv(const std::string& fileName)
{
    namespace fs = std::filesystem;
    const fs::path exe = GameEngine::Platform::GetExecutablePath();
    fs::path dir = exe.empty() ? fs::current_path() : exe.parent_path();
    for (int up = 0; up < 6; ++up)
    {
        const fs::path candidate = dir / "Shaders" / fileName;
        std::error_code ec;
        if (fs::exists(candidate, ec))
            return candidate;
        if (!dir.has_parent_path() || dir.parent_path() == dir)
            break;
        dir = dir.parent_path();
    }
    return {};
}

// The pixel centres i + 0.5 inside the span [start, start + length), the half-open span of the top-left fill rule.
float CoveredCentres(float start, float length)
{
    return std::max(0.0f, std::ceil(start + length - 0.5f) - std::ceil(start - 0.5f));
}

// The light a drawn sprite of unit radiance adds over the pixels whose centres it covers, its centre at
// (centreX, centreY) in pixels.
float DrawnLight(const Sprite& sprite, float centreX, float centreY)
{
    return CoveredCentres(centreX - 0.5f * sprite.DrawnWidth, sprite.DrawnWidth) *
           CoveredCentres(centreY - 0.5f * sprite.DrawnHeight, sprite.DrawnHeight) * sprite.OpacityScale;
}

// The largest difference between the light a sprite adds and the light of its true area, over a grid of
// sub-pixel positions of its centre.
float WorstLightError(const Sprite& sprite)
{
    constexpr int kSteps = 64;
    float worst = 0.0f;
    for (int y = 0; y < kSteps; ++y)
        for (int x = 0; x < kSteps; ++x)
        {
            const float light = DrawnLight(sprite, 10.0f + (x + 0.5f) / kSteps, 10.0f + (y + 0.5f) / kSteps);
            worst = std::max(worst, std::abs(light - sprite.Width * sprite.Height));
        }
    return worst;
}

// The procedural silhouette at a centred UV (-1 to 1) without its noise, as particle_surface.glsl draws it: the
// radial mask to `power`, softened over `softness`.
float Silhouette(float centredU, float centredV, float power, float softness)
{
    const float radial = std::clamp(1.0f - std::hypot(centredU, centredV), 0.0f, 1.0f);
    const float shaped = std::pow(radial, power);
    const float t = std::clamp(shaped / softness, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// The silhouette's mean over the whole quad, from a fine grid: the light per unit area of the sprite.
float QuadMean(float power, float softness)
{
    constexpr int kSteps = 1024;
    double sum = 0.0;
    for (int y = 0; y < kSteps; ++y)
        for (int x = 0; x < kSteps; ++x)
            sum += Silhouette(-1.0f + (x + 0.5f) * 2.0f / kSteps, -1.0f + (y + 0.5f) * 2.0f / kSteps, power, softness);
    return static_cast<float>(sum / (double(kSteps) * kSteps));
}

// The silhouette's mean across the quad along u, at the centred v `centredV`, from a fine grid.
float MeanAcrossU(float centredV, float power, float softness)
{
    constexpr int kSteps = 65536;
    double sum = 0.0;
    for (int x = 0; x < kSteps; ++x)
        sum += Silhouette(-1.0f + (x + 0.5f) * 2.0f / kSteps, centredV, power, softness);
    return static_cast<float>(sum / kSteps);
}

// A device and one test-only compute probe that reads and writes one storage buffer in place, with four floats
// of push constants.
class ParticleProbeTest : public ::testing::Test
{
  protected:
    void LoadProbe(const std::string& spvName)
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";

        const std::filesystem::path spvPath = FindProbeSpv(spvName);
        ASSERT_FALSE(spvPath.empty()) << spvName << " was not found above the test executable ("
                                      << GameEngine::Platform::GetExecutablePath().string()
                                      << "); the shader target stages it, so its absence is a build defect";
        const std::vector<uint8_t> spv = Utils::ReadFile(spvPath.string());
        ASSERT_FALSE(spv.empty()) << "staged probe SPIR-V is empty: " << spvPath.string();

        DescriptorBinding rows{};
        rows.binding = 0;
        rows.type = DescriptorType::StorageBuffer;
        rows.count = 1;
        rows.shaderStages = kShaderStageCompute;
        m_Layout.debugName = "ParticleProbe.Set0";
        m_Layout.bindings = {rows};

        ComputePipelineDesc desc{};
        desc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(spv);
        desc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_Layout));
        desc.PushConstants.Size = sizeof(ProbePC);
        desc.PushConstants.StageMask = kShaderStageCompute;
        desc.DebugName = "ParticleProbe";
        m_Pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(desc));
        ASSERT_TRUE(m_Pipeline.IsValid());
    }

    void TearDown() override
    {
        if (m_Buffer.IsValid())
            m_Device->DestroyBuffer(m_Buffer);
        if (m_Device)
            m_Device->Shutdown();
    }

    // Runs `invocations` of the probe over `raw` in place, with `pc` as its push constants.
    void Run(std::vector<float>& raw, uint32_t invocations, const ProbePC& pc)
    {
        const size_t bytes = raw.size() * sizeof(float);
        BufferDesc bufferDesc{};
        bufferDesc.size = bytes;
        bufferDesc.usage = static_cast<uint32_t>(BufferUsage::Storage) |
                           static_cast<uint32_t>(BufferUsage::TransferSrc) |
                           static_cast<uint32_t>(BufferUsage::TransferDst);
        bufferDesc.memoryUsage = BufferMemoryUsage::Readback;
        bufferDesc.flags = BufferCreateFlags::PersistentlyMapped;
        bufferDesc.debugName = "ParticleProbe.Rows";
        if (m_Buffer.IsValid())
            m_Device->DestroyBuffer(m_Buffer);
        m_Buffer = m_Device->CreateBuffer(bufferDesc);
        ASSERT_TRUE(m_Buffer.IsValid());
        m_Device->UpdateBuffer(m_Buffer, 0, bytes, raw.data());

        DescriptorSetDesc setDesc{};
        setDesc.layout = m_Layout;
        setDesc.transient = true;
        setDesc.debugName = "ParticleProbe.DS";
        DescriptorSetHandle set = m_Device->CreateDescriptorSet(setDesc);
        m_Device->UpdateStorageBufferBinding(set, 0, m_Buffer, 0, bytes);

        auto commands = m_Device->CreateCommandList(IDevice::QueueType::Compute);
        commands->Begin();
        commands->SetPipeline(m_Pipeline);
        commands->BindDescriptorSet(0, set, m_Pipeline);
        commands->SetPushConstants(pc);
        commands->Dispatch((invocations + 63u) / 64u, 1u, 1u);
        commands->End();
        m_Device->ExecuteCommandLists({commands.get()});
        m_Device->WaitForIdle();

        void* mapped = m_Device->MapBuffer(m_Buffer);
        ASSERT_NE(mapped, nullptr);
        std::memcpy(raw.data(), mapped, bytes);
        m_Device->UnmapBuffer(m_Buffer);
    }

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout{};
    PipelineHandle m_Pipeline{};
    BufferHandle m_Buffer{};
};

class ParticleSubpixelHoldTest : public ParticleProbeTest
{
  protected:
    void SetUp() override { LoadProbe("particle_subpixel_probe.comp.spv"); }

    // Runs the probe over the sprites and fills each sprite's drawn size, opacity scale and derived pixel size.
    void Probe(std::vector<Sprite>& sprites)
    {
        // Poison the output: a dispatch that never lands reads as -1, not as a size.
        std::vector<float> raw(sprites.size() * kFloatsPerSprite, -1.0f);
        for (size_t i = 0; i < sprites.size(); ++i)
        {
            float* row = raw.data() + i * kFloatsPerSprite;
            row[0] = sprites[i].Width;
            row[1] = sprites[i].Height;
            row[2] = sprites[i].PixelSize;
            row[3] = 0.0f;
            row[4] = sprites[i].ClipW;
            row[5] = sprites[i].ProjectionScaleY;
            row[6] = sprites[i].RasterHeight;
            row[7] = 0.0f;
        }
        ProbePC pc{};
        pc.Params[0] = static_cast<float>(sprites.size());
        ASSERT_NO_FATAL_FAILURE(Run(raw, static_cast<uint32_t>(sprites.size()), pc));
        for (size_t i = 0; i < sprites.size(); ++i)
        {
            const float* row = raw.data() + i * kFloatsPerSprite;
            sprites[i].DrawnWidth = row[8];
            sprites[i].DrawnHeight = row[9];
            sprites[i].OpacityScale = row[10];
            sprites[i].DerivedPixelSize = row[11];
        }
    }
};

class ParticleHeldSilhouetteTest : public ParticleProbeTest
{
  protected:
    void SetUp() override
    {
        LoadProbe("particle_held_silhouette_probe.comp.spv");
        // The silhouette of the particle a renderer without a material draws: the engine's default sprite.
        const Components::ParticleRenderer renderer;
        const MaterialDocument material = Particles::BuildParticleRenderMaterialDocument(renderer, nullptr, nullptr);
        m_Power = std::get<float>(material.properties.at(std::string(GPUFogParticles::kRadialMaskPower)));
        m_Softness = std::get<float>(material.properties.at(std::string(GPUFogParticles::kEdgeSoftness)));
    }

    // Runs the probe over the pixels and fills the silhouette each one shows.
    void Probe(std::vector<HeldPixel>& pixels)
    {
        std::vector<float> raw(pixels.size() * kFloatsPerHeldPixel, -1.0f);
        for (size_t i = 0; i < pixels.size(); ++i)
        {
            float* row = raw.data() + i * kFloatsPerHeldPixel;
            row[0] = pixels[i].CentredU;
            row[1] = pixels[i].CentredV;
            row[2] = pixels[i].HeldU ? 1.0f : 0.0f;
            row[3] = pixels[i].HeldV ? 1.0f : 0.0f;
            row[4] = pixels[i].DrawnWidth;
            row[5] = pixels[i].DrawnHeight;
        }
        ProbePC pc{};
        pc.Params[0] = static_cast<float>(pixels.size());
        pc.Params[1] = m_Power;
        pc.Params[2] = m_Softness;
        ASSERT_NO_FATAL_FAILURE(Run(raw, static_cast<uint32_t>(pixels.size()), pc));
        for (size_t i = 0; i < pixels.size(); ++i)
        {
            const float* row = raw.data() + i * kFloatsPerHeldPixel;
            pixels[i].Silhouette = row[8];
            pixels[i].ShaderHoldsU = row[9];
            pixels[i].ShaderHoldsV = row[10];
        }
    }

    float m_Power = 0.0f;
    float m_Softness = 0.0f;
};

} // namespace

// A sprite smaller than a pixel along both axes covers one pixel centre wherever it falls, and adds the light of
// its true area on every frame. Without the hold it covers no centre on most frames and a whole pixel on others.
TEST_F(ParticleSubpixelHoldTest, ASpriteSmallerThanAPixelAddsItsTrueLightOnEveryFrame)
{
    std::vector<Sprite> sprites;
    for (const float width : {0.05f, 0.2f, 0.5f, 0.9f})
        for (const float height : {0.05f, 0.3f, 0.7f, 0.99f})
            sprites.push_back({width, height});
    Probe(sprites);
    for (const Sprite& sprite : sprites)
    {
        EXPECT_FLOAT_EQ(sprite.DrawnWidth, 1.0f) << sprite.Width << " x " << sprite.Height;
        EXPECT_FLOAT_EQ(sprite.DrawnHeight, 1.0f) << sprite.Width << " x " << sprite.Height;
        EXPECT_LE(WorstLightError(sprite), 1e-6f) << sprite.Width << " x " << sprite.Height
                                                  << ": the light on one frame differs from its true area";
    }
}

// A sprite thin along one axis is held along that axis only; along the other it keeps its size.
TEST_F(ParticleSubpixelHoldTest, AThinSpriteIsHeldAlongItsThinAxisOnly)
{
    std::vector<Sprite> sprites = {{0.25f, 4.0f}, {3.0f, 0.4f}};
    Probe(sprites);
    EXPECT_FLOAT_EQ(sprites[0].DrawnWidth, 1.0f);
    EXPECT_FLOAT_EQ(sprites[0].DrawnHeight, 4.0f);
    EXPECT_FLOAT_EQ(sprites[1].DrawnWidth, 3.0f);
    EXPECT_FLOAT_EQ(sprites[1].DrawnHeight, 1.0f);
    for (const Sprite& sprite : sprites)
        EXPECT_LE(WorstLightError(sprite), 1e-6f) << sprite.Width << " x " << sprite.Height;
}

// A sprite of a pixel or more along both axes is drawn as it is, at full opacity, in any unit.
TEST_F(ParticleSubpixelHoldTest, ASpriteOfAPixelOrMoreIsDrawnAsItIs)
{
    std::vector<Sprite> sprites = {{1.0f, 1.0f}, {1.5f, 2.0f}, {8.0f, 3.0f}, {0.05f, 0.05f, 0.02f}};
    Probe(sprites);
    for (const Sprite& sprite : sprites)
    {
        EXPECT_FLOAT_EQ(sprite.DrawnWidth, sprite.Width);
        EXPECT_FLOAT_EQ(sprite.DrawnHeight, sprite.Height);
        EXPECT_FLOAT_EQ(sprite.OpacityScale, 1.0f);
    }
}

// The size of one raster pixel at the sprite: a vertical field of view of 60 degrees over 389 rows shows
// 2 tan(30 deg) x 10 m over 389 rows at 10 m; an orthographic projection (clip w 1) the same at every depth.
TEST_F(ParticleSubpixelHoldTest, APixelsSizeFollowsTheProjectionAndTheDepth)
{
    const float projectionScaleY = 1.0f / std::tan(30.0f * 3.14159265f / 180.0f);
    std::vector<Sprite> sprites(2);
    sprites[0].ClipW = 10.0f;
    sprites[0].ProjectionScaleY = projectionScaleY;
    sprites[0].RasterHeight = 389.0f;
    sprites[1].ClipW = 1.0f;
    sprites[1].ProjectionScaleY = 0.1f;
    sprites[1].RasterHeight = 200.0f;
    Probe(sprites);
    EXPECT_NEAR(sprites[0].DerivedPixelSize, 2.0f * std::tan(30.0f * 3.14159265f / 180.0f) * 10.0f / 389.0f, 1e-6f);
    EXPECT_NEAR(sprites[1].DerivedPixelSize, 2.0f / (0.1f * 200.0f), 1e-6f);
}

// The default sprite held at one pixel: the one pixel centre it covers falls anywhere in the quad, and the pixel
// shows the silhouette's mean over the quad wherever it falls, so the sprite adds its true light on every frame.
// A sample of the silhouette at the pixel centre shows from none to 1.93 times that light.
TEST_F(ParticleHeldSilhouetteTest, AHeldDefaultSpriteShowsItsMeanSilhouetteAtEveryOffset)
{
    constexpr int kSteps = 16;
    std::vector<HeldPixel> pixels;
    for (int y = 0; y < kSteps; ++y)
        for (int x = 0; x < kSteps; ++x)
            pixels.push_back({-1.0f + (x + 0.5f) * 2.0f / kSteps, -1.0f + (y + 0.5f) * 2.0f / kSteps});
    Probe(pixels);
    const float mean = QuadMean(m_Power, m_Softness);
    ASSERT_GT(mean, 0.1f) << "positive control: the default silhouette has light";
    for (const HeldPixel& pixel : pixels)
        EXPECT_NEAR(pixel.Silhouette, mean, 0.01f * mean)
            << "at (" << pixel.CentredU << ", " << pixel.CentredV << "): the light on one frame differs from its true light";
}

// A sprite held along u only (thinner than a pixel across, a few pixels long): each pixel along it shows the
// silhouette's mean across the quad at its own v.
TEST_F(ParticleHeldSilhouetteTest, AThinHeldSpriteShowsItsMeanAcrossTheHeldAxis)
{
    std::vector<HeldPixel> pixels;
    for (const float v : {0.0f, 0.3f, -0.6f, 0.9f})
        for (const float u : {-0.95f, -0.4f, 0.1f, 0.7f})
            pixels.push_back({u, v, true, false});
    Probe(pixels);
    for (const HeldPixel& pixel : pixels)
    {
        const float mean = MeanAcrossU(pixel.CentredV, m_Power, m_Softness);
        EXPECT_NEAR(pixel.Silhouette, mean, 0.01f * mean + 1e-4f)
            << "at (" << pixel.CentredU << ", " << pixel.CentredV << ")";
    }
}

// The vertex stage draws a sprite thinner than a pixel one pixel wide on that axis (GE_ParticleHeldSize), and the
// surface takes the held silhouette on each axis where a pixel covers the whole quad: at 1 pixel, not at 1.1.
TEST_F(ParticleHeldSilhouetteTest, AQuadDrawnOnePixelWideIsHeldAlongThatAxisAndAWiderOneIsNot)
{
    std::vector<HeldPixel> pixels(2);
    pixels[0].DrawnWidth = 1.0f;
    pixels[0].DrawnHeight = 1.1f;
    pixels[1].DrawnWidth = 1.1f;
    pixels[1].DrawnHeight = 1.0f;
    Probe(pixels);
    EXPECT_EQ(pixels[0].ShaderHoldsU, 1.0f) << "a quad drawn 1 pixel wide is held along u";
    EXPECT_EQ(pixels[0].ShaderHoldsV, 0.0f) << "a quad drawn 1.1 pixels high is not held along v";
    EXPECT_EQ(pixels[1].ShaderHoldsU, 0.0f) << "a quad drawn 1.1 pixels wide is not held along u";
    EXPECT_EQ(pixels[1].ShaderHoldsV, 1.0f) << "a quad drawn 1 pixel high is held along v";
}

// The vertex stage holds a camera-facing sprite under the blends that add its light by area (the material's
// subpixelHold). At 1 the opacity carries all of the sprite's light; at 2 the colour adds light apart from the
// opacity and takes the true area too, so the held sprite adds the light of its true area under every such blend.
TEST(ParticleSubpixelHoldSourceContract, TheVertexStageHoldsASpriteUnderTheBlendsThatAddLightByArea)
{
#ifndef GE_RENDERER_REPO_ROOT
    GTEST_SKIP() << "GE_RENDERER_REPO_ROOT is not defined for this target";
#else
    const std::string vertex = ReadTextFile(std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                                            "Engine/Modules/Rendering/Shaders/Particles/particle_vertex.glsl");
    ASSERT_FALSE(vertex.empty()) << "particle_vertex.glsl was not readable";
    const size_t gate = vertex.find("if (Props.subpixelHold > 0.5)");
    const size_t hold = vertex.find("GE_ParticleHeldSize(");
    ASSERT_NE(gate, std::string::npos) << "the hold must be gated on the material's subpixelHold";
    ASSERT_NE(hold, std::string::npos) << "the billboard must take its size from GE_ParticleHeldSize";
    EXPECT_LT(gate, hold) << "the gate must come before the hold";
    EXPECT_NE(vertex.find("v.custom0.a *= opacityScale;"), std::string::npos)
        << "the opacity must take the true area over the drawn one";
    EXPECT_NE(vertex.find("holdColorScale = Props.subpixelHold > 1.5 ? opacityScale : 1.0;"), std::string::npos)
        << "at 2 the colour must take the true area over the drawn one";
    EXPECT_NE(vertex.find("v.particleColorFade = GE_ParticleNearFadeColorScale(nearFade, "
                          "Props.nearFadeColorExponent) * holdColorScale;"),
              std::string::npos)
        << "the colour fade must carry the hold's colour scale";
    const std::string surface = ReadTextFile(std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                                             "Engine/Modules/Rendering/Shaders/Surfaces/particle_surface.glsl");
    ASSERT_FALSE(surface.empty()) << "particle_surface.glsl was not readable";
    EXPECT_NE(surface.find("o.emissive *= colorFade;"), std::string::npos) << "the emission takes the colour fade";
    EXPECT_NE(surface.find("o.baseColor *= colorFade;"), std::string::npos) << "the colour takes the colour fade";
#endif
}

// The surface draws a quad that a pixel covers whole along an axis with the held silhouette, not its sample at the
// pixel centre.
TEST(ParticleSubpixelHoldSourceContract, TheSurfaceDrawsAHeldQuadWithItsMeanSilhouette)
{
#ifndef GE_RENDERER_REPO_ROOT
    GTEST_SKIP() << "GE_RENDERER_REPO_ROOT is not defined for this target";
#else
    const std::string surface = ReadTextFile(std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                                             "Engine/Modules/Rendering/Shaders/Surfaces/particle_surface.glsl");
    ASSERT_FALSE(surface.empty()) << "particle_surface.glsl was not readable";
    const size_t axes =
        surface.find("bvec2 heldAxes = ParticleHeldAxes(footprint.uvPerPixelX, footprint.uvPerPixelY);");
    const size_t held = surface.find("radial = GPUFogHeldSilhouette(");
    ASSERT_NE(axes, std::string::npos) << "the surface must find the held axes from the footprint";
    ASSERT_NE(held, std::string::npos) << "a held quad must take the held silhouette";
    EXPECT_LT(axes, held);
#endif
}
