// The scan bound of the GPU scene (GPUScene::GetInstanceCount) after a scene replace: AddInstance
// takes the lowest free slot, and the rows of a world that outlives the replace are added again
// below the new scene's rows (ReleaseMeshGpuInstancesFrom).

#include <gtest/gtest.h>

#include "Components/Rendering/MeshGPUData.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Engine/Rendering/RenderWorldHooks.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"

#include "TestDeviceHelper.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

constexpr uint32_t kRowLimit = 4096u;
constexpr uint32_t kLargeRows = 1000u;
constexpr uint32_t kSmallRows = 100u;
constexpr uint32_t kOwnerRows = 2u;

GPUInstance MakeRow(uint32_t meshIndex)
{
    GPUInstance row{};
    row.meshIndex = meshIndex;
    row.boundingRadius = 1.0f;
    return row;
}

class GPUSceneScanBoundTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Scene = std::make_unique<GPUScene>(m_Device.get());
        ASSERT_TRUE(m_Scene->Initialize(kRowLimit, 1u));
    }

    void TearDown() override
    {
        if (m_Scene)
            m_Scene->Shutdown();
        m_Scene.reset();
        if (m_Device)
            m_Device->Shutdown();
    }

    std::vector<uint32_t> AddRows(uint32_t count, uint32_t meshIndex)
    {
        std::vector<uint32_t> slots;
        for (uint32_t i = 0; i < count; ++i)
            slots.push_back(m_Scene->AddInstance(MakeRow(meshIndex)));
        return slots;
    }

    // A scene clear removes its rows one at a time, in the order they were added.
    void RemoveRows(const std::vector<uint32_t>& slots)
    {
        for (const uint32_t slot : slots)
            m_Scene->RemoveInstance(slot);
    }

    std::unique_ptr<IDevice> m_Device;
    std::unique_ptr<GPUScene> m_Scene;
};

} // namespace

// A row of another owner sits above the large scene's rows while the scene is replaced. The small
// scene's rows take the lowest slots, so the bound falls to them when that row goes.
TEST_F(GPUSceneScanBoundTest, SmallSceneAfterLargeTakesTheLowestSlots)
{
    const std::vector<uint32_t> large = AddRows(kLargeRows, 1u);
    const std::vector<uint32_t> owner = AddRows(kOwnerRows, 2u);
    RemoveRows(large);
    const std::vector<uint32_t> small = AddRows(kSmallRows, 3u);

    EXPECT_EQ(*std::max_element(small.begin(), small.end()), kSmallRows - 1u);
    RemoveRows(owner);
    EXPECT_EQ(m_Scene->GetInstanceCount(), kSmallRows);
    EXPECT_EQ(m_Scene->GetLiveInstanceCount(), kSmallRows);
}

// The owner of a world that outlives the replace releases its rows above the live count; added
// again, they sit just above the small scene's rows, and the components name the new slots.
TEST_F(GPUSceneScanBoundTest, RowsOfAnotherWorldAboveTheSceneAreAddedAgainBelowTheOldBound)
{
    ECS::World ownerWorld;
    std::vector<ECS::EntityHandle> ownerEntities;
    for (uint32_t i = 0; i < kOwnerRows; ++i)
        ownerEntities.push_back(ownerWorld.CreateEntity());

    const std::vector<uint32_t> large = AddRows(kLargeRows, 1u);
    for (const ECS::EntityHandle entity : ownerEntities)
    {
        Components::MeshGPUData meshGpu{};
        meshGpu.instanceIndex = m_Scene->AddInstance(MakeRow(2u));
        ownerWorld.AddComponentImmediate(entity, meshGpu);
    }
    RemoveRows(large);
    AddRows(kSmallRows, 3u);
    ASSERT_EQ(m_Scene->GetInstanceCount(), kLargeRows + kOwnerRows) << "the owner rows hold the old bound";

    Engine::Renderer::ReleaseMeshGpuInstancesFrom(ownerWorld, *m_Scene, m_Scene->GetLiveInstanceCount());
    EXPECT_EQ(m_Scene->GetInstanceCount(), kSmallRows);

    // The owner's next extraction adds an unassigned row again.
    for (const ECS::EntityHandle entity : ownerEntities)
    {
        auto* meshGpu = ownerWorld.GetComponentForWrite<Components::MeshGPUData>(entity);
        ASSERT_NE(meshGpu, nullptr);
        ASSERT_EQ(meshGpu->instanceIndex, GPUScene::kInvalidInstanceIndex);
        meshGpu->instanceIndex = m_Scene->AddInstance(MakeRow(2u));
        EXPECT_LT(meshGpu->instanceIndex, kSmallRows + kOwnerRows);
        EXPECT_EQ(m_Scene->GetInstances()[meshGpu->instanceIndex].meshIndex, 2u);
    }
    EXPECT_EQ(m_Scene->GetInstanceCount(), kSmallRows + kOwnerRows);
}

// Rows under the live count do not move: the owner releases nothing.
TEST_F(GPUSceneScanBoundTest, RowsUnderTheLiveCountStayInPlace)
{
    ECS::World ownerWorld;
    const ECS::EntityHandle entity = ownerWorld.CreateEntity();
    Components::MeshGPUData meshGpu{};
    meshGpu.instanceIndex = m_Scene->AddInstance(MakeRow(2u));
    ownerWorld.AddComponentImmediate(entity, meshGpu);
    AddRows(kSmallRows, 3u);

    Engine::Renderer::ReleaseMeshGpuInstancesFrom(ownerWorld, *m_Scene, m_Scene->GetLiveInstanceCount());
    EXPECT_EQ(ownerWorld.GetComponent<Components::MeshGPUData>(entity)->instanceIndex, 0u);
    EXPECT_EQ(m_Scene->GetInstanceCount(), kSmallRows + 1u);
}

// Rows freed in the middle keep every other row's slot and bytes; the next add takes the lowest
// freed slot, whatever the order of the frees.
TEST_F(GPUSceneScanBoundTest, MiddleFreesKeepOtherRowsAndReuseTheLowestFirst)
{
    std::vector<uint32_t> slots;
    for (uint32_t i = 0; i < 16u; ++i)
        slots.push_back(m_Scene->AddInstance(MakeRow(100u + i)));
    m_Scene->RemoveInstance(3u);
    m_Scene->RemoveInstance(9u);

    for (uint32_t i = 0; i < 16u; ++i)
    {
        if (i == 3u || i == 9u)
            continue;
        EXPECT_EQ(m_Scene->GetInstances()[i].meshIndex, 100u + i) << "row " << i << " moved";
    }
    EXPECT_EQ(m_Scene->AddInstance(MakeRow(200u)), 3u);
    EXPECT_EQ(m_Scene->AddInstance(MakeRow(201u)), 9u);
    EXPECT_EQ(m_Scene->AddInstance(MakeRow(202u)), 16u);
}

// A recycled slot continues the prior tenant's continuity stamp, so the two tenants never share it.
TEST_F(GPUSceneScanBoundTest, RecycledSlotContinuesTheContinuityStamp)
{
    for (uint32_t i = 0; i < 8u; ++i)
        m_Scene->AddInstance(MakeRow(1u));
    const uint32_t lowStamp = m_Scene->GetInstanceContinuityStamp(2u);
    const uint32_t highStamp = m_Scene->GetInstanceContinuityStamp(5u);
    m_Scene->RemoveInstance(2u);
    m_Scene->RemoveInstance(5u);

    ASSERT_EQ(m_Scene->AddInstance(MakeRow(2u)), 2u);
    EXPECT_EQ(m_Scene->GetInstanceContinuityStamp(2u), lowStamp + 1u);
    EXPECT_EQ(m_Scene->GetInstanceContinuityStamp(5u), highStamp) << "a free slot keeps its stamp";
}

// A remove under the first free slot lowers the scan start: the next add takes it.
TEST_F(GPUSceneScanBoundTest, RemoveUnderTheFirstFreeSlotIsTakenNext)
{
    for (uint32_t i = 0; i < 8u; ++i)
        m_Scene->AddInstance(MakeRow(1u));
    m_Scene->RemoveInstance(5u);
    ASSERT_EQ(m_Scene->AddInstance(MakeRow(2u)), 5u);
    m_Scene->RemoveInstance(2u);
    EXPECT_EQ(m_Scene->AddInstance(MakeRow(3u)), 2u);
    EXPECT_EQ(m_Scene->GetInstanceCount(), 8u);
}
