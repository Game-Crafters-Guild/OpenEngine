// Device coverage for the texture coordinates of the shipped triplanar surface, through triplanar_surface_probe.comp.
// The surface projects the position relative to its pass's render origin, not the 32-bit world position (31.25 mm
// steps at 300 km), and adds that sector's pattern coordinate (Mathematics::SectorOriginPatternCoordinate).

#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include "SharedHeadlessDevice.h"

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using Mathematics::Vector2;
using Mathematics::Vector3;
using Mathematics::Vector3F64;
using Mathematics::Vector3Int;
using Mathematics::Vector4;
using Mathematics::WorldPosition;

namespace
{

constexpr double kSectorSize = Mathematics::kWorldSectorSize;

// Mirrors TriplanarProbeCase in triplanar_surface_probe.comp.
struct TriplanarProbeCase
{
    Vector4 PositionWS{};
    Vector4 PositionRelWS{};
    Vector4 NormalWS{};
    int32_t OriginSector[4] = {};
    Vector4 Tiling{};
};
static_assert(sizeof(TriplanarProbeCase) == 80);

// The axis whose projection a case reads: the normal points along it.
enum class ProjectionAxis
{
    X,
    Y,
    Z
};

Vector4 NormalAlong(ProjectionAxis axis)
{
    switch (axis)
    {
        case ProjectionAxis::X:
            return Vector4{1.0f, 0.0f, 0.0f, 0.0f};
        case ProjectionAxis::Y:
            return Vector4{0.0f, 1.0f, 0.0f, 0.0f};
        case ProjectionAxis::Z:
            return Vector4{0.0f, 0.0f, 1.0f, 0.0f};
    }
    return {};
}

// The world coordinates that the projection of `axis` maps to (u, v), as triplanar_pbr.glsl orders them.
std::array<double, 2> ProjectedWorld(ProjectionAxis axis, const WorldPosition& point)
{
    switch (axis)
    {
        case ProjectionAxis::X:
            return {point.Z, point.Y};
        case ProjectionAxis::Y:
            return {point.X, point.Z};
        case ProjectionAxis::Z:
            return {point.X, point.Y};
    }
    return {};
}

// A fragment of `point` in a pass whose render origin is in `sector`: the relative position rounded once, and the
// world position that the vertex stage builds in 32 bits from it (camera_relative.glsl).
TriplanarProbeCase CaseAt(const WorldPosition& point, const Vector3Int& sector, ProjectionAxis axis,
                          float tilesPerMeter)
{
    const Vector3F64 world{point.X, point.Y, point.Z};
    TriplanarProbeCase probeCase{};
    Vector3 relative{};
    Vector3 fullWorld{};
    for (size_t axisIndex = 0; axisIndex < 3; ++axisIndex)
    {
        const double origin = static_cast<double>(sector[axisIndex]) * kSectorSize;
        relative[axisIndex] = static_cast<float>(world[axisIndex] - origin);
        fullWorld[axisIndex] = relative[axisIndex] + static_cast<float>(origin);
        probeCase.OriginSector[axisIndex] = sector[axisIndex];
    }
    probeCase.PositionWS = Vector4{fullWorld, 0.0f};
    probeCase.PositionRelWS = Vector4{relative, 0.0f};
    probeCase.NormalWS = NormalAlong(axis);
    probeCase.Tiling = Vector4{tilesPerMeter, tilesPerMeter, tilesPerMeter, 0.0f};
    return probeCase;
}

// The distance from `value` to the nearest whole number.
double DistanceToWholeNumber(double value)
{
    return std::abs(value - std::round(value));
}

uint32_t Bits(float value)
{
    return std::bit_cast<uint32_t>(value);
}

class TriplanarWorldAnchorComputeTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";

        ShaderPackage package{};
        std::string error;
        if (!LoadShaderPkg("Shaders/triplanar_surface_probe.shaderpkg", ShaderSourceKind::SpirV, package, &error))
            FAIL() << "triplanar_surface_probe.shaderpkg not available: " << error;
        const auto computeStage = package.stageBytes.find("cs");
        ASSERT_NE(computeStage, package.stageBytes.end());

        m_Layout.debugName = "TriplanarSurfaceProbe_SetLayout";
        for (uint32_t binding = 0; binding < 2u; ++binding)
            m_Layout.bindings.push_back({binding, DescriptorType::StorageBuffer, 1u, kShaderStageCompute});
        ComputePipelineDesc pipelineDesc{};
        pipelineDesc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(computeStage->second);
        pipelineDesc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_Layout));
        pipelineDesc.DebugName = "TriplanarSurfaceProbe";
        m_Pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(pipelineDesc));
        ASSERT_TRUE(m_Pipeline.IsValid());
    }

    void TearDown() override
    {
        for (BufferHandle& buffer : m_Buffers)
            if (buffer.IsValid())
                m_Device->DestroyBuffer(buffer);
        if (m_Device)
            m_Device->Shutdown();
    }

    BufferHandle MakeHostBuffer(size_t bytes, const void* data, const char* name)
    {
        BufferDesc bufferDesc{};
        bufferDesc.size = bytes;
        bufferDesc.usage =
            static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferDst);
        bufferDesc.memoryUsage = BufferMemoryUsage::Upload;
        bufferDesc.debugName = name;
        BufferHandle buffer = m_Device->CreateBuffer(bufferDesc);
        m_Buffers.push_back(buffer);
        void* mapped = buffer.IsValid() ? m_Device->MapBuffer(buffer) : nullptr;
        if (mapped)
        {
            std::memcpy(mapped, data, bytes);
            m_Device->UnmapBuffer(buffer);
        }
        return buffer;
    }

    // The UV that the shipped surface computes for each case, or an empty list when the probe did not write.
    std::vector<Vector2> DeviceUvs(const std::vector<TriplanarProbeCase>& cases)
    {
        constexpr uint32_t kGroupSize = 64u;
        const size_t caseBytes = cases.size() * sizeof(TriplanarProbeCase);
        const std::vector<Vector4> cleared(cases.size());
        const size_t resultBytes = cleared.size() * sizeof(Vector4);
        const BufferHandle caseBuffer = MakeHostBuffer(caseBytes, cases.data(), "TriplanarSurfaceProbe.Cases");
        const BufferHandle outputBuffer = MakeHostBuffer(resultBytes, cleared.data(), "TriplanarSurfaceProbe.Results");

        DescriptorSetDesc setDesc{};
        setDesc.layout = m_Layout;
        setDesc.transient = true;
        setDesc.debugName = "TriplanarSurfaceProbe.DS";
        const DescriptorSetHandle descriptorSet = m_Device->CreateDescriptorSet(setDesc);
        m_Device->UpdateStorageBufferBinding(descriptorSet, 0, caseBuffer, 0, caseBytes);
        m_Device->UpdateStorageBufferBinding(descriptorSet, 1, outputBuffer, 0, resultBytes);

        auto commandList = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        commandList->Begin();
        commandList->SetPipeline(m_Pipeline);
        commandList->BindDescriptorSet(0, descriptorSet, m_Pipeline);
        commandList->Dispatch(static_cast<uint32_t>((cases.size() + kGroupSize - 1u) / kGroupSize), 1, 1);
        commandList->End();
        m_Device->ExecuteCommandLists({commandList.get()});
        m_Device->WaitForIdle();

        std::vector<Vector4> results(cases.size());
        const void* mapped = m_Device->MapBuffer(outputBuffer);
        if (!mapped)
            return {};
        std::memcpy(results.data(), mapped, resultBytes);
        m_Device->UnmapBuffer(outputBuffer);
        std::vector<Vector2> uvs;
        uvs.reserve(results.size());
        for (const Vector4& result : results)
        {
            if (result.w != 1.0f)
                return {};
            uvs.emplace_back(result.x, result.y);
        }
        return uvs;
    }

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout{};
    PipelineHandle m_Pipeline{};
    std::vector<BufferHandle> m_Buffers;
};

} // namespace

// 300 km out, in sector (293, 0, 293), points 7.8125 mm apart keep the texture coordinate of their world position
// in every projection: the 32-bit world position would put four of them on one 31.25 mm step.
TEST_F(TriplanarWorldAnchorComputeTest, AFarSurfaceKeepsItsWorldPattern)
{
    constexpr double kStep = 0.0078125;
    const Vector3Int sector{293, 0, 293};
    std::vector<TriplanarProbeCase> cases;
    std::vector<std::array<double, 2>> expected;
    for (const float tilesPerMeter : {1.0f, 0.37f, 2.0f})
        for (const ProjectionAxis axis : {ProjectionAxis::X, ProjectionAxis::Y, ProjectionAxis::Z})
            for (int32_t stepX = 0; stepX < 4; ++stepX)
                for (int32_t stepZ = 0; stepZ < 4; ++stepZ)
                {
                    const WorldPosition point{300000.0 + stepX * kStep, 0.5 + (stepX + stepZ) * kStep,
                                              300000.0 + stepZ * kStep};
                    cases.push_back(CaseAt(point, sector, axis, tilesPerMeter));
                    const std::array<double, 2> world = ProjectedWorld(axis, point);
                    expected.push_back({world[0] * tilesPerMeter, world[1] * tilesPerMeter});
                }

    const std::vector<Vector2> uvs = DeviceUvs(cases);
    ASSERT_EQ(uvs.size(), cases.size()) << "the probe did not write";
    for (size_t caseIndex = 0; caseIndex < cases.size(); ++caseIndex)
        for (size_t component = 0; component < 2; ++component)
        {
            const double uv = uvs[caseIndex][component];
            EXPECT_LT(DistanceToWholeNumber(uv - expected[caseIndex][component]), 1e-4)
                << "case " << caseIndex << " component " << component << ": uv " << uv;
        }
}

// With a relative position of zero the UV is the phase of the pass's sector. It equals the CPU's pattern coordinate
// bit for bit, which also checks the device's integer-to-float conversion.
TEST_F(TriplanarWorldAnchorComputeTest, ThePhaseEqualsTheCpuPatternCoordinate)
{
    constexpr std::array<int32_t, 8> kSectors = {1, -1, 293, -293, 1048575, -1048575, 12345, -777777};
    const std::array<float, 10> tilings = {1.0f, 0.37f, 2.0f, 0.1f, 64.0f, 1.0f / 3.0f, std::ldexp(1.0f, -19), 0.013f,
                                           -0.37f, -1.0f / 3.0f};
    std::vector<TriplanarProbeCase> cases;
    for (const int32_t sector : kSectors)
        for (const float tilesPerMeter : tilings)
        {
            TriplanarProbeCase probeCase{};
            probeCase.NormalWS = NormalAlong(ProjectionAxis::Y);
            probeCase.OriginSector[0] = sector;
            probeCase.OriginSector[2] = -sector;
            probeCase.Tiling = Vector4{tilesPerMeter, tilesPerMeter, tilesPerMeter, 0.0f};
            cases.push_back(probeCase);
        }

    const std::vector<Vector2> uvs = DeviceUvs(cases);
    ASSERT_EQ(uvs.size(), cases.size()) << "the probe did not write";
    for (size_t caseIndex = 0; caseIndex < cases.size(); ++caseIndex)
    {
        const int32_t sector = cases[caseIndex].OriginSector[0];
        const double tilesPerMeter = cases[caseIndex].Tiling.x;
        SCOPED_TRACE(::testing::Message() << "sector " << sector << ", tiling " << tilesPerMeter);
        EXPECT_EQ(Bits(uvs[caseIndex][0]), Bits(Mathematics::SectorOriginPatternCoordinate(sector, tilesPerMeter)));
        EXPECT_EQ(Bits(uvs[caseIndex][1]), Bits(Mathematics::SectorOriginPatternCoordinate(-sector, tilesPerMeter)));
    }
}

// A world point near the X sector edge at (293 + 0.5) * 1024 m, seen from sectors 293 and 294: the UVs differ by a
// whole number, so the repeat sampler reads the same texel and the pattern does not jump when the origin moves.
TEST_F(TriplanarWorldAnchorComputeTest, ASectorCrossingMovesTheUvByAWholeNumber)
{
    constexpr double kEdge = 293.5 * kSectorSize;
    std::vector<TriplanarProbeCase> cases;
    for (const float tilesPerMeter : {1.0f, 0.37f, 2.0f, 0.1f})
        for (const double offset : {-0.375, 0.0, 0.25, 0.625})
        {
            const WorldPosition point{kEdge + offset, 0.5, 300000.375};
            cases.push_back(CaseAt(point, {293, 0, 293}, ProjectionAxis::Y, tilesPerMeter));
            cases.push_back(CaseAt(point, {294, 0, 293}, ProjectionAxis::Y, tilesPerMeter));
        }

    const std::vector<Vector2> uvs = DeviceUvs(cases);
    ASSERT_EQ(uvs.size(), cases.size()) << "the probe did not write";
    for (size_t caseIndex = 0; caseIndex < cases.size(); caseIndex += 2)
        for (size_t component = 0; component < 2; ++component)
        {
            const double first = uvs[caseIndex][component];
            const double second = uvs[caseIndex + 1][component];
            EXPECT_LT(DistanceToWholeNumber(first - second), 1e-4)
                << "pair " << caseIndex / 2 << " component " << component << ": " << first << " and " << second;
        }
}

// In sector (0, 0, 0) the UV keeps the bits of the world position times the tiling.
TEST_F(TriplanarWorldAnchorComputeTest, TheOriginSectorKeepsTodaysBits)
{
    constexpr std::array<float, 3> kTilings = {1.0f, 0.37f, 2.0f};
    std::vector<TriplanarProbeCase> cases;
    for (int32_t pointIndex = 0; pointIndex < 64; ++pointIndex)
    {
        const float x = static_cast<float>(pointIndex) * 0.37f - 11.1f;
        const float z = 7.3f - static_cast<float>(pointIndex) * 0.213f;
        const float tilesPerMeter = kTilings[static_cast<size_t>(pointIndex) % kTilings.size()];
        TriplanarProbeCase probeCase{};
        probeCase.PositionWS = Vector4{x, 0.5f, z, 0.0f};
        probeCase.PositionRelWS = probeCase.PositionWS;
        probeCase.NormalWS = NormalAlong(ProjectionAxis::Y);
        probeCase.Tiling = Vector4{tilesPerMeter, tilesPerMeter, tilesPerMeter, 0.0f};
        cases.push_back(probeCase);
    }

    const std::vector<Vector2> uvs = DeviceUvs(cases);
    ASSERT_EQ(uvs.size(), cases.size()) << "the probe did not write";
    for (size_t caseIndex = 0; caseIndex < cases.size(); ++caseIndex)
    {
        const float tilesPerMeter = cases[caseIndex].Tiling.x;
        EXPECT_EQ(Bits(uvs[caseIndex][0]), Bits(cases[caseIndex].PositionWS.x * tilesPerMeter)) << "case " << caseIndex;
        EXPECT_EQ(Bits(uvs[caseIndex][1]), Bits(cases[caseIndex].PositionWS.z * tilesPerMeter)) << "case " << caseIndex;
    }
}
