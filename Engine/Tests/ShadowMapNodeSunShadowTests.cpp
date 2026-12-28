// What the ShadowMap pipeline node does with the size of the sun's shadow map: it does not set it, and the first
// declare after a pipeline loads writes one line with the size in use and where the size comes from.

#include "Engine/Build/GameConfig.h"
#include "Engine/Rendering/DirectionalShadowProjectSettings.h"
#include "Engine/Rendering/Pipeline/Nodes/ShadowMapNode.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "EngineLogCapture.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RendererProfile.h"
#include "SharedHeadlessDevice.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace
{

namespace R = GameEngine::Rendering;
namespace RG = GameEngine::Rendering::RenderGraph;
namespace Pipeline = GameEngine::Engine::Renderer::Pipeline;
using GameEngine::Engine::Renderer::RenderServices;
using GameEngine::Engine::Renderer::ShadowMapRenderFeature;
using GameEngine::TestLog::CountLinesContaining;
using GameEngine::TestLog::FirstLineContaining;

constexpr const char* kSizeLine = "Shadows: the sun's shadow map is";
constexpr const char* kSettingPlace = "Project Settings > Rendering > Directional Shadows > Shadow Resolution";

// "<size> x <size>" of the default size, as the size line writes it.
std::string DefaultSizeText()
{
    return std::format("{0} x {0}", R::DirectionalShadowProjectSettings::kDefaultResolution);
}

// A pipeline of one ShadowMap node with the JSON keys `extraKeys` (each with a leading comma).
Pipeline::RenderPipelineBlueprint MakeShadowBlueprint(const std::string& extraKeys)
{
    Pipeline::RenderPipelineBlueprint blueprint;
    blueprint.pipelineName = "SunShadowSize";
    Pipeline::RenderPipelineBlueprint::Pass pass;
    pass.id = "CascadedShadowMap";
    pass.type = "ShadowMap";
    pass.enabled = true;
    pass.perView = true;
    pass.passJson = R"({"id":"CascadedShadowMap","type":"ShadowMap","cascades":4,"buffer":"ShadowData")" + extraKeys +
                    "}";
    blueprint.passes.push_back(std::move(pass));
    return blueprint;
}

// A headless device and render services, and the declares of one pipeline. Skips the test without a device.
class ShadowMapNodeSunShadowTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        R::DeviceDesc desc{};
#if defined(__APPLE__)
        desc.preferredAPI = R::GraphicsAPI::Metal;
#else
        desc.preferredAPI = R::GraphicsAPI::Vulkan;
#endif
        desc.enableDebugLayer = false;
        desc.enableDynamicRendering = true;
        m_Device = CreateTestDevice(desc);
        if (!m_Device)
            GTEST_SKIP() << "No headless GPU device available";
        m_Services = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device.get()));
        ASSERT_TRUE(m_Registry.Register(
            "ShadowMap", [] { return std::make_unique<Pipeline::Nodes::ShadowMapNode>(); }, true));
    }

    void TearDown() override
    {
        if (m_Services)
            m_Services->Shutdown();
        m_Services.reset();
        if (m_Device)
            m_Device->Shutdown();
    }

    // Loads `blueprint` and declares `frames` frames of it with no view.
    void DeclareFrames(const Pipeline::RenderPipelineBlueprint& blueprint, uint64_t frames)
    {
        Pipeline::RenderPipelineInstance instance(*m_Services, m_Registry);
        instance.SetBlueprint(blueprint);
        RG::RGResourcePool persistent(m_Device.get());
        RG::RGTransientPool transient(m_Device.get());
        RG::RGUploadRing ring(m_Device.get(), 2u, 65536u);
        RG::RGFrame frame(m_Device.get(), &persistent, &transient, &ring);
        for (uint64_t index = 1; index <= frames; ++index)
        {
            frame.BeginFrame(index);
            instance.Declare(frame, std::span<const Pipeline::ViewTargetsRG>{}, std::span<const R::ViewDesc>{});
            frame.Execute();
            m_Device->WaitForIdle();
        }
    }

    uint32_t SunShadowMapSize() const
    {
        const auto* feature = m_Services->GetFeature<ShadowMapRenderFeature>();
        return feature ? feature->GetConfig().Resolution : 0u;
    }

    std::unique_ptr<R::IDevice> m_Device;
    std::unique_ptr<RenderServices> m_Services;
    Pipeline::RenderPipelineNodeRegistry m_Registry;
};

TEST_F(ShadowMapNodeSunShadowTest, ThePipelinesResolutionKeyDoesNotSizeTheSunsShadowMap)
{
    DeclareFrames(MakeShadowBlueprint(R"(,"resolution":1024)"), 2u);

    EXPECT_EQ(SunShadowMapSize(), R::DirectionalShadowProjectSettings::kDefaultResolution)
        << "the node's \"resolution\" sized the sun's shadow map; only the project setting may, so the Editor and a "
           "built game draw the same size";
}

TEST_F(ShadowMapNodeSunShadowTest, ALoadedPipelineStatesTheSizeAndItsSourceOnce)
{
    std::vector<std::string> lines;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
    Logger::Log::Info("ShadowMapNodeSunShadowTest: the capture is live");

    DeclareFrames(MakeShadowBlueprint(""), 3u);
    Logger::Log::Flush();

    ASSERT_EQ(CountLinesContaining(lines, "the capture is live"), 1u) << "the capture saw nothing; the check is void";
    EXPECT_EQ(CountLinesContaining(lines, kSizeLine), 1u) << "the size line is missing or repeats each frame";
    const std::string line = FirstLineContaining(lines, kSizeLine);
    EXPECT_NE(line.find(DefaultSizeText() + " texels for each of 4 cascades ("), std::string::npos) << line;
    EXPECT_NE(line.find("the default"), std::string::npos) << line;
    EXPECT_NE(line.find(kSettingPlace), std::string::npos) << line;
}

TEST_F(ShadowMapNodeSunShadowTest, APipelinesResolutionKeyIsNamedWithThePlaceToChangeTheSize)
{
    std::vector<std::string> lines;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    Logger::Log::Warning("ShadowMapNodeSunShadowTest: the capture is live");

    DeclareFrames(MakeShadowBlueprint(R"(,"resolution":4096)"), 2u);
    Logger::Log::Flush();

    ASSERT_EQ(CountLinesContaining(lines, "the capture is live"), 1u) << "the capture saw nothing; the check is void";
    EXPECT_EQ(CountLinesContaining(lines, kSizeLine), 1u);
    const std::string line = FirstLineContaining(lines, kSizeLine);
    EXPECT_NE(line.find(DefaultSizeText()), std::string::npos) << line;
    EXPECT_NE(line.find("\"resolution\": 4096 of the ShadowMap node 'CascadedShadowMap' sizes no shadow map"),
              std::string::npos)
        << line;
    EXPECT_NE(line.find(kSettingPlace), std::string::npos) << line;
    EXPECT_NE(line.find("\"punctualResolution\""), std::string::npos) << line;
}

// The figure counts what each view allocates: the cascade array and, up to 4096, the copy of its still casters.
TEST_F(ShadowMapNodeSunShadowTest, TheSizeLineCountsTheCascadesAndTheirStillCasterCopy)
{
    const auto& caps = m_Device->GetCapabilities();
    if (!caps.supportsTextureLayerCopy || !R::RendererProfile::FromCapabilities(caps).UseGpuDrivenDraws)
        GTEST_SKIP() << "This device keeps no copy of the still casters";

    struct Step
    {
        uint32_t Resolution;
        const char* Figure;
    };
    for (const Step step : {Step{2048u, "(128 MiB for each view"}, Step{4096u, "(512 MiB for each view"},
                            Step{8192u, "(1024 MiB for each view"}})
    {
        std::vector<std::string> lines;
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        GameEngine::Rendering::DirectionalShadowProjectSettings settings;
        settings.Resolution = step.Resolution;
        settings.ApplyTo(*m_Services);

        DeclareFrames(MakeShadowBlueprint(""), 1u);
        Logger::Log::Flush();

        const std::string line = FirstLineContaining(lines, kSizeLine);
        EXPECT_NE(line.find(step.Figure), std::string::npos) << step.Resolution << ": " << line;
    }
}

TEST_F(ShadowMapNodeSunShadowTest, AStoredSizeThatCannotBeReadIsNamedInTheSizeLine)
{
    const std::filesystem::path configPath =
        std::filesystem::temp_directory_path() / "ge_sun_shadow_unreadable.game.config";
    {
        std::ofstream file(configPath);
        ASSERT_TRUE(file.is_open());
        file << R"({ "rendering": { "directionalShadowResolution": "large" } })";
    }
    std::vector<std::string> lines;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
    GameEngine::LoadGameConfig(configPath).directionalShadows.ApplyTo(*m_Services);
    std::filesystem::remove(configPath);

    DeclareFrames(MakeShadowBlueprint(""), 1u);
    Logger::Log::Flush();

    const std::string line = FirstLineContaining(lines, kSizeLine);
    EXPECT_NE(line.find(DefaultSizeText()), std::string::npos) << line;
    EXPECT_NE(line.find("the default, because the stored value could not be read"), std::string::npos) << line;
}

} // namespace
