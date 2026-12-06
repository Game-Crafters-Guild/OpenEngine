#pragma once

// A fixture for a test-only compute probe (Engine/Tests/Shaders, staged as Shaders/<name>.comp.spv). The probe
// reads its output buffer at set 0 binding 0, its input buffer at set 0 binding 1, and, when the test gives one,
// the real OceanParamsBuffer at set 2 binding 1, where the ocean draw binds it.

#include "Ocean/OceanTypes.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"

#include <gtest/gtest.h>

#include <cstring>
#include <memory>
#include <string>
#include <vector>

class OceanParamsProbeTest : public ::testing::Test
{
  protected:
    static constexpr uint32_t kOceanParamsSet = 2;
    static constexpr uint32_t kOceanParamsBinding = 1;

    static GameEngine::Rendering::DescriptorBinding ComputeStorageBinding(uint32_t slot)
    {
        GameEngine::Rendering::DescriptorBinding binding{};
        binding.binding = slot;
        binding.type = GameEngine::Rendering::DescriptorType::StorageBuffer;
        binding.count = 1;
        binding.shaderStages = GameEngine::Rendering::kShaderStageCompute;
        return binding;
    }

    // Creates the device and reads the staged probe. Skips the test when no Vulkan device exists.
    void SetUpProbe(const std::string& probeName)
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        // The normal shader target compiles and stages the probe. Missing SPIR-V is a build error.
        m_Probe = GameEngine::Rendering::Utils::ReadFile(
            (GameEngine::TestPaths::StagedRoot() / "Shaders" / (probeName + ".comp.spv")).string());
        ASSERT_FALSE(m_Probe.empty());
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        for (const auto buffer : m_Buffers)
        {
            if (buffer.IsValid())
                m_Device->DestroyBuffer(buffer);
        }
        m_Device->Shutdown();
    }

    GameEngine::Rendering::BufferHandle MakeStorageBuffer(size_t size, const void* data)
    {
        using namespace GameEngine::Rendering;
        BufferDesc desc{};
        desc.size = size;
        desc.usage = static_cast<uint32_t>(BufferUsage::Storage);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        auto buffer = m_Device->CreateBuffer(desc);
        m_Buffers.push_back(buffer);
        if (buffer.IsValid())
        {
            void* mapped = m_Device->MapBuffer(buffer);
            EXPECT_NE(mapped, nullptr);
            if (mapped)
                std::memcpy(mapped, data, size);
            m_Device->UnmapBuffer(buffer);
        }
        return buffer;
    }

    // Uploads the input and, when `params` is not null, the real CPU parameter block at set 2; dispatches the
    // probe once and reads the output back over its initial contents. The output keeps its initial contents when
    // the pipeline fails.
    void Dispatch(const GameEngine::Ocean::OceanParamsGPU* params, const void* input, size_t inputBytes,
                  void* output, size_t outputBytes)
    {
        using namespace GameEngine::Rendering;
        DescriptorSetLayoutDesc probeLayout{}, emptyLayout{}, oceanLayout{};
        probeLayout.bindings = {ComputeStorageBinding(0), ComputeStorageBinding(1)};
        oceanLayout.bindings = {ComputeStorageBinding(kOceanParamsBinding)};
        ComputePipelineDesc pipelineDesc{};
        pipelineDesc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(m_Probe);
        pipelineDesc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(probeLayout));
        if (params)
            for (const auto& layout : {emptyLayout, oceanLayout})
                pipelineDesc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(layout));
        const auto pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(pipelineDesc));
        EXPECT_TRUE(pipeline.IsValid());
        if (!pipeline.IsValid())
            return;

        const auto outputBuffer = MakeStorageBuffer(outputBytes, output);
        const auto inputBuffer = MakeStorageBuffer(inputBytes, input);
        EXPECT_TRUE(outputBuffer.IsValid() && inputBuffer.IsValid());

        DescriptorSetDesc descriptor{};
        descriptor.layout = probeLayout;
        const auto probeSet = m_Device->CreateDescriptorSet(descriptor);
        EXPECT_TRUE(probeSet.IsValid());
        m_Device->UpdateStorageBufferBinding(probeSet, 0, outputBuffer, 0, outputBytes);
        m_Device->UpdateStorageBufferBinding(probeSet, 1, inputBuffer, 0, inputBytes);
        DescriptorSetHandle oceanSet{};
        if (params)
        {
            const auto paramsBuffer = MakeStorageBuffer(sizeof(*params), params);
            EXPECT_TRUE(paramsBuffer.IsValid());
            descriptor.layout = oceanLayout;
            oceanSet = m_Device->CreateDescriptorSet(descriptor);
            EXPECT_TRUE(oceanSet.IsValid());
            m_Device->UpdateStorageBufferBinding(oceanSet, kOceanParamsBinding, paramsBuffer, 0, sizeof(*params));
        }

        auto command = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        command->Begin();
        command->SetPipeline(pipeline);
        command->BindDescriptorSet(0, probeSet, pipeline);
        if (params)
            command->BindDescriptorSet(kOceanParamsSet, oceanSet, pipeline);
        command->Dispatch(1, 1, 1);
        command->End();
        m_Device->ExecuteCommandLists({command.get()});
        m_Device->WaitForIdle();

        void* mapped = m_Device->MapBuffer(outputBuffer);
        EXPECT_NE(mapped, nullptr);
        if (mapped)
            std::memcpy(output, mapped, outputBytes);
        m_Device->UnmapBuffer(outputBuffer);
    }

    std::unique_ptr<GameEngine::Rendering::IDevice> m_Device;
    std::vector<uint8_t> m_Probe;
    std::vector<GameEngine::Rendering::BufferHandle> m_Buffers;
};
