#pragma once

#include "Components/Rendering/Camera.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/FramePipelineWork.h"

#include <nlohmann/json.hpp>

#include <cstdint>

namespace GameEngine
{
struct SceneViewCameraPose;
} // namespace GameEngine

namespace GameEngine::Engine::Renderer
{
struct EnvironmentSourceIdentity;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::Rendering
{
class IndirectSlotStats;
} // namespace GameEngine::Rendering

namespace GameEngine::Editor
{

// The Scene View pose half of the `get_camera` debug response: position [x, y, z] in doubles, yawDeg,
// pitchDeg, distance and is2D.
nlohmann::json DescribeSceneViewPose(const SceneViewCameraPose& pose);

// The pose fields that `set_camera` and `move_camera` take: position [x, y, z] read as doubles, yawDeg,
// pitchDeg and distance. A field that `params` omits keeps its value in `pose`.
void ReadSceneViewPoseParams(const nlohmann::json& params, SceneViewCameraPose& pose);

// The projection half of the `get_camera` debug response.
//
// A pose alone cannot convert screen pixels to world meters — that needs the
// field of view, and the FOV every projection in this engine is built from is
// the VERTICAL one (MakePerspectiveLH_ZO_ReverseZ takes fovYRadians). A caller
// that reads a single "fov" number as horizontal measures a scene that is
// aspect-ratio wide of the truth, so this reports the vertical angle under a
// name that says so, and reports the horizontal angle itself rather than
// leaving the caller to derive it.
//
// Projection values come from the selected view's declared matrix, never from
// settings that may have been clamped or overridden on the way in. Declaration
// does not prove that the GPU completed or presented the frame.
//
// The viewport pixels are provenance for aspect, not its source. Aspect presets
// and letterboxing can make the matrix aspect differ from the panel ratio.
// Orthographic projections report orthoHeight and omit both angle fields.
nlohmann::json DescribeCameraProjection(const Mathematics::Matrix4x4& proj,
                                        std::uint32_t viewportWidthPx,
                                        std::uint32_t viewportHeightPx);

// Game View uses its declared camera matrix, including roll, rather than the
// Scene View orbit pose. The world transform is a column-major 4x4 matrix. The
// exposure reports the camera's mode and, under Auto, its meter ("picture" or
// "lights"; null in the other modes).
nlohmann::json DescribeGameViewCamera(const Rendering::CameraData& camera,
                                      Components::ExposureMode mode,
                                      Components::ExposureMeter meter,
                                      std::uint32_t viewportWidthPx,
                                      std::uint32_t viewportHeightPx);

// A completed GPU meter sample has its own frame provenance, independent of
// the latest camera declaration. Invalid scales have no reportable sample.
nlohmann::json DescribeMeteredExposure(float linearScale, std::uint64_t frameIndex);

// The environment source half of `get_render_stats`' `renderServices.ibl` object. `source` is
// "probe", "sky" or "none". A probe source adds `probeEntity` and `probeWorld`: an entity id is
// unique only inside its own world, so the two identify the probe together.
nlohmann::json DescribeEnvironmentSource(const Engine::Renderer::EnvironmentSourceIdentity& identity);

// `get_render_stats`' `renderServices.bufferResidency` object: each memory heap, then each group of
// live buffers that share a debug name and a landing (memory type, heap and write path).
nlohmann::json DescribeBufferResidency(const Rendering::IDevice::MemoryResidencyReport& report);

// `get_render_stats`' `renderServices.indirectSlots` object, only for a request with `indirectSlots: true`.
// That request asks for the tally (IndirectSlotStats::StartCounting), and the object holds the last
// ended app frame that the tally counted. Any other request gets null and asks for nothing.
nlohmann::json AskForIndirectSlots(Rendering::IndirectSlotStats& stats, const nlohmann::json& params);

// `get_render_stats`' `renderServices.pipelineReadiness` object: the shader compiles on the frame thread, and the
// pipeline builds that the threads of a frame ran or waited for, since the editor started, with their names.
nlohmann::json BuildPipelineReadinessReport(const Rendering::FramePipelineWork::Counts& counts);

} // namespace GameEngine::Editor
