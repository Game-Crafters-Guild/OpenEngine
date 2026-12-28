#pragma once

// Implementation-private helpers shared between GIReferencePathTracer.cpp and the
// headless GPU test kernel (GIReferenceTestKernel.h) so tests exercise the exact
// production parameter packing, descriptor binding, and dispatch path.

#include "CBTTerrain/GITerrainClipmap.h"
#include "Engine/Rendering/GIReferencePathTracer.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"

#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::Rendering
{
class CommandList;
class IDevice;
struct ShaderMeta;
}  // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer::GIReferenceDetail
{

inline constexpr uint32_t kMaxBouncesLimit = 256u;
inline constexpr float kDefaultRayBiasScale = 1.0e-4f;

// GPU boundary: std140 mirror of GIReferenceParamsBlock in gi_reference_pathtrace.comp (512 bytes).
struct GIReferenceParamsUboGpu
{
    // Clip (NDC, reverse-Z) -> camera-relative offset (world position minus CameraPosWS.xyz).
    Mathematics::Matrix4x4 InvViewProjCamRel{Mathematics::Matrix4x4::Identity()};
    Mathematics::Vector4 CameraPosWS{0.0f, 0.0f, 0.0f, 0.0f};
    uint32_t Dispatch0[4] = {};
    uint32_t Dispatch1[4] = {};
    uint32_t Dispatch2[4] = {};
    Mathematics::Vector4 SceneParams{0.0f, 0.0f, 0.0f, 0.0f};
    CBTTerrain::GITerrainClipmapGPUParams TerrainClipmap{};
};
static_assert(offsetof(GIReferenceParamsUboGpu, TerrainClipmap) == 144u,
              "TerrainClipmap must start at std140 byte offset 144");
static_assert(sizeof(GIReferenceParamsUboGpu) == 512u,
              "GIReferenceParamsUboGpu must match gi_reference_pathtrace.comp std140");

// GPU boundary: std430 mirror of GE_GIAirPointDesc in gi_reference_pathtrace.comp (32 bytes).
struct GIReferenceAirPointGpu
{
    Mathematics::Vector4 PositionAndFlag{0.0f, 0.0f, 0.0f, 0.0f};
    Mathematics::Vector4 NormalAndPad{0.0f, 0.0f, 0.0f, 0.0f};
};
static_assert(sizeof(GIReferenceAirPointGpu) == 32u,
              "GIReferenceAirPointGpu must match gi_reference_pathtrace.comp std430");

// GPU boundary: std430 mirror of GITerrainCounters in gi_reference_pathtrace.comp (16 bytes).
struct GIReferenceTerrainCountersGpu
{
    uint32_t StepCapTerminations = 0u;
    uint32_t BackFacingTerminations = 0u;
    uint32_t Pad0 = 0u;
    uint32_t Pad1 = 0u;
};
static_assert(sizeof(GIReferenceTerrainCountersGpu) == 16u,
              "GIReferenceTerrainCountersGpu must match gi_reference_pathtrace.comp std430");

GIReferenceParamsUboGpu BuildGIReferenceParamsUbo(
    const Rendering::CameraData& camera, GIReferenceMode mode, uint32_t width, uint32_t height,
    uint32_t lightCount, uint32_t sampleBase, uint32_t samplesPerDispatch, uint32_t maxBounces,
    uint32_t rrStartBounce, uint32_t airPointCount, uint32_t seedSalt, float skyIntensityScale,
    const CBTTerrain::GITerrainClipmapGPUParams* terrainClipmap, bool waterEnabled);

void PackGIReferenceAirPoints(std::span<const GIReferenceAirPoint> airPoints,
                              std::vector<uint8_t>& outBytes);

struct GIReferenceDispatchBindArgs
{
    Rendering::BufferHandle ParamsBuffer{};
    uint64_t ParamsOffset = 0u;
    Rendering::TlasSlotHandle TlasSlot{};
    Rendering::BufferHandle InstanceBuffer{};
    uint64_t InstanceBytes = 0u;
    Rendering::BufferHandle MaterialBuffer{};
    uint64_t MaterialOffset = 0u;
    uint64_t MaterialBytes = 0u;
    Rendering::BufferHandle LightBuffer{};
    uint64_t LightOffset = 0u;
    uint64_t LightBytes = 0u;
    Rendering::BufferHandle MeshGeomBuffer{};
    uint64_t MeshGeomOffset = 0u;
    uint64_t MeshGeomBytes = 0u;
    Rendering::TextureHandle SkyCube{};
    Rendering::TextureViewHandle SkyCubeView{};
    Rendering::SamplerHandle SkySampler{};
    Rendering::TextureHandle MapAtlas{};
    Rendering::SamplerHandle MapSampler{};
    Rendering::BufferHandle MapTableBuffer{};
    uint64_t MapTableBytes = 0u;
    Rendering::BufferHandle SkinnedRowMapBuffer{};
    uint64_t SkinnedRowMapOffset = 0u;
    uint64_t SkinnedRowMapBytes = 0u;
    Rendering::BufferHandle SkinnedGeomRowsBuffer{};
    uint64_t SkinnedGeomRowsOffset = 0u;
    uint64_t SkinnedGeomRowsBytes = 0u;
    Rendering::TextureHandle AccumTarget{};
    Rendering::BufferHandle AirPointInputBuffer{};
    uint64_t AirPointInputOffset = 0u;
    uint64_t AirPointInputBytes = 0u;
    Rendering::BufferHandle AirPointAccumBuffer{};
    uint64_t AirPointAccumBytes = 0u;
    Rendering::TextureHandle ClipmapBase{};
    Rendering::TextureHandle ClipmapMinMax{};
    Rendering::SamplerHandle ClipmapPointSampler{};
    Rendering::BufferHandle WaterPlanesBuffer{};
    uint64_t WaterPlanesBytes = 0u;
    Rendering::BufferHandle TerrainCountersBuffer{};
    uint64_t TerrainCountersBytes = 0u;
    GIReferenceMode Mode = GIReferenceMode::Full;
    uint32_t Width = 1u;
    uint32_t Height = 1u;
    uint32_t AirPointCount = 0u;
};

bool BindAndDispatchGIReferenceKernel(Rendering::IDevice& device, Rendering::CommandList& cmd,
                                      Rendering::PipelineHandle pipeline,
                                      const Rendering::DescriptorSetLayoutDesc& layout,
                                      const Rendering::ShaderMeta& meta,
                                      const GIReferenceDispatchBindArgs& args,
                                      const char* debugName);

}  // namespace GameEngine::Engine::Renderer::GIReferenceDetail
