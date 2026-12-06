// Device coverage for GE_CloudLayerLattice (cloud_layer_lattice.glsl), the flat cloud layer's noise lattice, through
// cloud_layer_lattice_probe.comp: one world point keeps its lattice coordinate from every render origin.

#include <gtest/gtest.h>

#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include "TestDeviceHelper.h"

#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using Mathematics::Vector3;
using Mathematics::Vector3Int;
using Mathematics::Vector4;
using Mathematics::WorldPosition;

namespace
{

// One probe input, as cloud_layer_lattice_probe.comp reads it.
struct LatticeInput
{
    Vector4 RelPosScale; // xyz = position relative to the render origin, w = meters per lattice cell
    Vector4 Origin;      // xyz = the render origin in world meters
};
static_assert(sizeof(LatticeInput) == 32, "LatticeInput mirrors the probe's std430 struct");

// A world point seen from the render origin of `sector`: its relative position and the origin, in fp32, as the
// pass has them.
LatticeInput SeenFrom(const WorldPosition& point, const Vector3Int& sector, float scale)
{
    const WorldPosition origin = WorldPosition::FromSector(sector, Vector3{});
    const Vector3 relative = point - origin;
    return LatticeInput{Vector4(relative.x, relative.y, relative.z, scale),
                        Vector4(static_cast<float>(origin.X), static_cast<float>(origin.Y),
                                static_cast<float>(origin.Z), 0.0f)};
}

class CloudLayerLatticeComputeTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";

        ShaderPackage pkg{};
        std::string err;
        if (!LoadShaderPkg("Shaders/cloud_layer_lattice_probe.shaderpkg", ShaderSourceKind::SpirV, pkg, &err))
            FAIL() << "cloud_layer_lattice_probe.shaderpkg not available: " << err;
        const auto itCs = pkg.stageBytes.find("cs");
        ASSERT_NE(itCs, pkg.stageBytes.end());

        m_Layout.debugName = "CloudLayerLatticeProbe_SetLayout";
        for (uint32_t i = 0; i < 2u; ++i)
            m_Layout.bindings.push_back({i, DescriptorType::StorageBuffer, 1u, kShaderStageCompute});
        ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(itCs->second);
        cd.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_Layout));
        cd.DebugName = "CloudLayerLatticeProbe";
        m_Pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(cd));
        ASSERT_TRUE(m_Pipeline.IsValid());
    }

    void TearDown() override
    {
        for (BufferHandle& b : m_Buffers)
            if (b.IsValid())
                m_Device->DestroyBuffer(b);
        if (m_Device)
            m_Device->Shutdown();
    }

    BufferHandle MakeHostBuffer(size_t bytes, const char* name)
    {
        BufferDesc d{};
        d.size = bytes;
        d.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferDst);
        d.memoryUsage = BufferMemoryUsage::Upload;
        d.debugName = name;
        BufferHandle h = m_Device->CreateBuffer(d);
        m_Buffers.push_back(h);
        return h;
    }

    // The lattice coordinate (x, z) the device computes for each input; empty when the probe did not write.
    std::vector<std::pair<double, double>> DeviceLattice(const std::vector<LatticeInput>& inputs)
    {
        const size_t inBytes = inputs.size() * sizeof(LatticeInput);
        const size_t outBytes = inputs.size() * sizeof(float) * 4u;
        BufferHandle inBuf = MakeHostBuffer(inBytes, "CloudLayerLatticeProbe.Inputs");
        void* mapped = m_Device->MapBuffer(inBuf);
        if (!mapped)
            return {};
        std::memcpy(mapped, inputs.data(), inBytes);
        m_Device->UnmapBuffer(inBuf);

        BufferHandle outBuf = MakeHostBuffer(outBytes, "CloudLayerLatticeProbe.Lattice");
        mapped = m_Device->MapBuffer(outBuf);
        if (!mapped)
            return {};
        std::memset(mapped, 0, outBytes);
        m_Device->UnmapBuffer(outBuf);

        DescriptorSetDesc setDesc{};
        setDesc.layout = m_Layout;
        setDesc.transient = true;
        setDesc.debugName = "CloudLayerLatticeProbe.DS";
        DescriptorSetHandle ds = m_Device->CreateDescriptorSet(setDesc);
        m_Device->UpdateStorageBufferBinding(ds, 0, inBuf, 0, inBytes);
        m_Device->UpdateStorageBufferBinding(ds, 1, outBuf, 0, outBytes);

        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->SetPipeline(m_Pipeline);
        cl->BindDescriptorSet(0, ds, m_Pipeline);
        cl->Dispatch(static_cast<uint32_t>(inputs.size()), 1, 1);
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();

        std::vector<Vector4> out(inputs.size());
        mapped = m_Device->MapBuffer(outBuf);
        if (!mapped)
            return {};
        std::memcpy(out.data(), mapped, outBytes);
        m_Device->UnmapBuffer(outBuf);
        std::vector<std::pair<double, double>> lattice;
        for (const Vector4& written : out)
        {
            if (written.w != 1.0f)
                return {};
            lattice.emplace_back(written.x, written.y);
        }
        return lattice;
    }

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout{};
    PipelineHandle m_Pipeline{};
    std::vector<BufferHandle> m_Buffers;
};

std::string ReadRepositoryFile(const char* repoRelative)
{
#ifndef GE_RENDERER_REPO_ROOT
    (void)repoRelative;
    return {};
#else
    std::ifstream stream(std::filesystem::path(GE_RENDERER_REPO_ROOT) / repoRelative, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
#endif
}

// The bound of one fp32 evaluation of the lattice: three roundings near the result, plus the rounding of the
// relative position over the scale.
double LatticeTolerance(double lattice, const WorldPosition& point, float scale)
{
    const double resultSpacing = std::ldexp(1.0, std::ilogb(std::abs(lattice)) - 23);
    const double positionSpacing = std::ldexp(1.0, std::ilogb(std::abs(point.X)) - 23);
    return 3.0 * resultSpacing + positionSpacing / scale;
}

} // namespace

// A world point 300 km out, next to the boundary of sectors 293 and 294, has one lattice coordinate whether the
// camera's sector is 293, 294 or (0,0,0). Without the origin term the layer moves by a whole sector at each crossing.
TEST_F(CloudLayerLatticeComputeTest, AWorldPointKeepsItsLatticeCoordinateFromEverySector)
{
    const std::string pass = ReadRepositoryFile("Engine/Modules/Rendering/Shaders/atmospheric_cloud_layer.frag");
    ASSERT_FALSE(pass.empty()) << "cannot read atmospheric_cloud_layer.frag";
    EXPECT_NE(pass.find("GE_CloudLayerLattice(relPos, origin, bodyScale)"), std::string::npos);
    EXPECT_NE(pass.find("GE_CloudLayerLattice(relPos, origin, edgeScale)"), std::string::npos);

    const WorldPosition point{300543.75, 1800.0, -700.25};
    const Vector3Int sectors[] = {{293, 2, -1}, {294, 2, -1}, {0, 0, 0}};
    for (const float scale : {1800.0f, 520.0f, 18.0f})
    {
        std::vector<LatticeInput> inputs;
        for (const Vector3Int& sector : sectors)
            inputs.push_back(SeenFrom(point, sector, scale));
        const std::vector<std::pair<double, double>> lattice = DeviceLattice(inputs);
        ASSERT_EQ(lattice.size(), inputs.size()) << "the probe did not write";

        const double expectedX = point.X / scale;
        const double expectedZ = point.Z / scale;
        for (size_t i = 0; i < lattice.size(); ++i)
        {
            EXPECT_NEAR(lattice[i].first, expectedX, LatticeTolerance(expectedX, point, scale))
                << "scale " << scale << ", sector x " << sectors[i].x;
            EXPECT_NEAR(lattice[i].second, expectedZ, LatticeTolerance(expectedZ, point, scale))
                << "scale " << scale << ", sector x " << sectors[i].x;
        }
    }
}
