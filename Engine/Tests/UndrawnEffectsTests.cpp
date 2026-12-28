// An effect that a scene switches on and the render pipeline cannot draw says so once in the log, with what to do. So
// does a pass whose picture is missing. Part of RenderPipelineDeclareTests.

#include "../Source/Engine/Rendering/Systems/CameraExposureStamp.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/PostProcessEffects/AmbientOcclusionEffect.h"
#include "Components/Rendering/PostProcessEffects/ChromaticAberrationEffect.h"
#include "Components/Rendering/PostProcessEffects/DepthOfFieldEffect.h"
#include "Components/Rendering/PostProcessEffects/ExposureAdjustmentEffect.h"
#include "Components/Rendering/PostProcessEffects/HeightFogEffect.h"
#include "Components/Rendering/PostProcessEffects/ScreenSpaceReflectionsEffect.h"
#include "Components/Rendering/PostProcessEffects/VignetteEffect.h"
#include "Components/Rendering/PostProcessEffects/VolumetricClouds.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Engine/Rendering/CameraExposureHelpers.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/UndrawnEffects.h"
#include "Engine/Rendering/PostProcessEffectRegistry.h"
#include "EngineLogCapture.h"
#include "ExtractionHarness.h"
#include "Memory/AllocationCountScope.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Components;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;

namespace
{
// A pipeline of the pass objects of a .rendergraph file.
RenderPipelineBlueprint PipelineOf(const nlohmann::json& passes)
{
    RenderPipelineBlueprint blueprint;
    blueprint.pipelineName = "Small";
    for (const auto& pass : passes)
    {
        RenderPipelineBlueprint::Pass& added = blueprint.passes.emplace_back();
        added.id = pass.value("id", "");
        added.type = pass.at("type").get<std::string>();
        added.enabled = pass.value("enabled", true);
        added.passJson = pass.dump();
    }
    return blueprint;
}

std::vector<std::string> LinesWith(const std::vector<std::string>& log, std::string_view text)
{
    Logger::Log::Flush();
    std::vector<std::string> lines;
    for (const std::string& line : log)
        if (line.find(text) != std::string::npos)
            lines.push_back(line);
    return lines;
}

// The lines that say that an effect is on and does not draw.
std::vector<std::string> LinesOnEffects(const std::vector<std::string>& log)
{
    return LinesWith(log, " is on, but ");
}

constexpr const char* kNoCloudPass = "Volumetric Clouds is on, but the render pipeline 'Small' has no pass that draws it. "
                                     "Use 'RenderPipelines/ForwardPlus.rendergraph', or add the pass.";
constexpr const char* kNoFogPass = "Height Fog is on, but the render pipeline 'Small' has no pass that draws it. "
                                   "Use 'RenderPipelines/ForwardPlus.rendergraph', or add the pass.";
constexpr const char* kNoPackage = "Depth of Field is on, but the package 'fidelityfx-dof' is not in this project. "
                                   "Add the package, and export an exported game again.";
std::string WeakDeviceLine(std::string_view effect)
{
    return std::string(effect) + " is on, but this graphics device cannot filter 32-bit float textures. Update the "
                                 "graphics driver, and the browser of a web page, or use another device.";
}

template <class Effect>
bool HasNoPassIn(const char* passes)
{
    return std::ranges::any_of(EffectsWithoutPass(PipelineOf(nlohmann::json::parse(passes))),
                               [](const Rendering::PostProcessEffectDescriptor* effect)
                               { return effect->Type == ECS::GetComponentTypeId<Effect>(); });
}

// An effect that a module of a project registers.
struct ProjectHazeEffect
{
    bool Enabled = true;
};

bool ProjectHazeIsOn(const ECS::World& world, const ECS::EntityHandle& entity)
{
    const auto* haze = world.GetComponent<ProjectHazeEffect>(entity);
    return haze && haze->Enabled;
}

#if GTEST_HAS_DEATH_TEST
bool IsRefusedFor(const Rendering::PostProcessEffectDescriptor& effect, std::string_view missing,
                  const std::vector<std::string>& log)
{
    const std::string line = "'" + std::string(effect.ComponentName) +
                             "' is not registered, because its PostProcessEffectDescriptor has no " + std::string(missing) +
                             ".";
    return !Rendering::PostProcessEffectRegistry::Find(effect.Type) && LinesWith(log, line).size() == 1;
}

// The exit code of the child: 0 when the registry refuses the effect without IsOn or DrawnBy and says so, and the
// complete one gets the line on its missing pass.
int RegisterTheEffectOfAProject()
{
    using Registry = Rendering::PostProcessEffectRegistry;
    std::vector<std::string> log;
    const TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
    Rendering::PostProcessEffectDescriptor haze{};
    haze.Type = ECS::GetComponentTypeId<ProjectHazeEffect>();
    haze.ComponentName = "ProjectHazeEffect";
    haze.DisplayName = "Project Haze";
    haze.DrawnBy = {"ProjectHazePass"};
    Registry::Register(haze);
    if (!IsRefusedFor(haze, "IsOn", log))
        return 1;
    haze.DrawnBy = {};
    haze.IsOn = &ProjectHazeIsOn;
    Registry::Register(haze);
    if (!IsRefusedFor(haze, "DrawnBy", log))
        return 2;
    haze.DrawnBy = {"ProjectHazePass"};
    Registry::Register(haze);

    RenderServices services;
    ECS::World world;
    const ECS::EntityHandle volume = world.CreateEntity();
    world.AddComponentImmediate(volume, ProjectHazeEffect{});
    UndrawnEffects effects;
    effects.List(PipelineOf(nlohmann::json::array()), nullptr, services);
    effects.Report(world, volume, services);
    return LinesWith(log, "Project Haze is on, but the render pipeline 'Small' has no pass").size() == 1 ? 0 : 3;
}
#endif
} // namespace

TEST(UndrawnEffects, TheEnginesPipelineHasAPassForEachEffect)
{
    const std::filesystem::path path =
        std::filesystem::path(GE_RENDERER_REPO_ROOT) / "Engine/Assets/RenderPipelines/ForwardPlus.rendergraph";
    std::ifstream file(path);
    ASSERT_TRUE(file.is_open()) << path;
    for (const auto* effect : EffectsWithoutPass(PipelineOf(nlohmann::json::parse(file).at("passes"))))
        ADD_FAILURE() << effect->ComponentName << ": DrawnBy names no pass of ForwardPlus.rendergraph";

    EXPECT_EQ(EffectsWithoutPass(RenderPipelineBlueprint{}).size(),
              GameEngine::Rendering::PostProcessEffectRegistry::AllDescriptors().size());
}

// Values that no pass takes from a volume draw nothing.
TEST(UndrawnEffects, APassDrawsAnEffectWhenItTakesTheValuesOfTheVolume)
{
    EXPECT_TRUE(HasNoPassIn<VignetteEffect>(R"([{"type": "FullscreenShader", "pushConstants": {"vignetteIntensity": 0}}])"));
    EXPECT_FALSE(HasNoPassIn<VignetteEffect>(
        R"([{"type": "FullscreenShader", "ppOverrides": true, "pushConstants": {"vignetteIntensity": 0}}])"));
    EXPECT_FALSE(HasNoPassIn<VignetteEffect>(R"([{"type": "FullscreenShader", "skipWhen": {"vignetteIntensity": 0}}])"));
    // The light meter keeps the exposure in the limits of the effect.
    EXPECT_FALSE(HasNoPassIn<ExposureAdjustmentEffect>(R"([{"type": "AutoExposure"}])"));
}

#if GTEST_HAS_DEATH_TEST
// A child process registers the effect, so the registry of this process keeps the effects of the engine.
TEST(UndrawnEffects, AnEffectOfAProjectSaysWhatDrawsItAndHowToReadItsSwitch)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(std::_Exit(RegisterTheEffectOfAProject()), ::testing::ExitedWithCode(0), "");
}
#endif

TEST(UndrawnEffects, AnEffectThatIsOnSaysOnceForEachPipelineThatNoPassDrawsIt)
{
    Rendering::IDevice* const device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    Testing::ExtractionFastPath::ExtractionHarness harness;
    ASSERT_TRUE(harness.Initialize(device, /*fastPath=*/false));
    ECS::Entity volume = harness.world->Create();
    volume.Set(Transform{});
    volume.Set(PostProcessVolume{});
    volume.Set(VolumetricClouds{});
    HeightFogEffect fog{};
    fog.Enabled = false;
    volume.Set(fog);
    const auto pipeline = nlohmann::json::parse(R"([{"id": "ViewParamsUpload", "type": "ViewParamsUpload"}])");
    std::vector<std::string> log;
    const TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);

    harness.rs.Spine().SetActiveRenderPipelineBlueprint(PipelineOf(pipeline));
    for (int frame = 0; frame < 3; ++frame)
        harness.StepFrame();
    EXPECT_EQ(LinesOnEffects(log), (std::vector<std::string>{kNoCloudPass}));

    fog.Enabled = true;
    volume.Set(fog);
    for (int frame = 0; frame < 3; ++frame)
        harness.StepFrame();
    EXPECT_EQ(LinesOnEffects(log), (std::vector<std::string>{kNoCloudPass, kNoFogPass}));

    capture.Clear();
    harness.rs.Spine().SetActiveRenderPipelineBlueprint(PipelineOf(pipeline));
    for (int frame = 0; frame < 3; ++frame)
        harness.StepFrame();
    EXPECT_EQ(LinesOnEffects(log).size(), 2u);
}

TEST(UndrawnEffects, AMissingPackageAndAWeakDeviceEachSayTheirFix)
{
    bool packageIsMounted = false;
    RenderServices services;
    services.SetPackageAvailabilityQuery([&packageIsMounted](std::string_view name)
                                         { return packageIsMounted || name != "fidelityfx-dof"; });
    const RenderPipelineBlueprint pipeline = PipelineOf(nlohmann::json::parse(R"([
        {"type": "AmbientOcclusion"},
        {"type": "ScreenSpaceReflections"},
        {"type": "FidelityFXDepthOfField"},
        {"type": "FullscreenShader", "ppOverrides": true, "skipWhen": {"chromaticAberrationActive": 0.0},
         "pushConstants": {"chromaticAberrationIntensity": 0.0}}])"));
    ECS::World world;
    const ECS::EntityHandle volume = world.CreateEntity();
    world.AddComponentImmediate(volume, AmbientOcclusionEffect{});
    world.AddComponentImmediate(volume, ScreenSpaceReflectionsEffect{});
    world.AddComponentImmediate(volume, DepthOfFieldEffect{});
    world.AddComponentImmediate(volume, ChromaticAberrationEffect{});
    std::vector<std::string> log;
    const TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
    Rendering::RenderingDeviceCapabilities weak{};
    weak.supportsFilterableFloat32 = false;

    UndrawnEffects effects;
    effects.List(pipeline, &weak, services);
    effects.Report(world, volume, services);
    EXPECT_EQ(LinesOnEffects(log),
              (std::vector<std::string>{WeakDeviceLine("Ambient Occlusion"), WeakDeviceLine("Screen Space Reflections"),
                                        WeakDeviceLine("Depth of Field")}));

    capture.Clear();
    const Rendering::RenderingDeviceCapabilities strong{};
    effects.List(pipeline, &strong, services);
    effects.Report(world, volume, services);
    EXPECT_EQ(LinesOnEffects(log), (std::vector<std::string>{kNoPackage}));

    // A package that is mounted after the pipeline is applied draws its effect.
    capture.Clear();
    effects.List(pipeline, nullptr, services);
    packageIsMounted = true;
    effects.Report(world, volume, services);
    EXPECT_TRUE(LinesOnEffects(log).empty());
}

TEST(UndrawnEffects, APassWithoutItsPictureSaysOnceForEachPipelineWhatToDo)
{
    constexpr const char* kNoPicture =
        "The pass 'Dirt' draws without its picture, because 'Textures/Dirt.png' is not in this project. Add the file, or "
        "correct its path in the render pipeline 'Small', and export an exported game again.";
    RenderServices services;
    const RenderPipelineBlueprint pipeline = PipelineOf(nlohmann::json::array());
    std::vector<std::string> log;
    const TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);

    UndrawnEffects effects;
    effects.List(pipeline, nullptr, services);
    effects.ReportMissingPicture("Dirt", "Textures/Dirt.png");
    {
        const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        effects.ReportMissingPicture("Dirt", "Textures/Dirt.png");
        EXPECT_EQ(allocations.Count(), 0u);
    }
    EXPECT_EQ(LinesWith(log, "its picture"), (std::vector<std::string>{kNoPicture}));

    effects.List(pipeline, nullptr, services);
    effects.ReportMissingPicture("Dirt", "Textures/Dirt.png");
    EXPECT_EQ(LinesWith(log, "its picture"), (std::vector<std::string>{kNoPicture, kNoPicture}));

    // A pipeline that waits for the scripts of its project draws its other passes.
    effects.Clear("Small");
    effects.ReportMissingPicture("Dirt", "Textures/Dirt.png");
    EXPECT_EQ(LinesWith(log, "its picture").size(), 3u);
    EXPECT_EQ(log.back().find("render pipeline ''"), std::string::npos) << log.back();
}

TEST(UndrawnEffects, ALensThatBlursTooLittleToSeeSaysOnceForEachPipelineWhatToDo)
{
    constexpr const char* kSharpLens = "Depth of Field is on, but the lens of the camera blurs too little to see. Lower the "
                                       "aperture number or the field of view of the camera, or set its focus nearer.";
    const auto largestBlur = [](float32 fovY, float32 aperture, float32 focusDistance)
    {
        Components::Camera camera{};
        camera.FovY = fovY;
        camera.Aperture = aperture;
        camera.FocusDistance = focusDistance;
        PostProcessSettings settings;
        ApplyCameraExposure(settings, ToCameraExposure(camera));
        return settings.LargestLensBlur();
    };
    const Components::Camera newCamera{};
    // Thin lens: f = 12 mm / tan(FovY / 2), circle = f^2 / (aperture x (focus - f)), over a sensor of 24 mm.
    EXPECT_NEAR(largestBlur(25.0f, 2.8f, 2.0f), 0.0224f, 0.0001f);
    const float32 blurOfNewCamera = largestBlur(newCamera.FovY, newCamera.Aperture, newCamera.FocusDistance);
    EXPECT_NEAR(blurOfNewCamera, 0.000451f, 0.000002f) << "a thing at 2 m blurs four times more than the horizon";

    RenderServices services;
    const RenderPipelineBlueprint pipeline = PipelineOf(nlohmann::json::array());
    std::vector<std::string> log;
    const TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
    UndrawnEffects effects;
    effects.List(pipeline, nullptr, services);
    effects.ReportLensBlur(largestBlur(60.0f, 2.8f, 10.0f));
    EXPECT_TRUE(LinesOnEffects(log).empty());
    effects.ReportLensBlur(blurOfNewCamera);
    {
        const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        effects.ReportLensBlur(blurOfNewCamera);
        EXPECT_EQ(allocations.Count(), 0u);
    }
    EXPECT_EQ(LinesOnEffects(log), (std::vector<std::string>{kSharpLens}));

    effects.List(pipeline, nullptr, services);
    effects.ReportLensBlur(blurOfNewCamera);
    EXPECT_EQ(LinesOnEffects(log).size(), 2u);
}

TEST(UndrawnEffects, AnEffectThatIsOffIsAskedInEachFrameWithoutMemory)
{
    RenderServices services;
    ECS::World world;
    const ECS::EntityHandle volume = world.CreateEntity();
    VolumetricClouds clouds{};
    clouds.Enabled = false;
    world.AddComponentImmediate(volume, clouds);
    UndrawnEffects effects;
    effects.List(RenderPipelineBlueprint{}, nullptr, services);
    effects.Report(world, volume, services);
    ASSERT_FALSE(effects.IsEmpty());

    const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    effects.Report(world, volume, services);
    EXPECT_EQ(allocations.Count(), 0u);
}
