#pragma once

// Shared helpers for the CBTTerrain real-device tests. Mirrors the headless
// Vulkan device bring-up used by the Rendering module's DeviceDiagnosticsTests.

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <vector>

#include "CBTTerrain/CBTDeepDecode.h"
#include "CBTTerrain/CBTDemandTuning.h"
#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/CBTNearBias.h"
#include "CBTTerrain/CBTTreeAudit.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/Device.h"

namespace GameEngine::CBTTerrain::Test
{

inline void SetEnvVar(const char* key, const char* value)
{
#if defined(_WIN32)
    _putenv_s(key, value);
#else
    setenv(key, value, 1);
#endif
}

inline void UnsetEnvVar(const char* key)
{
#if defined(_WIN32)
    _putenv_s(key, ""); // an empty value removes the variable
#else
    unsetenv(key);
#endif
}

inline void SetHeadlessEnv()
{
    SetEnvVar("GE_HEADLESS_TEST", "1");
}

inline std::unique_ptr<Rendering::IDevice> MakeHeadlessDevice()
{
    using namespace Rendering;
    SetHeadlessEnv();
    DeviceDesc dd{};
    dd.preferredAPI = GraphicsAPI::Vulkan;
    dd.enableDynamicRendering = true;
    auto device = DeviceFactory::CreateDevice(dd);
    if (!device || !device->Initialize(dd))
        return nullptr;
    return device;
}

inline std::filesystem::path ShaderOutputDir()
{
    return std::filesystem::path(CBT_SHADER_OUTPUT_DIR);
}

// The SPIR-V words of a compiled kernel file in ShaderOutputDir(). Empty when the file is missing,
// empty or not a whole number of words.
inline std::vector<uint32_t> ReadShaderWords(const char* blob)
{
    const std::vector<uint8_t> bytes = Rendering::Utils::ReadFile((ShaderOutputDir() / blob).string());
    if (bytes.empty() || bytes.size() % sizeof(uint32_t) != 0)
        return {};
    std::vector<uint32_t> words(bytes.size() / sizeof(uint32_t));
    std::memcpy(words.data(), bytes.data(), bytes.size());
    return words;
}

// The world position (m) of one corner of one slot of a CurrentVertex buffer read back as words
// (CBTTreeAudit CornerWorldPosition).
inline Mathematics::WorldPosition ReadCornerWorld(const std::vector<uint32_t>& vertexWords, uint32_t slot,
                                                  uint32_t corner)
{
    std::array<uint32_t, sizeof(CBTVertexData) / sizeof(uint32_t)> recordWords;
    std::copy_n(vertexWords.data() + size_t(slot) * recordWords.size(), recordWords.size(), recordWords.data());
    return CornerWorldPosition(std::bit_cast<CBTVertexData>(recordWords), corner);
}

// CurrentVertex words read as floats, with every corner's xyz the fp32 world position (m).
// For tests that read corner positions from the float view of the vertex buffer.
inline std::vector<float> VertexFloatsWithWorldCorners(const std::vector<uint32_t>& vertexWords)
{
    constexpr uint32_t kWordsPerSlot = sizeof(CBTVertexData) / 4u;
    constexpr uint32_t kCornerWords = sizeof(CBTVertexData::Corner0) / 4u;
    std::vector<float> floats(vertexWords.size());
    std::memcpy(floats.data(), vertexWords.data(), vertexWords.size() * sizeof(uint32_t));
    const uint32_t slotCount = static_cast<uint32_t>(vertexWords.size()) / kWordsPerSlot;
    for (uint32_t slot = 0; slot < slotCount; ++slot)
    {
        for (uint32_t corner = 0; corner < 3u; ++corner)
        {
            const Mathematics::WorldPosition world = ReadCornerWorld(vertexWords, slot, corner);
            float* xyz = floats.data() + slot * kWordsPerSlot + corner * kCornerWords;
            xyz[0] = static_cast<float>(world.X);
            xyz[1] = static_cast<float>(world.Y);
            xyz[2] = static_cast<float>(world.Z);
        }
    }
    return floats;
}

// The screen (px) of a test camera frame.
inline constexpr float kTestScreenWidthPx = 1600.0f;
inline constexpr float kTestScreenHeightPx = 900.0f;

/// The planet of a sphere test: the radius (m) and the closed-form relief of CBT_PlanetRelief.
struct TestPlanet
{
    float RadiusM;
    float ReliefAmplitudeM;
    float ReliefFrequency;
    uint32_t ReliefOctaves; // the kernels read 0 as one octave
};

/// The planet of the shipped test scene.
inline constexpr TestPlanet kShippedTestPlanet{2000.0f, 60.0f, 6.0f, 4u};

/// Planet centers away from the world origin: an fp32 value with Y = 0, a value fp32 cannot hold 650 km out,
/// and a value with three non-round components near the first.
inline constexpr Mathematics::WorldPosition kOffOriginPlanetCenters[] = {
    {8192.0, 0.0, -4096.0}, {297990.3, 150.7, -654321.987654321}, {8191.37, 2731.61, -4097.83}};

/// Writes the radius and the relief of `planet` into PlanetParams.
inline void WritePlanet(CBTFrameParams& params, const TestPlanet& planet)
{
    params.PlanetParams[0] = planet.RadiusM;
    params.PlanetParams[1] = planet.ReliefAmplitudeM;
    params.PlanetParams[2] = planet.ReliefFrequency;
    params.PlanetParams[3] = static_cast<float>(planet.ReliefOctaves);
}

/// A test camera: the eye, the point it looks at and the up direction (m, world space, no render
/// origin), the vertical field of view (rad), the clip planes (m), the split threshold (px) and the
/// depth cap of the screen-space classify.
struct TestCameraFrame
{
    Mathematics::Vector3 Eye;
    Mathematics::Vector3 Target;
    Mathematics::Vector3 Up;
    float FieldOfViewY;
    float NearM;
    float FarM;
    float SplitPx;
    uint32_t DepthCap;
};

/// Writes the screen with the merge threshold at half the split threshold (as CBTRenderFeature ships
/// it), the depth cap, the reverse-Z view projection and the camera position of `camera`.
inline void WriteCameraFrame(CBTFrameParams& params, const TestCameraFrame& camera)
{
    using namespace Mathematics;
    params.Screen[0] = kTestScreenWidthPx;
    params.Screen[1] = kTestScreenHeightPx;
    params.Screen[2] = camera.SplitPx;
    params.Screen[3] = camera.SplitPx * 0.5f;
    params.TerrainOrigin[2] = static_cast<float>(camera.DepthCap);
    const Matrix4x4 projection = MakePerspectiveLH_ZO_ReverseZ(
        camera.FieldOfViewY, kTestScreenWidthPx / kTestScreenHeightPx, camera.NearM, camera.FarM);
    const Matrix4x4 viewProjection = projection * MakeLookAtLH(camera.Eye, camera.Target, camera.Up);
    std::memcpy(params.ViewProjRel, &viewProjection.GetGLM()[0][0], sizeof(params.ViewProjRel));
    params.CameraPos[0] = camera.Eye.x;
    params.CameraPos[1] = camera.Eye.y;
    params.CameraPos[2] = camera.Eye.z;
    params.CameraPos[3] = 1.0f;
}

/// Writes the shipped near bias and demand tuning of a sphere frame (CBTRenderFeature::BuildFrameParams). Call it
/// after WritePlanet and WriteCameraFrame: it reads the camera position, radius and split threshold. The near-bias
/// altitude (m above the radius) does not go below `altitudeFloorM`; 1.0f is the shipped floor (ComputeNearBiasRadii).
inline void WriteShippedSphereDemandShaping(CBTFrameParams& params, float altitudeFloorM)
{
    // In double and rounded once, as CBTTerrainECS::PlanetCameraAltitude computes it. This eye is planet-local,
    // so the center is 0.
    const float* eye = params.CameraPos;
    const double cameraDistance = Mathematics::Vector3F64(eye[0], eye[1], eye[2]).Length();
    const float altitude = static_cast<float>(cameraDistance - static_cast<double>(params.PlanetParams[0]));
    const CBTNearBiasRadii nearBias = ComputeNearBiasRadii(std::max(altitude, altitudeFloorM));
    params.NearBias[0] = 1.0f;
    params.NearBias[1] = nearBias.NearRadius;
    params.NearBias[2] = nearBias.FarRadius;
    params.NearBias[3] = kNearBiasMaxCoarsen;
    params.DemandTuning[0] = kNearFieldFacetTargetM;
    params.DemandTuning[1] = kOffFrustumKeepOcc;
    params.DemandTuning[2] = kEdgeRescueTpeMul * params.Screen[2];
    params.DemandTuning[3] = kEdgeRescueOcc;
}

/// Writes the shipped screen-area priority, switched on, as CBTRenderFeature::BuildFrameParams does.
inline void WriteShippedPriority(CBTFrameParams& params)
{
    params.PriorityParams[0] = 1.0f;
    params.PriorityParams[1] = kPriorityRampStartOcc;
    params.PriorityParams[2] = kPriorityMaxAreaFloorPx2;
    params.PriorityParams[3] = kPriorityKeepLargeNdc;
}

// The CPU twin of FrustumPlanesFromViewProjection (Rendering/Shaders/Includes/frustum_tests.glsl), which
// Classify reads: the six planes of a column-major float[16] in Rendering::ExtractFrustumPlanes order, not
// normalized, so a sign test on them takes the kernel's side at every point.
inline std::array<Mathematics::Vector4, 6> FrustumPlanesFromViewProjection(const float* viewProjection)
{
    const float* vp = viewProjection;
    const Mathematics::Vector4 r0(vp[0], vp[4], vp[8], vp[12]);
    const Mathematics::Vector4 r1(vp[1], vp[5], vp[9], vp[13]);
    const Mathematics::Vector4 r2(vp[2], vp[6], vp[10], vp[14]);
    const Mathematics::Vector4 r3(vp[3], vp[7], vp[11], vp[15]);
    return {r3 + r0, r3 - r0, r3 + r1, r3 - r1, r3 - r2, r2};
}

} // namespace GameEngine::CBTTerrain::Test
