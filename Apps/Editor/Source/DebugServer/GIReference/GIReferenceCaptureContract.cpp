#include "DebugServer/GIReference/GIReferenceDebugHandlers.h"

#include "Engine/Rendering/GIReferencePathTracer.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Serialization/JsonMath.h"
#include "Types/Color.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace GameEngine::Editor
{

bool ResolveGIReferenceCapturePath(std::string_view rawPath,
                                   const std::filesystem::path& captureRoot,
                                   std::filesystem::path& outResolvedPath,
                                   std::string& outError)
{
    if (captureRoot.empty())
    {
        outError = "Capture output directory is unavailable";
        return false;
    }
    if (rawPath.empty())
    {
        outError = "outputPath must not be empty; pass a filename or relative subpath under the capture output directory";
        return false;
    }
    if (!IsValidUtf8(rawPath))
    {
        outError = "outputPath must be valid UTF-8";
        return false;
    }
    if (rawPath.front() == '/' || rawPath.front() == kWindowsPathSeparator ||
        rawPath.find(':') != std::string_view::npos)
    {
        outError = "outputPath must be a relative filename or subpath under the capture output directory (absolute paths and drive letters are refused)";
        return false;
    }
    if (rawPath.back() == '/' || rawPath.back() == kWindowsPathSeparator)
    {
        outError = "outputPath must name a file, not a directory";
        return false;
    }
    if (!IsContainedRelativePath(rawPath))
    {
        outError = "outputPath must be a safe '/'-separated relative path under the capture output directory (no '..', '.', backslashes, reserved names, or invalid filename characters)";
        return false;
    }

    const std::filesystem::path relative = PathFromUtf8(rawPath);
    const std::filesystem::path filename = relative.filename();
    const std::string filenameUtf8 = PathToUtf8(filename);
    if (filenameUtf8.empty() || filenameUtf8.front() == '.')
    {
        outError = "outputPath must contain a non-empty filename stem";
        return false;
    }
    std::filesystem::path stem = filename;
    const std::string ext = LowerCaseExtension(filename);
    if (ext == ".pfm" || ext == ".bin" || ext == ".png" || ext == ".json")
        stem.replace_extension();
    if (stem.empty() || stem == "." || stem == "..")
    {
        outError = "outputPath must contain a non-empty filename stem";
        return false;
    }

    const std::filesystem::path normalizedRoot = NormalizeDirectory(captureRoot);
    const std::filesystem::path candidate = normalizedRoot / relative;
    if (RelativePathUnderRoot(candidate, normalizedRoot).empty())
    {
        outError = "outputPath escapes the capture output directory";
        return false;
    }

    outResolvedPath = candidate;
    return true;
}

const char* GIReferenceModeToString(Engine::Renderer::GIReferenceMode mode)
{
    using Engine::Renderer::GIReferenceMode;
    switch (mode)
    {
    case GIReferenceMode::Full: return "full";
    case GIReferenceMode::IndirectDiffuse: return "indirect_diffuse";
    case GIReferenceMode::AirPoints: return "air_points";
    }
    return "full";
}

nlohmann::json BuildGIReferenceCaptureLimitsJson(uint32_t maxBounces)
{
    const uint32_t clampedBounces = std::max(maxBounces, 1u);
    return nlohmann::json{
        {"estimator", "Unbiased for the modeled Lambertian + emissive + analytic-NEE transport, up to maxBounces"},
        {"maxBounces", clampedBounces},
        {"truncationAtAlbedo095", std::pow(0.95, static_cast<double>(clampedBounces))},
        {"notModeledOrApproximated",
         nlohmann::json::array({
             "transmission: glass and blend materials are treated as opaque diffuse walls",
             "metals: diffuse albedo is baseColor * (1 - metalness), so metals absorb all light",
             "specular_and_clear_coat: mesh specular and clear coat lobes are omitted (water uses analytic Fresnel reflection)",
             "normal_maps: ignored (flat per-triangle geometric normals and terrain bilinear normals)",
             "material_map_atlas: albedo/emissive/metallic/cutout maps sample DDGIMaterialMapAtlas at 64x64 mip 0 with a tiered up-to-768-layer ceiling (excess materials fall back to a 4-byte mean diffuse color) and obey GE_DDGI_ALBEDO_MAPS, GE_DDGI_EMISSIVE_MAPS, and GE_DDGI_METALLIC_MAPS",
             "terrain_and_water: planar terrain and unedited spherical planets trace the Form 1 height clipmap (1 m base texel, 32.8 km reach; spherical planets hand off above 32 km altitude and an edited or sculpted spherical planet traces no ground while water still traces) and water traces calm opaque analytic planes (Fresnel F0 = 0.02 + diffuse base color; submerged beds are occluded); wave displacement is not modeled",
             "terrain_clipmap_extent: terrain exists only inside the outermost clipmap level around the camera; rays beyond it see sky",
             "water_mirror_sun: the water mirror branch sees the sun only through the sky radiance cube and NEE does not sample mirrors, so specular sun glints and reflected sun caustics depend on sky-cube sun content",
             "water_diffuse_fresnel: the water diffuse lobe applies view-side Fresnel only ((1 - F_in) * albedo, non-reciprocal)",
             "large_world_origin_limit: outdoor terrain and water captures are limited to within 128 km of the world origin (anchor-relative reference tracing is a follow-up)",
             "terrain_form1_vs_form2: the reference marches the Form 1 terrain height clipmap while hardware probes trace Form 2 terrain triangles, so terrain comparisons between the two also measure that geometric difference",
             "engine_light_falloff_and_area_convention: uses engine GE_DDGILocalLightAttenuation (max(dist, 1.0) clamp and range window) and two-sided sphere/cylinder area convention without emitter cosine",
             "max_bounces_truncation: paths terminate at maxBounces (default 64, losing ~3.7% energy at albedo 0.95)",
         })},
    };
}

nlohmann::json BuildGIReferenceAlphaChannelJson()
{
    return nlohmann::json{
        {"content", "signed_primary_hit_distance"},
        {"units", "meters"},
        {"storage", "bin_rgba32f"},
        {"sample", "un-jittered pixel center"},
        {"positive", "primary surface hit distance in meters"},
        {"zero", "sky miss or non-finite distance"},
        {"negative",
         "Form 1 terrain march terminated at step limit (absolute value is distance marched in meters)"},
    };
}

nlohmann::json BuildGIReferenceTerrainDiagnosticsJson(uint32_t stepCapTerminations,
                                                      uint32_t backFacingTerminations)
{
    return nlohmann::json{
        {"stepCapTerminations", stepCapTerminations},
        {"backFacingTerminations", backFacingTerminations},
        {"resolved", stepCapTerminations == 0u && backFacingTerminations == 0u},
    };
}

nlohmann::json BuildGIReferenceCaptureReplyJson(
    const Engine::Renderer::GIReferenceReadbackResult& result,
    const std::vector<Engine::Renderer::GIReferenceAirPoint>& airPoints,
    const Rendering::CameraData& camera,
    uint32_t maxBounces,
    const std::filesystem::path& linearPath,
    const std::filesystem::path& pngPath,
    const std::filesystem::path& metadataPath)
{
    nlohmann::json airPointsJson = nlohmann::json::array();
    for (size_t i = 0u; i < result.AirPointIrradiance.size(); ++i)
    {
        const ColorLinear& irr = result.AirPointIrradiance[i];
        nlohmann::json entry{{"irradiance", nlohmann::json::array({irr.r, irr.g, irr.b})}};
        if (i < airPoints.size())
        {
            entry["position"] = Serialization::ToJson(airPoints[i].Position);
            entry["normal"] = Serialization::ToJson(airPoints[i].Normal);
            entry["fullSphere"] = airPoints[i].FullSphere;
        }
        airPointsJson.push_back(std::move(entry));
    }

    const Mathematics::Matrix4x4 invViewProj = Mathematics::Inverse(camera.viewProj);
    nlohmann::json invMatrixJson = nlohmann::json::array();
    const float* invData = invViewProj.Data();
    for (int i = 0; i < 16; ++i)
        invMatrixJson.push_back(invData[i]);

    const char* units =
        (result.Mode == Engine::Renderer::GIReferenceMode::Full) ? "radiance" : "irradiance";
    nlohmann::json reply{
        {"mode", GIReferenceModeToString(result.Mode)},
        {"units", units},
        {"width", result.Width},
        {"height", result.Height},
        {"sampleCount", result.SampleCount},
        {"meanLuminance", result.MeanLuminance},
        {"airPoints", std::move(airPointsJson)},
        {"cameraPos", Serialization::ToJson(Mathematics::Vector3(camera.cameraPos.x,
                                                                 camera.cameraPos.y,
                                                                 camera.cameraPos.z))},
        {"invViewProj", std::move(invMatrixJson)},
        {"terrainDiagnostics",
         BuildGIReferenceTerrainDiagnosticsJson(result.TerrainStepCapTerminations,
                                                result.TerrainBackFacingTerminations)},
        {"limits", BuildGIReferenceCaptureLimitsJson(maxBounces)},
    };
    if (!linearPath.empty())
    {
        reply["linearPath"] = PathToUtf8(linearPath);
        if (LowerCaseExtension(linearPath) == ".bin")
            reply["alphaChannel"] = BuildGIReferenceAlphaChannelJson();
    }
    if (!pngPath.empty())
        reply["pngPath"] = PathToUtf8(pngPath);
    if (!metadataPath.empty())
        reply["metadataPath"] = PathToUtf8(metadataPath);
    return reply;
}

}  // namespace GameEngine::Editor
