#include "DebugServer/RenderedViewReport.h"

#include "DebugServer/DebugServerReply.h"
#include "Engine/Rendering/CameraUtils.h"
#include "Engine/Rendering/Exposure.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Mathematics/Angle.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Core/DeviceFormatting.h"
#include "Rendering/Core/IndirectSlotStats.h"
#include "SceneView/SceneViewCameraPose.h"

#include <cmath>
#include <utility>

namespace GameEngine::Editor
{
namespace
{

// Both builders produce strictly positive diagonal scales: cot(fovY/2) for a
// FOV in (0, pi), and 2/(right-left), 2/(top-bottom) for a non-inverted ortho
// box. A negative one is a matrix this code cannot describe, and the arctangent
// would answer with a negative angle — a number, wrong, and indistinguishable
// from a real reading. Absence, not a guess.
bool UsableScale(float v)
{
    return std::isfinite(v) && v > 1e-6f;
}

// 2 * atan(1 / cot(half)) in degrees. Both angles fall straight out of the
// matrix this way: the vertical from m11, the horizontal from m00 — deriving
// the horizontal from the vertical and the aspect instead would multiply two
// recovered quantities and their error.
float FullAngleDegFromCotHalf(float cotHalfAngle)
{
    return Mathematics::ToDegrees(2.0f * std::atan(1.0f / cotHalfAngle));
}

} // namespace

nlohmann::json DescribeSceneViewPose(const SceneViewCameraPose& pose)
{
    return {{"position", {pose.Position.X, pose.Position.Y, pose.Position.Z}},
            {"yawDeg", pose.YawDeg},
            {"pitchDeg", pose.PitchDeg},
            {"distance", pose.Distance},
            {"is2D", pose.Is2D}};
}

void ReadSceneViewPoseParams(const nlohmann::json& params, SceneViewCameraPose& pose)
{
    if (params.contains("position") && params["position"].is_array() && params["position"].size() >= 3)
    {
        const nlohmann::json& position = params["position"];
        pose.Position = Mathematics::WorldPosition{position[0].get<double>(), position[1].get<double>(),
                                                   position[2].get<double>()};
    }
    if (params.contains("yawDeg"))
        pose.YawDeg = params["yawDeg"].get<float>();
    if (params.contains("pitchDeg"))
        pose.PitchDeg = params["pitchDeg"].get<float>();
    if (params.contains("distance"))
        pose.Distance = params["distance"].get<float>();
}

nlohmann::json DescribeCameraProjection(const Mathematics::Matrix4x4& proj,
                                        std::uint32_t viewportWidthPx,
                                        std::uint32_t viewportHeightPx)
{
    using nlohmann::json;

    const float scaleX = proj[0][0]; // perspective: cot(fovY/2) / aspect   ortho: 2/(right-left)
    const float scaleY = proj[1][1]; // perspective: cot(fovY/2)            ortho: 2/(top-bottom)
    if (!UsableScale(scaleX) || !UsableScale(scaleY))
        return json(nullptr);

    // Both projections scale X by width and Y by height, so the ratio of the
    // two diagonal terms is the aspect in both cases.
    const float aspect = scaleY / scaleX;

    json out{
        {"aspect", aspect},
        {"viewportWidthPx", viewportWidthPx},
        {"viewportHeightPx", viewportHeightPx}
    };

    if (Engine::Renderer::IsOrthographicProjectionLH_ZO(proj))
    {
        out["type"] = "orthographic";
        out["orthoHeight"] = 2.0f / scaleY;
        return out;
    }

    out["type"] = "perspective";
    out["fovVerticalDeg"] = FullAngleDegFromCotHalf(scaleY);
    out["fovHorizontalDeg"] = FullAngleDegFromCotHalf(scaleX);
    return out;
}

nlohmann::json DescribeGameViewCamera(const Rendering::CameraData& camera,
                                      Components::ExposureMode mode,
                                      Components::ExposureMeter meter,
                                      std::uint32_t viewportWidthPx,
                                      std::uint32_t viewportHeightPx)
{
    // The rotation comes from the relative view and the translation from the exact eye: the full-world view
    // holds the eye in 32 bits, which far from the origin is centimeters off.
    const Mathematics::WorldPosition eye = Engine::Renderer::CameraEye(camera);
    const auto world = Mathematics::Inverse(camera.viewRel);
    auto transform = nlohmann::json::array();
    for (int index = 0; index < 12; ++index)
        transform.push_back(world.Data()[index]);
    transform.push_back(eye.X);
    transform.push_back(eye.Y);
    transform.push_back(eye.Z);
    transform.push_back(world.Data()[15]);
    const char* modeName = "unknown";
    switch (mode)
    {
    case Components::ExposureMode::Fixed: modeName = "fixed"; break;
    case Components::ExposureMode::Manual: modeName = "manual"; break;
    case Components::ExposureMode::Physical: modeName = "physical"; break;
    case Components::ExposureMode::Auto: modeName = "auto"; break;
    }
    nlohmann::json meterName = nullptr;
    if (mode == Components::ExposureMode::Auto)
        meterName = meter == Components::ExposureMeter::Lights ? "lights" : "picture";
    return {{"position", {eye.X, eye.Y, eye.Z}},
            {"worldTransform", std::move(transform)},
            {"projection", DescribeCameraProjection(camera.proj, viewportWidthPx, viewportHeightPx)},
            {"exposure", {{"mode", modeName}, {"meter", std::move(meterName)}, {"metered", nullptr}}}};
}

nlohmann::json DescribeMeteredExposure(float linearScale, std::uint64_t frameIndex)
{
    if (!std::isfinite(linearScale) || linearScale <= 0.0f)
        return nullptr;
    return {{"linearScale", linearScale},
            {"ev100", Rendering::LinearExposureToEv(linearScale)},
            {"frameIndex", frameIndex}};
}

nlohmann::json DescribeEnvironmentSource(const Engine::Renderer::EnvironmentSourceIdentity& identity)
{
    using Engine::Renderer::EnvironmentSourceKind;
    switch (identity.Kind)
    {
    case EnvironmentSourceKind::ReflectionProbe:
        return {{"source", "probe"},
                {"probeEntity", EntityJson(identity.ProbeEntity)},
                {"probeWorld", identity.ProbeWorldId}};
    case EnvironmentSourceKind::Sky: return {{"source", "sky"}};
    case EnvironmentSourceKind::None: break;
    }
    return {{"source", "none"}};
}

nlohmann::json DescribeBufferResidency(const Rendering::IDevice::MemoryResidencyReport& report)
{
    nlohmann::json heaps = nlohmann::json::array();
    for (size_t index = 0; index < report.heaps.size(); ++index)
    {
        const Rendering::IDevice::MemoryHeapUse& heap = report.heaps[index];
        heaps.push_back({{"index", index},
                         {"sizeBytes", heap.sizeBytes},
                         {"deviceLocal", heap.deviceLocal},
                         {"usageBytes", heap.usageBytes},
                         {"budgetBytes", heap.budgetBytes}});
    }
    nlohmann::json buffers = nlohmann::json::array();
    for (const Rendering::IDevice::BufferResidencyGroup& group : report.buffers)
    {
        buffers.push_back({{"name", group.name},
                           {"count", group.count},
                           {"bytes", group.totalBytes},
                           {"memoryType", group.residency.memoryTypeIndex},
                           {"properties", Rendering::FormatMemoryProperties(group.residency)},
                           {"heapIndex", group.residency.heapIndex},
                           {"writes", group.residency.writesStaged ? "staged" : "mapped"}});
    }
    return {{"bufferSpillCount", report.bufferSpillCount}, {"heaps", std::move(heaps)}, {"buffers", std::move(buffers)}};
}

nlohmann::json AskForIndirectSlots(Rendering::IndirectSlotStats& stats, const nlohmann::json& params)
{
    if (!params.value("indirectSlots", false))
        return nullptr;
    stats.StartCounting();
    const Rendering::IndirectSlotStats::Frame frame = stats.Read();
    nlohmann::json passes = nlohmann::json::array();
    for (const Rendering::IndirectSlotStats::Pass& pass : frame.passes)
    {
        passes.push_back({{"pass", pass.pass},
                          {"viewId", pass.viewId},
                          {"cascadeIndex", pass.cascadeIndex},
                          {"phase", pass.phase},
                          {"draws", pass.draws},
                          {"reservedSlots", pass.reservedSlots}});
    }
    return {{"passes", std::move(passes)}, {"draws", frame.draws}, {"reservedSlots", frame.reservedSlots}};
}

nlohmann::json BuildPipelineReadinessReport(const Rendering::FramePipelineWork::Counts& counts)
{
    nlohmann::json recent = nlohmann::json::array();
    for (const Rendering::FramePipelineWork::Build& build : counts.RecentBuilds)
        recent.push_back({{"pass", build.Pass},
                          {"pipeline", build.Pipeline},
                          {"ms", build.Milliseconds},
                          {"waited", build.Kind == Rendering::FramePipelineWork::BuildKind::Waited}});
    return {{"frameThreadCompiles", counts.Compiles},
            {"lastFrameThreadCompile", counts.LastCompile},
            {"frameBuilds", counts.Builds},
            {"longestFrameBuildMs", counts.LongestBuildMs},
            {"recentFrameBuilds", std::move(recent)}};
}

} // namespace GameEngine::Editor
