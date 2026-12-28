#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace GameEngine
{

class EditorDebugServer;

namespace Engine::Renderer
{
enum class GIReferenceMode : uint32_t;
struct GIReferenceAirPoint;
struct GIReferenceReadbackResult;
}  // namespace Engine::Renderer

namespace Rendering
{
struct CameraData;
}  // namespace Rendering

namespace Editor
{

class RenderGraphTickRegistry;

/// Validates a caller-supplied relative path via PathFromUtf8 and confines it inside `captureRoot`.
/// Refuses empty/non-UTF-8 strings, absolute paths, drive letters, backslashes, '.'/'..' segments,
/// reserved Windows names, and extension-only names.
bool ResolveGIReferenceCapturePath(std::string_view rawPath,
                                   const std::filesystem::path& captureRoot,
                                   std::filesystem::path& outResolvedPath,
                                   std::string& outError);

/// Formats the mode string used in gi_reference_status and gi_reference_capture JSON replies.
const char* GIReferenceModeToString(Engine::Renderer::GIReferenceMode mode);

/// Builds the "limits" metadata object written into gi_reference_capture .json files,
/// enumerating every light-transport feature that the reference omits or approximates.
nlohmann::json BuildGIReferenceCaptureLimitsJson(uint32_t maxBounces);

/// Builds the "alphaChannel" metadata object written into gi_reference_capture .json files
/// and debug replies when a .bin linear image is written, documenting its RGBA32F alpha channel.
nlohmann::json BuildGIReferenceAlphaChannelJson();

/// Builds the "terrainDiagnostics" metadata object written into gi_reference_capture .json files,
/// reporting unresolved Form 1 terrain step-cap and back-facing path terminations.
nlohmann::json BuildGIReferenceTerrainDiagnosticsJson(uint32_t stepCapTerminations,
                                                      uint32_t backFacingTerminations);

/// Builds the gi_reference_capture reply and metadata JSON payload from a completed readback,
/// including "alphaChannel" when `linearPath` is a .bin RGBA32F capture.
nlohmann::json BuildGIReferenceCaptureReplyJson(
    const Engine::Renderer::GIReferenceReadbackResult& result,
    const std::vector<Engine::Renderer::GIReferenceAirPoint>& airPoints,
    const Rendering::CameraData& camera,
    uint32_t maxBounces,
    const std::filesystem::path& linearPath,
    const std::filesystem::path& pngPath,
    const std::filesystem::path& metadataPath);

}  // namespace Editor

/// Registers the gi_reference_start/status/capture/stop debug-server commands and hooks
/// per-frame reference path-tracer accumulation into `ticks`.
void RegisterGIReferenceDebugHandlers(EditorDebugServer& server,
                                      Editor::RenderGraphTickRegistry& ticks);

}  // namespace GameEngine
