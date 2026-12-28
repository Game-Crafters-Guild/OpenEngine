#include "DebugServer/GIReference/GIReferenceDebugHandlers.h"

#include "Core/Engine.h"
#include "DebugServer/Capture/ScreenshotUtils.h"
#include "DebugServer/DebugServerReply.h"
#include "DebugServer/EditorDebugServer.h"
#include "ECS/Entity.h"
#include "Editor/CaptureOutputDirectory.h"
#include "Editor/RenderGraphTickRegistry.h"
#include "Engine/Rendering/GIReferencePathTracer.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Image/Encode.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Types/Color.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace GameEngine
{

using json = nlohmann::json;

namespace
{

constexpr int kCapturePollBudget = 600;
constexpr double kCaptureTimeoutSeconds = 15.0;
constexpr uint32_t kMaxImageDimension = 4096u;
constexpr uint32_t kMaxTargetSamples = 65536u;
constexpr uint32_t kMaxSamplesPerFrame = 512u;
constexpr uint32_t kMaxBouncesLimit = 256u;
constexpr uint32_t kMaxTerrainMarchStepsLimit = 4096u;

struct GIReferenceHandlerState
{
    EditorDebugServer* Server = nullptr;
    Editor::RenderGraphTickRegistry* Ticks = nullptr;
    Editor::RenderGraphTickRegistry::Handle TickHandle = Editor::RenderGraphTickRegistry::kInvalidHandle;
    uint64_t LastTickedFrameEpoch = 0u;
    uint64_t SessionId = 0u;
    uint64_t CaptureSequence = 0u;
    bool CaptureInFlight = false;
    Engine::Renderer::GIReferenceMode SessionMode = Engine::Renderer::GIReferenceMode::Full;
    uint32_t SessionMaxBounces = 64u;
    std::vector<Engine::Renderer::GIReferenceAirPoint> SessionAirPoints;
    Rendering::CameraData SessionCamera{};
};

bool TryParseUintParam(const json& params, const char* key, uint32_t minValue, uint32_t maxValue,
                       uint32_t& outValue, std::string& outError)
{
    if (!params.is_object() || !params.contains(key))
        return true;
    const json& field = params[key];
    if (field.is_boolean() || (!field.is_number_integer() && !field.is_number_unsigned()))
    {
        outError = std::string(key) + " must be an integer";
        return false;
    }
    if (field.is_number_integer())
    {
        const int64_t signedVal = field.get<int64_t>();
        if (signedVal < static_cast<int64_t>(minValue) || signedVal > static_cast<int64_t>(maxValue))
        {
            outError = std::string(key) + " must be in [" + std::to_string(minValue) + ", " +
                       std::to_string(maxValue) + "]";
            return false;
        }
        outValue = static_cast<uint32_t>(signedVal);
        return true;
    }
    const uint64_t unsignedVal = field.get<uint64_t>();
    if (unsignedVal < minValue || unsignedVal > maxValue)
    {
        outError = std::string(key) + " must be in [" + std::to_string(minValue) + ", " +
                   std::to_string(maxValue) + "]";
        return false;
    }
    outValue = static_cast<uint32_t>(unsignedVal);
    return true;
}

bool TryParseNonNegativeFloatParam(const json& params, const char* key, float& outValue,
                                   std::string& outError)
{
    if (!params.is_object() || !params.contains(key))
        return true;
    const json& field = params[key];
    if (field.is_boolean() || !field.is_number())
    {
        outError = std::string(key) + " must be a number";
        return false;
    }
    const double val = field.get<double>();
    if (!std::isfinite(val) || val < 0.0)
    {
        outError = std::string(key) + " must be a finite non-negative number";
        return false;
    }
    outValue = static_cast<float>(val);
    return true;
}

bool TryParseMode(std::string_view value, Engine::Renderer::GIReferenceMode& outMode)
{
    using Engine::Renderer::GIReferenceMode;
    if (EqualsIgnoreCase(value, "full"))
    {
        outMode = GIReferenceMode::Full;
        return true;
    }
    if (EqualsIgnoreCase(value, "indirect_diffuse") || EqualsIgnoreCase(value, "indirectdiffuse"))
    {
        outMode = GIReferenceMode::IndirectDiffuse;
        return true;
    }
    if (EqualsIgnoreCase(value, "air_points") || EqualsIgnoreCase(value, "airpoints"))
    {
        outMode = GIReferenceMode::AirPoints;
        return true;
    }
    return false;
}

Engine::Renderer::GIReferencePathTracer* FindOrEnsureTracer(Engine::Renderer::RenderServices& services,
                                                            Rendering::IDevice& device)
{
    Engine::Renderer::SceneAccelerationStructureService* sceneAS =
        services.EnsureSceneAccelerationStructureService();
    auto& tracer = services.EnsureFeature<Engine::Renderer::GIReferencePathTracer>();
    if (!tracer.IsInitialized())
    {
        tracer.Initialize(&device, sceneAS, services.GetGPUScene(),
                          &services.GetMeshGPURegistry(), &services.Materials());
    }
    return &tracer;
}

bool TryReadVec3(const json& obj, const char* key, Mathematics::Vector3& out)
{
    if (!obj.is_object() || !obj.contains(key) || !obj[key].is_array() || obj[key].size() != 3u)
        return false;
    const json& arr = obj[key];
    if (!arr[0].is_number() || !arr[1].is_number() || !arr[2].is_number())
        return false;
    out = Mathematics::Vector3(arr[0].get<float>(), arr[1].get<float>(), arr[2].get<float>());
    return true;
}

bool ParseAirPoints(const json& params, std::vector<Engine::Renderer::GIReferenceAirPoint>& outPoints,
                    std::string& outError)
{
    outPoints.clear();
    if (!params.is_object() || !params.contains("airPoints"))
        return true;
    if (!params["airPoints"].is_array())
    {
        outError = "airPoints must be an array of {position, normal, fullSphere} objects";
        return false;
    }
    for (const json& item : params["airPoints"])
    {
        if (!item.is_object())
        {
            outError = "each airPoints entry must be an object";
            return false;
        }
        Engine::Renderer::GIReferenceAirPoint point{};
        if (!TryReadVec3(item, "position", point.Position) && !TryReadVec3(item, "pos", point.Position))
        {
            outError = "each airPoints entry requires a 3-element position array";
            return false;
        }
        if (!TryReadVec3(item, "normal", point.Normal))
            point.Normal = Mathematics::Vector3(0.0f, 1.0f, 0.0f);
        if (item.contains("fullSphere"))
        {
            if (!item["fullSphere"].is_boolean())
            {
                outError = "airPoints.fullSphere must be a boolean";
                return false;
            }
            point.FullSphere = item["fullSphere"].get<bool>();
        }
        else if (item.contains("fullSphereFlag"))
        {
            if (!item["fullSphereFlag"].is_boolean())
            {
                outError = "airPoints.fullSphereFlag must be a boolean";
                return false;
            }
            point.FullSphere = item["fullSphereFlag"].get<bool>();
        }
        outPoints.push_back(point);
    }
    return true;
}

bool ResolveActiveSceneCamera(const Engine::Renderer::RenderServices& services, uint64_t& outWorldId,
                              Rendering::CameraData& outCamera, uint32_t& outDefaultWidth,
                              uint32_t& outDefaultHeight)
{
    const ECS::World* primaryWorld = EngineCore::GetInstance().GetPrimaryWorld();
    outWorldId = primaryWorld ? primaryWorld->GetWorldId() : 0u;
    outDefaultWidth = 512u;
    outDefaultHeight = 512u;

    const Rendering::ViewDesc* selectedView = nullptr;
    for (const Rendering::ViewDesc& view : services.Views().GetViews())
    {
        if (view.purpose == Rendering::ViewPurpose::EditorScene && view.DrawsWorld())
        {
            selectedView = &view;
            break;
        }
    }
    if (!selectedView)
    {
        for (const Rendering::ViewDesc& view : services.Views().GetViews())
        {
            if (view.DrawsWorld())
            {
                selectedView = &view;
                break;
            }
        }
    }
    if (!selectedView)
        return false;

    if (selectedView->worldId != 0u)
        outWorldId = selectedView->worldId;
    outCamera = services.Views().ResolveCameraData(selectedView->id);
    const uint32_t viewportHeight = services.Views().GetViewWorldViewportHeight(selectedView->id);
    if (viewportHeight > 0u)
    {
        outDefaultHeight = viewportHeight;
        const float projX = std::fabs(outCamera.proj[0][0]);
        const float projY = std::fabs(outCamera.proj[1][1]);
        const float aspect = (projX > 1.0e-5f && projY > 1.0e-5f) ? (projY / projX) : 1.0f;
        const long roundedWidth =
            std::lround(static_cast<double>(viewportHeight) * static_cast<double>(aspect));
        outDefaultWidth = static_cast<uint32_t>(std::max<long>(1L, roundedWidth));
    }
    return true;
}

json DescribeStatus(const Engine::Renderer::GIReferenceStatus& status)
{
    return json{
        {"active", status.Active},
        {"sampleCount", status.SampleCount},
        {"targetSpp", status.TargetSamples},
        {"complete", status.Complete},
        {"mode", Editor::GIReferenceModeToString(status.Mode)},
        {"width", status.Width},
        {"height", status.Height},
        {"airPointCount", status.AirPointCount},
    };
}

bool WriteLinearBinFile(const std::filesystem::path& path, const std::vector<ColorLinear>& pixels)
{
    static_assert(sizeof(ColorLinear) == 4u * sizeof(float), "ColorLinear must pack tightly as 4 floats");
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file.is_open())
        return false;
    file.write(reinterpret_cast<const char*>(pixels.data()),
               static_cast<std::streamsize>(pixels.size() * sizeof(ColorLinear)));
    return file.good();
}

bool WriteLinearPfmFile(const std::filesystem::path& path, const std::vector<ColorLinear>& pixels,
                        uint32_t width, uint32_t height)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file.is_open())
        return false;
    // Standard Portable FloatMap (PF): little-endian (-1.0), RGB float32 rows bottom-to-top.
    const std::string header = "PF\n" + std::to_string(width) + " " + std::to_string(height) + "\n-1.0\n";
    file.write(header.data(), static_cast<std::streamsize>(header.size()));
    std::vector<float> row(static_cast<size_t>(width) * 3u);
    for (uint32_t y = height; y-- > 0u;)
    {
        const size_t rowBase = static_cast<size_t>(y) * static_cast<size_t>(width);
        for (uint32_t x = 0u; x < width; ++x)
        {
            const ColorLinear& pixel = pixels[rowBase + x];
            row[static_cast<size_t>(x) * 3u + 0u] = pixel.r;
            row[static_cast<size_t>(x) * 3u + 1u] = pixel.g;
            row[static_cast<size_t>(x) * 3u + 2u] = pixel.b;
        }
        file.write(reinterpret_cast<const char*>(row.data()),
                   static_cast<std::streamsize>(row.size() * sizeof(float)));
    }
    return file.good();
}

bool WriteTonemappedPng(const std::filesystem::path& path, const std::vector<ColorLinear>& pixels,
                        uint32_t width, uint32_t height)
{
    std::vector<ColorLinear> tonemapped(pixels.size());
    for (size_t i = 0u; i < pixels.size(); ++i)
    {
        const float r = std::isfinite(pixels[i].r) ? std::max(pixels[i].r, 0.0f) : 0.0f;
        const float g = std::isfinite(pixels[i].g) ? std::max(pixels[i].g, 0.0f) : 0.0f;
        const float b = std::isfinite(pixels[i].b) ? std::max(pixels[i].b, 0.0f) : 0.0f;
        tonemapped[i] = ColorLinear(r / (1.0f + r), g / (1.0f + g), b / (1.0f + b), 1.0f);
    }
    const std::vector<uint8_t> rgba = Editor::ConvertToRGBA8(
        tonemapped.data(), width, height, Rendering::TextureFormat::R32G32B32A32_FLOAT,
        0.0f, 0.0f, /*srgbEncode=*/true, /*dither=*/true, /*deband=*/false);
    return Image::WritePngFile(path, rgba, width, height);
}

void TickTracerForFrame(const std::shared_ptr<GIReferenceHandlerState>& state,
                        Rendering::RenderGraph::RGFrame& frame)
{
    Engine::Renderer::RenderServices* services = EngineCore::GetInstance().GetRenderServices();
    if (!services)
        return;
    auto* tracer = services->GetFeature<Engine::Renderer::GIReferencePathTracer>();
    if (!tracer || !tracer->IsActive())
        return;

    const uint64_t frameEpoch = services->Spine().WorldFrameEpoch();
    if (frameEpoch == state->LastTickedFrameEpoch)
        return;
    state->LastTickedFrameEpoch = frameEpoch;

    Engine::Renderer::SceneAccelerationStructureService* sceneAS =
        services->EnsureSceneAccelerationStructureService();
    const bool anyBlasBecameReady = sceneAS ? sceneAS->BlasBecameReadyThisFrame() : false;
    tracer->TickAccumulate(frame, *services, anyBlasBecameReady);
}

void ReleaseTracerForShutdown(const std::shared_ptr<GIReferenceHandlerState>& state)
{
    state->TickHandle = Editor::RenderGraphTickRegistry::kInvalidHandle;
    ++state->SessionId;
    state->CaptureInFlight = false;
    Engine::Renderer::RenderServices* services = EngineCore::GetInstance().GetRenderServices();
    if (!services)
        return;
    if (auto* tracer = services->GetFeature<Engine::Renderer::GIReferencePathTracer>())
        tracer->StopSession();
}

void EnsureTickRegistered(const std::shared_ptr<GIReferenceHandlerState>& state)
{
    if (!state->Ticks || state->TickHandle != Editor::RenderGraphTickRegistry::kInvalidHandle)
        return;
    state->TickHandle = state->Ticks->Register(
        [state](uint64_t /*windowId*/, UIManager* /*ui*/, Rendering::RenderGraph::RGFrame& frame)
        { TickTracerForFrame(state, frame); },
        [state]() { ReleaseTracerForShutdown(state); });
}

void UnregisterTick(const std::shared_ptr<GIReferenceHandlerState>& state)
{
    if (!state->Ticks || state->TickHandle == Editor::RenderGraphTickRegistry::kInvalidHandle)
        return;
    state->Ticks->Unregister(state->TickHandle);
    state->TickHandle = Editor::RenderGraphTickRegistry::kInvalidHandle;
}

json HandleStart(const std::shared_ptr<GIReferenceHandlerState>& state,
                 const EditorDebugServer::RequestContext& ctx)
{
    Engine::Renderer::RenderServices* services = EngineCore::GetInstance().GetRenderServices();
    Rendering::IDevice* device = services ? services->GetDevice() : nullptr;
    if (!services || !device)
        return Editor::RefuseRequest("No renderer available for GI reference path tracing");
    if (!device->GetCapabilities().supportsRayQuery ||
        device->GetAccelerationStructureBackend() == nullptr)
    {
        return Editor::RefuseRequest(
            "GI reference needs a GPU with Vulkan ray query (VK_KHR_ray_query) or Metal ray "
            "tracing; start the Editor on such a device.");
    }

    const json& params = ctx.params;
    if (!params.is_null() && !params.is_object())
        return Editor::RefuseRequest("gi_reference_start params must be a JSON object");

    Engine::Renderer::GIReferenceSessionConfig config{};
    if (params.is_object() && params.contains("mode"))
    {
        if (!params["mode"].is_string())
            return Editor::RefuseRequest("mode must be a string (\"full\", \"indirect_diffuse\", or \"air_points\")");
        if (!TryParseMode(params["mode"].get<std::string>(), config.Mode))
            return Editor::RefuseRequest("mode must be \"full\", \"indirect_diffuse\", or \"air_points\"");
    }

    std::string paramError;
    if (!ParseAirPoints(params, config.AirPoints, paramError))
        return Editor::RefuseRequest(paramError);
    if (config.Mode == Engine::Renderer::GIReferenceMode::AirPoints && config.AirPoints.empty())
        return Editor::RefuseRequest("air_points mode requires at least one airPoints entry");

    uint32_t defaultWidth = 512u;
    uint32_t defaultHeight = 512u;
    const bool haveCamera = ResolveActiveSceneCamera(*services, config.WorldId, config.Camera,
                                                     defaultWidth, defaultHeight);
    if (!haveCamera && config.Mode != Engine::Renderer::GIReferenceMode::AirPoints)
        return Editor::RefuseRequest("No active Scene View camera available to snapshot");

    config.Width = std::clamp(defaultWidth, 1u, kMaxImageDimension);
    config.Height = std::clamp(defaultHeight, 1u, kMaxImageDimension);
    config.TargetSamples = 256u;
    config.SamplesPerFrame = 4u;
    config.MaxBounces = 64u;
    config.RussianRouletteStartBounce = 3u;
    config.SeedSalt = 1u;
    config.SkyIntensityScale = 1.0f;

    if (!TryParseUintParam(params, "width", 1u, kMaxImageDimension, config.Width, paramError) ||
        !TryParseUintParam(params, "height", 1u, kMaxImageDimension, config.Height, paramError) ||
        !TryParseUintParam(params, "targetSpp", 1u, kMaxTargetSamples, config.TargetSamples, paramError) ||
        !TryParseUintParam(params, "targetSamples", 1u, kMaxTargetSamples, config.TargetSamples, paramError) ||
        !TryParseUintParam(params, "samplesPerFrame", 1u, kMaxSamplesPerFrame, config.SamplesPerFrame, paramError) ||
        !TryParseUintParam(params, "maxBounces", 1u, kMaxBouncesLimit, config.MaxBounces, paramError) ||
        !TryParseUintParam(params, "rrStartBounce", 0u, kMaxBouncesLimit, config.RussianRouletteStartBounce,
                           paramError) ||
        !TryParseUintParam(params, "seedSalt", 0u, UINT32_MAX, config.SeedSalt, paramError) ||
        !TryParseUintParam(params, "terrainMaxMarchSteps", 1u, kMaxTerrainMarchStepsLimit,
                           config.TerrainMaxMarchSteps, paramError) ||
        !TryParseNonNegativeFloatParam(params, "skyIntensityScale", config.SkyIntensityScale, paramError))
    {
        return Editor::RefuseRequest(paramError);
    }

    if (!Engine::Renderer::GIReferencePathTracer::ValidateOutdoorOriginDistance(*services, config, paramError))
        return Editor::RefuseRequest(paramError);

    Engine::Renderer::GIReferencePathTracer* tracer = FindOrEnsureTracer(*services, *device);
    if (!tracer || !tracer->StartSession(config))
        return Editor::RefuseRequest("Failed to start GI reference path-tracing session");

    ++state->SessionId;
    state->CaptureInFlight = false;
    state->SessionMode = config.Mode;
    state->SessionMaxBounces = config.MaxBounces;
    state->SessionAirPoints = config.AirPoints;
    state->SessionCamera = config.Camera;
    state->LastTickedFrameEpoch = 0u;
    EnsureTickRegistered(state);
    return DescribeStatus(tracer->GetStatus());
}

json HandleStatus(const EditorDebugServer::RequestContext&)
{
    Engine::Renderer::RenderServices* services = EngineCore::GetInstance().GetRenderServices();
    const auto* tracer =
        services ? services->GetFeature<Engine::Renderer::GIReferencePathTracer>() : nullptr;
    if (!tracer)
        return DescribeStatus(Engine::Renderer::GIReferenceStatus{});
    return DescribeStatus(tracer->GetStatus());
}

json HandleStop(const std::shared_ptr<GIReferenceHandlerState>& state,
                const EditorDebugServer::RequestContext&)
{
    Engine::Renderer::RenderServices* services = EngineCore::GetInstance().GetRenderServices();
    if (auto* tracer =
            services ? services->GetFeature<Engine::Renderer::GIReferencePathTracer>() : nullptr)
    {
        tracer->StopSession();
    }
    UnregisterTick(state);
    ++state->SessionId;
    state->CaptureInFlight = false;
    state->SessionAirPoints.clear();
    return json{{"stopped", true}, {"active", false}};
}

json FinalizeCaptureFiles(const std::shared_ptr<GIReferenceHandlerState>& state,
                          const Engine::Renderer::GIReferenceReadbackResult& result,
                          const std::filesystem::path& basePath, const std::string& requestedFormat,
                          bool writePng)
{
    const bool hasImage = !result.Pixels.empty() && result.Width > 0u && result.Height > 0u;
    std::filesystem::path linearPath;
    std::filesystem::path pngPath;
    std::filesystem::path metadataPath;

    if (!basePath.empty())
    {
        std::filesystem::path stemPath = basePath;
        const std::string ext = LowerCaseExtension(basePath);
        if (ext == ".pfm" || ext == ".bin" || ext == ".png" || ext == ".json")
            stemPath.replace_extension();

        std::error_code ec;
        if (stemPath.has_parent_path())
        {
            std::filesystem::create_directories(stemPath.parent_path(), ec);
            if (ec)
            {
                return Editor::RefuseRequest("Failed to create output directory " +
                                             PathToUtf8(stemPath.parent_path()) + ": " + ec.message());
            }
        }

        if (hasImage)
        {
            const bool writeBin = (ext == ".bin") || EqualsIgnoreCase(requestedFormat, "bin");
            linearPath = stemPath;
            linearPath += writeBin ? ".bin" : ".pfm";
            const bool wroteLinear = writeBin
                                         ? WriteLinearBinFile(linearPath, result.Pixels)
                                         : WriteLinearPfmFile(linearPath, result.Pixels,
                                                              result.Width, result.Height);
            if (!wroteLinear)
                return Editor::RefuseRequest("Failed to write linear float capture to " +
                                             PathToUtf8(linearPath));

            if (writePng)
            {
                pngPath = stemPath;
                pngPath += ".png";
                if (!WriteTonemappedPng(pngPath, result.Pixels, result.Width, result.Height))
                    return Editor::RefuseRequest("Failed to write tonemapped PNG to " +
                                                 PathToUtf8(pngPath));
            }
        }
        metadataPath = stemPath;
        metadataPath += ".json";
    }

    json reply = Editor::BuildGIReferenceCaptureReplyJson(
        result, state->SessionAirPoints, state->SessionCamera, state->SessionMaxBounces,
        linearPath, pngPath, metadataPath);
    if (!metadataPath.empty())
    {
        std::ofstream metaFile(metadataPath, std::ios::binary | std::ios::trunc);
        if (!metaFile.is_open())
            return Editor::RefuseRequest("Failed to open metadata JSON for writing: " +
                                         PathToUtf8(metadataPath));
        metaFile << reply.dump(2);
        metaFile.flush();
        if (!metaFile.good())
            return Editor::RefuseRequest("Failed to write metadata JSON: " + PathToUtf8(metadataPath));
    }
    return reply;
}

json HandleCapture(const std::shared_ptr<GIReferenceHandlerState>& state,
                   const EditorDebugServer::RequestContext& ctx)
{
    Engine::Renderer::RenderServices* services = EngineCore::GetInstance().GetRenderServices();
    auto* tracer =
        services ? services->GetFeature<Engine::Renderer::GIReferencePathTracer>() : nullptr;
    if (!tracer || !tracer->IsActive())
        return Editor::RefuseRequest("No active GI reference session; call gi_reference_start first");
    if (!tracer->GetLastError().empty())
        return Editor::RefuseRequest(tracer->GetLastError());
    {
        Engine::Renderer::GIReferenceSessionConfig checkConfig{};
        checkConfig.Mode = state->SessionMode;
        checkConfig.Camera = state->SessionCamera;
        checkConfig.AirPoints = state->SessionAirPoints;
        std::string distanceError;
        if (!Engine::Renderer::GIReferencePathTracer::ValidateOutdoorOriginDistance(
                *services, checkConfig, distanceError))
        {
            return Editor::RefuseRequest(distanceError);
        }
    }
    if (state->CaptureInFlight)
        return Editor::RefuseRequest("A GI reference capture readback is already in flight");

    const json& params = ctx.params;
    if (!params.is_null() && !params.is_object())
        return Editor::RefuseRequest("gi_reference_capture params must be a JSON object");

    std::string format = "pfm";
    if (params.is_object() && params.contains("format"))
    {
        if (!params["format"].is_string())
            return Editor::RefuseRequest("format must be a string (\"pfm\" or \"bin\")");
        format = params["format"].get<std::string>();
        if (!EqualsIgnoreCase(format, "pfm") && !EqualsIgnoreCase(format, "bin"))
            return Editor::RefuseRequest("format must be \"pfm\" or \"bin\"");
    }

    bool writePng = true;
    if (params.is_object() && params.contains("writePng"))
    {
        if (!params["writePng"].is_boolean())
            return Editor::RefuseRequest("writePng must be a boolean");
        writePng = params["writePng"].get<bool>();
    }

    std::filesystem::path basePath;
    bool hasExplicitPath = false;
    if (params.is_object() && (params.contains("outputPath") || params.contains("path")))
    {
        const char* pathKey = params.contains("outputPath") ? "outputPath" : "path";
        if (!params[pathKey].is_string())
            return Editor::RefuseRequest(std::string(pathKey) + " must be a string");
        std::string pathError;
        if (!Editor::ResolveGIReferenceCapturePath(params[pathKey].get<std::string>(),
                                                   Editor::CaptureOutputDirectory(), basePath, pathError))
        {
            return Editor::RefuseRequest(pathError);
        }
        hasExplicitPath = true;
    }

    const Engine::Renderer::GIReferenceStatus status = tracer->GetStatus();
    const uint64_t expectedSessionId = state->SessionId;
    const uint64_t captureSeq = ++state->CaptureSequence;
    if (!hasExplicitPath && status.Mode != Engine::Renderer::GIReferenceMode::AirPoints)
    {
        basePath = Editor::CaptureOutputDirectory() /
                   PathFromUtf8("gi_reference_" + std::to_string(expectedSessionId) + "_" +
                                std::to_string(captureSeq));
    }

    if (!tracer->RequestReadback())
    {
        return Editor::RefuseRequest(
            "The previous GI reference capture is still reading back from the GPU; retry in a moment, "
            "or call gi_reference_stop and start again.");
    }

    state->CaptureInFlight = true;
    const auto startTime = std::chrono::steady_clock::now();
    state->Server->EnqueueDeferredResponse(
        ctx.id,
        [state, expectedSessionId, basePath, format, writePng, startTime,
         polls = 0](json& outReply) mutable -> bool
        {
            if (state->SessionId != expectedSessionId)
            {
                outReply = Editor::RefuseRequest("GI reference session changed before readback completed");
                return true;
            }
            Engine::Renderer::RenderServices* liveServices = EngineCore::GetInstance().GetRenderServices();
            auto* liveTracer =
                liveServices ? liveServices->GetFeature<Engine::Renderer::GIReferencePathTracer>() : nullptr;
            if (!liveTracer || !liveTracer->IsActive())
            {
                state->CaptureInFlight = false;
                outReply = Editor::RefuseRequest("GI reference session stopped before readback completed");
                return true;
            }
            Engine::Renderer::GIReferenceReadbackResult readback{};
            if (liveTracer->TryConsumeReadback(readback))
            {
                state->CaptureInFlight = false;
                outReply = FinalizeCaptureFiles(state, readback, basePath, format, writePng);
                return true;
            }
            const double elapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime).count();
            if (elapsed >= kCaptureTimeoutSeconds || ++polls >= kCapturePollBudget)
            {
                state->CaptureInFlight = false;
                outReply = Editor::RefuseRequest("Timed out waiting for GI reference GPU readback");
                return true;
            }
            return false;
        },
        kCapturePollBudget + 1);
    return EditorDebugServer::DeferredMarker();
}

}  // namespace

void RegisterGIReferenceDebugHandlers(EditorDebugServer& server,
                                      Editor::RenderGraphTickRegistry& ticks)
{
    auto state = std::make_shared<GIReferenceHandlerState>();
    state->Server = &server;
    state->Ticks = &ticks;

    // gi_reference_start — starts a progressive hardware ray-query GI reference session snapshotting
    // the active Scene View camera. Params: mode ("full"/"indirect_diffuse"/"air_points"), width,
    // height, targetSpp/targetSamples, samplesPerFrame, maxBounces, rrStartBounce, seedSalt, skyIntensityScale, airPoints.
    server.RegisterHandler("gi_reference_start",
                           [state](const EditorDebugServer::RequestContext& ctx)
                           { return HandleStart(state, ctx); });

    // gi_reference_status — returns the active state, sampleCount, targetSpp, complete flag,
    // mode, image dimensions, and airPointCount of the current GI reference session.
    server.RegisterHandler("gi_reference_status", &HandleStatus);

    // gi_reference_capture — triggers a lazy GPU readback of the accumulated GI reference target
    // and writes linear float (.pfm or .bin), optional tonemapped .png, and .json metadata
    // (including model limits) strictly under the Editor's capture output directory.
    server.RegisterHandler("gi_reference_capture",
                           [state](const EditorDebugServer::RequestContext& ctx)
                           { return HandleCapture(state, ctx); });

    // gi_reference_stop — stops the active GI reference session, unregisters its per-frame tick,
    // and releases the TLAS channel and readback buffer immediately.
    server.RegisterHandler("gi_reference_stop",
                           [state](const EditorDebugServer::RequestContext& ctx)
                           { return HandleStop(state, ctx); });
}

}  // namespace GameEngine
