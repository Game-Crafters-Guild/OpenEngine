// Device coverage for GE_CameraEyeRel (camera_relative.glsl) through camera_eye_rel_probe.comp, on camera blocks
// made by SetCameraEye. 300 km out the fp32 world eye moves in 31.25 mm steps; the relative eye follows a 1 mm move.

#include <gtest/gtest.h>

#include "Engine/Rendering/RenderOrigin.h"

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include "TestDeviceHelper.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <optional>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using Mathematics::Vector3;
using Mathematics::WorldPosition;

namespace
{

// A camera looking down and along +Z from an exact eye, as a game camera's view is built: the full-world view
// from the rounded eye, then SetCameraEye with the exact one.
CameraData CameraAt(const WorldPosition& eye)
{
    const Vector3 eyeF = eye - WorldPosition{};
    CameraData camera{};
    camera.view = Mathematics::MakeLookAtLH(eyeF, eyeF + Vector3{0.3f, -0.1f, 1.0f}, Vector3{0.0f, 1.0f, 0.0f});
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0472f, 1.0f, 0.1f, 1000.0f);
    camera.viewProj = camera.proj * camera.view;
    Engine::Renderer::SetCameraEye(camera, eye);
    return camera;
}

class CameraEyeRelativeComputeTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";

        ShaderPackage pkg{};
        std::string err;
        if (!LoadShaderPkg("Shaders/camera_eye_rel_probe.shaderpkg", ShaderSourceKind::SpirV, pkg, &err))
            FAIL() << "camera_eye_rel_probe.shaderpkg not available: " << err;
        const auto itCs = pkg.stageBytes.find("cs");
        ASSERT_NE(itCs, pkg.stageBytes.end());

        m_Layout.debugName = "CameraEyeRelProbe_SetLayout";
        for (uint32_t i = 0; i < 2u; ++i)
            m_Layout.bindings.push_back({i, DescriptorType::StorageBuffer, 1u, kShaderStageCompute});
        ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(itCs->second);
        cd.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_Layout));
        cd.DebugName = "CameraEyeRelProbe";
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

    // The relative eye that the device reads from the camera's block.
    std::optional<Vector3> DeviceEyeRel(const CameraData& camera)
    {
        BufferHandle cameraBuf = MakeHostBuffer(kCameraDataGpuBytes, "CameraEyeRelProbe.Camera");
        void* mapped = m_Device->MapBuffer(cameraBuf);
        if (!mapped)
            return std::nullopt;
        std::memcpy(mapped, &camera, kCameraDataGpuBytes);
        m_Device->UnmapBuffer(cameraBuf);

        BufferHandle outBuf = MakeHostBuffer(sizeof(float) * 4u, "CameraEyeRelProbe.Eye");
        mapped = m_Device->MapBuffer(outBuf);
        if (!mapped)
            return std::nullopt;
        std::memset(mapped, 0, sizeof(float) * 4u);
        m_Device->UnmapBuffer(outBuf);

        DescriptorSetDesc setDesc{};
        setDesc.layout = m_Layout;
        setDesc.transient = true;
        setDesc.debugName = "CameraEyeRelProbe.DS";
        DescriptorSetHandle ds = m_Device->CreateDescriptorSet(setDesc);
        m_Device->UpdateStorageBufferBinding(ds, 0, cameraBuf, 0, kCameraDataGpuBytes);
        m_Device->UpdateStorageBufferBinding(ds, 1, outBuf, 0, sizeof(float) * 4u);

        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->SetPipeline(m_Pipeline);
        cl->BindDescriptorSet(0, ds, m_Pipeline);
        cl->Dispatch(1, 1, 1);
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();

        float out[4] = {};
        mapped = m_Device->MapBuffer(outBuf);
        if (!mapped)
            return std::nullopt;
        std::memcpy(out, mapped, sizeof(out));
        m_Device->UnmapBuffer(outBuf);
        if (out[3] != 1.0f)
            return std::nullopt;
        return Vector3{out[0], out[1], out[2]};
    }

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout{};
    PipelineHandle m_Pipeline{};
    std::vector<BufferHandle> m_Buffers;
};

// The largest per-axis distance between the device's relative eye and the exact one, in meters.
double ErrorAgainstExact(const Vector3& deviceEyeRel, const CameraData& camera)
{
    const WorldPosition origin =
        WorldPosition::FromSector(Engine::Renderer::CameraRenderOriginSector(camera), Vector3{});
    const WorldPosition eye = Engine::Renderer::CameraEye(camera);
    return std::max({std::abs(deviceEyeRel.x - (eye.X - origin.X)), std::abs(deviceEyeRel.y - (eye.Y - origin.Y)),
                     std::abs(deviceEyeRel.z - (eye.Z - origin.Z))});
}

} // namespace

TEST_F(CameraEyeRelativeComputeTest, The300KmEyeFollowsAOneMillimeterMove)
{
    // 300,000.0123 m and 1 mm further both round to the same fp32 world value (31.25 mm apart there).
    const CameraData before = CameraAt(WorldPosition{300000.0123, 2.5, -40.25});
    const CameraData after = CameraAt(WorldPosition{300000.0133, 2.5, -40.25});
    const std::optional<Vector3> eyeBefore = DeviceEyeRel(before);
    const std::optional<Vector3> eyeAfter = DeviceEyeRel(after);
    ASSERT_TRUE(eyeBefore.has_value() && eyeAfter.has_value()) << "the probe did not write";

    // The rebuild from the fp32 relative view is within a tenth of a millimeter of the exact eye.
    constexpr double kRebuildTolerance = 1e-4;
    EXPECT_LT(ErrorAgainstExact(*eyeBefore, before), kRebuildTolerance);
    EXPECT_LT(ErrorAgainstExact(*eyeAfter, after), kRebuildTolerance);
    EXPECT_NEAR(eyeAfter->x - eyeBefore->x, 0.001, kRebuildTolerance);
}

// The rebuild's error grows with the eye's distance from the render origin, which is largest at a corner of the
// sector: sqrt(3) * 512 m. There it stays within a few fp32 spacings of that distance.
TEST_F(CameraEyeRelativeComputeTest, AnEyeAtTheCornerOfItsSectorStaysWithinTheRebuildBound)
{
    const CameraData camera = CameraAt(WorldPosition{300543.9, 511.8, 1535.7});
    ASSERT_EQ(camera.renderOriginSector[0], 293);
    ASSERT_EQ(camera.renderOriginSector[1], 0);
    ASSERT_EQ(camera.renderOriginSector[2], 1);
    const std::optional<Vector3> eyeRel = DeviceEyeRel(camera);
    ASSERT_TRUE(eyeRel.has_value()) << "the probe did not write";

    const double cornerDistance = std::sqrt(3.0) * 0.5 * Mathematics::kWorldSectorSize;
    const double spacingAtCorner = std::ldexp(1.0, std::ilogb(cornerDistance) - 23);
    constexpr double kSpacings = 8.0;
    EXPECT_LT(ErrorAgainstExact(*eyeRel, camera), kSpacings * spacingAtCorner);
}

TEST_F(CameraEyeRelativeComputeTest, InSectorZeroTheRelativeEyeIsTheWorldEyeToRounding)
{
    const CameraData camera = CameraAt(WorldPosition{12.37, 60.21, -19.83});
    ASSERT_EQ(camera.renderOriginSector[0], 0);
    ASSERT_EQ(camera.renderOriginSector[1], 0);
    ASSERT_EQ(camera.renderOriginSector[2], 0);
    const std::optional<Vector3> eyeRel = DeviceEyeRel(camera);
    ASSERT_TRUE(eyeRel.has_value()) << "the probe did not write";

    constexpr float kRounding = 1e-5f;
    EXPECT_NEAR(eyeRel->x, camera.cameraPos.x, kRounding);
    EXPECT_NEAR(eyeRel->y, camera.cameraPos.y, kRounding);
    EXPECT_NEAR(eyeRel->z, camera.cameraPos.z, kRounding);
}
