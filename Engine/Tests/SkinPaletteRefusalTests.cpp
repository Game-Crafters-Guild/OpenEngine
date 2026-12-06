// A producer whose palette the atlas refuses sets the runtime's offset to the identity
// block at slot 0 (bind pose); a kept offset names another runtime's slot this frame.
// The atlas reserves the frame's palettes and grows in the frame, so it refuses only past the cap.

#include <gtest/gtest.h>

#include "Components/Animation/SkeletonRef.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/SkinningUploadSystem.h"
#include "Engine/Rendering/BonePaletteLayout.h"
#include "Engine/Rendering/PerFrameWritePool.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"

#include <algorithm>
#include <memory>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;

#include "TestDeviceHelper.h"

namespace
{
constexpr uint32_t kTestJointCount = 4;
constexpr float32 kDt = 1.0f / 60.0f;

// BeginFrame's reservation, and therefore the base every caller allocation of
// the frame sits above.
constexpr size_t kIdentityBlockBytes =
    static_cast<size_t>(SkinPaletteAtlas::kIdentityBoneCount)
    * BonePaletteLayout::kFloatsPerBone * sizeof(float);

constexpr size_t kOnePaletteBytes =
    static_cast<size_t>(kTestJointCount)
    * BonePaletteLayout::kFloatsPerBone * sizeof(float);
} // namespace

class SkinPaletteRefusalTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(m_RenderServices.Initialize(m_Device.get()));

        auto& store = SkeletonStore::Instance();
        m_SkeletonId = store.CreateSkeleton(kTestJointCount);
        ASSERT_NE(m_SkeletonId, 0u);
        SkeletonData* skeleton = store.Get(m_SkeletonId);
        ASSERT_NE(skeleton, nullptr);
        skeleton->SkinJointCount = kTestJointCount;
        skeleton->JointNodes = {0, 1, 2, 3};
    }

    void TearDown() override
    {
        // One reference per CreateRuntime. This world has no render hooks
        // registered, so entity destruction releases nothing.
        for (uint32_t runtimeId : m_Runtimes)
            SkeletonStore::Instance().ReleaseRuntime(runtimeId);
        m_RenderServices.Shutdown();
        if (m_Device)
            m_Device->Shutdown();
    }

    // Re-provision the pool so the bone-palette ring holds the identity block
    // plus exactly `paletteSlots` caller palettes. Growth is off: a refusal
    // must stay one, so what is measured is the refusal path rather than the
    // ring's recovery from it.
    void SetBonePaletteCapacity(size_t paletteSlots)
    {
        PerFrameWritePoolConfig config{};
        auto& bonePalette = config.usages[static_cast<size_t>(FrameWriteUsage::BonePalette)];
        bonePalette.capacityBytes = kIdentityBlockBytes + paletteSlots * kOnePaletteBytes;
        bonePalette.maxCapacityBytes = 0;

        PerFrameWritePool& pool = m_RenderServices.GetPerFrameWritePool();
        pool.Shutdown();
        ASSERT_TRUE(pool.Initialize(m_Device.get(), config));
    }

    // The render loop's per-frame prologue for the palette path
    // (RenderingLoop.cpp): pool slot, identity block, then the rollover that
    // ages last frame's offsets — all before any producer runs.
    void BeginPaletteFrame(uint32_t frameIndex)
    {
        m_RenderServices.GetPerFrameWritePool().BeginFrame(frameIndex);
        m_RenderServices.GetSkinPaletteAtlas().BeginFrame(
            m_RenderServices.GetPerFrameWritePool(), SkeletonStore::Instance().GetLivePaletteBoneCount());
        SkeletonStore::Instance().RollPaletteOffsets();
    }

    // Run the growth copies the frame's render graph records, then wait, so the
    // mapped atlas holds every palette at its offset. Returns the copy count.
    size_t ExecutePaletteGrowthCopies()
    {
        const auto copies = m_RenderServices.GetPerFrameWritePool().TakeFrameCopies(FrameWriteUsage::BonePalette);
        if (copies.empty())
            return 0;
        auto commands = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        for (const auto& copy : copies)
            commands->CopyBuffer(copy.Source, m_RenderServices.GetSkinPaletteAtlas().GetBuffer(), copy.Bytes,
                                 copy.Offset, copy.Offset);
        commands->End();
        std::vector<CommandList*> lists{commands.get()};
        m_Device->ExecuteCommandLists(lists);
        m_Device->WaitForIdle();
        return copies.size();
    }

    uint32_t MakeRuntime() { return MakeRuntime(m_SkeletonId); }

    uint32_t MakeRuntime(uint32_t skeletonId)
    {
        const uint32_t runtimeId = SkeletonStore::Instance().CreateRuntime(skeletonId);
        if (runtimeId != 0)
            m_Runtimes.push_back(runtimeId);
        return runtimeId;
    }

    std::unique_ptr<IDevice> m_Device;
    RenderServices m_RenderServices;
    uint32_t m_SkeletonId = 0;
    std::vector<uint32_t> m_Runtimes;
};

// The premise the refusal fix rests on: offset 0 names the identity block and
// nothing else, and that block holds identity rows.
TEST_F(SkinPaletteRefusalTest, IdentityBlockOwnsAtlasSlotZero)
{
    SetBonePaletteCapacity(4);
    BeginPaletteFrame(0);

    SkinPaletteAtlas& atlas = m_RenderServices.GetSkinPaletteAtlas();

    // A caller palette that is emphatically NOT identity, so the readback below
    // cannot pass by reading this instead of the reserved block.
    std::vector<float> palette(kTestJointCount * 16u, 0.0f);
    for (uint32_t bone = 0; bone < kTestJointCount; ++bone)
    {
        const size_t base = static_cast<size_t>(bone) * 16u;
        palette[base + 0] = 2.0f;
        palette[base + 5] = 3.0f;
        palette[base + 10] = 4.0f;
        palette[base + 15] = 1.0f;
    }

    const PaletteAllocation alloc = atlas.Upload(palette.data(), kTestJointCount);
    ASSERT_TRUE(alloc.valid);
    EXPECT_EQ(alloc.OffsetInBones(), SkinPaletteAtlas::kIdentityBoneCount)
        << "the frame's first caller allocation must land ABOVE the reserved "
           "identity block, or offset 0 is not that block";

    const auto* rows = static_cast<const float*>(m_Device->MapBuffer(atlas.GetBuffer()));
    ASSERT_NE(rows, nullptr);

    // Identity packed to 3 rows (bone_palette.glsl): (1,0,0,0) (0,1,0,0) (0,0,1,0).
    // Blended with weights that sum to 1 this leaves position and normal
    // untouched — i.e. bind pose.
    static constexpr float kIdentityRows[BonePaletteLayout::kFloatsPerBone] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f};

    uint32_t firstBadBone = SkinPaletteAtlas::kIdentityBoneCount;
    for (uint32_t bone = 0; bone < SkinPaletteAtlas::kIdentityBoneCount; ++bone)
    {
        const float* boneRows = rows + static_cast<size_t>(bone) * BonePaletteLayout::kFloatsPerBone;
        if (!std::equal(kIdentityRows, kIdentityRows + BonePaletteLayout::kFloatsPerBone, boneRows))
        {
            firstBadBone = bone;
            break;
        }
    }
    EXPECT_EQ(firstBadBone, SkinPaletteAtlas::kIdentityBoneCount)
        << "bone " << firstBadBone << " of the identity block is not identity; an "
           "instance pointed at slot 0 would not render bind pose";
}

// A producer whose upload is refused must retire the runtime's offset to the
// identity block. Leaving it stale points the entity at the slot the atlas has
// just handed to the newcomer that displaced it.
TEST_F(SkinPaletteRefusalTest, RefusedUploadRetiresOffsetToIdentityBlock)
{
    // Room for the identity block and exactly one caller palette.
    SetBonePaletteCapacity(1);

    const uint32_t runtimeA = MakeRuntime();
    const uint32_t runtimeB = MakeRuntime();
    ASSERT_NE(runtimeA, 0u);
    ASSERT_NE(runtimeB, 0u);
    ASSERT_NE(runtimeA, runtimeB);

    // SkinningUploadSystem walks runtime ids ascending, so the lower id wins the
    // single slot. Which id that is depends on the store's free list, not on the
    // order these were created in.
    const uint32_t winner = (std::min)(runtimeA, runtimeB);
    const uint32_t displaced = (std::max)(runtimeA, runtimeB);

    ECS::World world(nullptr);
    SkinningUploadSystem uploadSystem(&m_RenderServices);
    SkeletonStore& store = SkeletonStore::Instance();

    // Frame 1: only one character in the scene, so it settles on the slot.
    ECS::Entity displacedEntity = world.Create();
    displacedEntity.Set(Components::SkeletonRef{m_SkeletonId, displaced});
    world.ProcessCommands();

    BeginPaletteFrame(0);
    uploadSystem.Update(world, kDt);

    ASSERT_NE(store.GetRuntime(displaced), nullptr);
    const uint32_t settledOffset = store.GetRuntime(displaced)->AtlasPaletteOffsetBones;
    ASSERT_EQ(settledOffset, SkinPaletteAtlas::kIdentityBoneCount)
        << "premise: with room for one palette, the only character in the scene "
           "gets the slot immediately above the identity block";

    // Frame 2: a second character enters. It sorts first and takes the one slot,
    // so the settled character's upload is refused.
    ECS::Entity winnerEntity = world.Create();
    winnerEntity.Set(Components::SkeletonRef{m_SkeletonId, winner});
    world.ProcessCommands();

    BeginPaletteFrame(1);
    uploadSystem.Update(world, kDt);

    ASSERT_NE(store.GetRuntime(winner), nullptr);
    ASSERT_EQ(store.GetRuntime(winner)->AtlasPaletteOffsetBones, settledOffset)
        << "premise: the newcomer took the one slot";

    ASSERT_NE(store.GetRuntime(displaced), nullptr);
    EXPECT_NE(store.GetRuntime(displaced)->AtlasPaletteOffsetBones, settledOffset)
        << "the refused character kept the offset the atlas has since handed to "
           "another runtime — it would be skinned with that runtime's bones";
    EXPECT_EQ(store.GetRuntime(displaced)->AtlasPaletteOffsetBones,
              SkinPaletteAtlas::kIdentityPaletteOffsetBones)
        << "a refused allocation must retire the offset to the identity block so "
           "the frame renders bind pose";
}

namespace
{
constexpr uint32_t kCrowdJointCount = 64;

// Bytes of the identity block plus `bones` caller bones.
constexpr size_t FramePaletteBytes(size_t bones)
{
    return (bones + SkinPaletteAtlas::kIdentityBoneCount) * SkinPaletteAtlas::kBytesPerBone;
}
} // namespace

// The first frame's ring comes from the scene: the skinned instances it holds at
// load, times their palette bytes, rounded up by the ring's doubling.
TEST_F(SkinPaletteRefusalTest, FrameZeroReservesThePalettesTheSceneHolds)
{
    SkeletonStore& store = SkeletonStore::Instance();
    const uint32_t crowdSkeleton = store.CreateSkeleton(kCrowdJointCount);
    ASSERT_NE(crowdSkeleton, 0u);
    store.Get(crowdSkeleton)->SkinJointCount = kCrowdJointCount;

    // 400 x 64 bones x 48 B = 1.17 MiB: more than the 1 MiB floor.
    constexpr uint32_t kInstances = 400;
    for (uint32_t i = 0; i < kInstances; ++i)
        ASSERT_NE(MakeRuntime(crowdSkeleton), 0u);

    BeginPaletteFrame(0);

    const size_t sceneBytes = FramePaletteBytes(static_cast<size_t>(kInstances) * kCrowdJointCount);
    const size_t liveBytes = FramePaletteBytes(store.GetLivePaletteBoneCount());
    const size_t capacity =
        m_RenderServices.GetPerFrameWritePool().GetCapacity(FrameWriteUsage::BonePalette);
    EXPECT_GE(capacity, sceneBytes) << "frame 0's ring cannot hold the scene's palettes";
    EXPECT_LE(capacity, 2u * liveBytes)
        << "frame 0's ring is not sized from the scene's skinned instances";
}

// A crowd that doubles across frames never meets the refusal path: every
// runtime gets its own slot above the identity block on every frame.
TEST_F(SkinPaletteRefusalTest, DemandThatDoublesAcrossFramesIsNeverRefused)
{
    SkeletonStore& store = SkeletonStore::Instance();
    const uint32_t crowdSkeleton = store.CreateSkeleton(kCrowdJointCount);
    ASSERT_NE(crowdSkeleton, 0u);
    store.Get(crowdSkeleton)->SkinJointCount = kCrowdJointCount;

    ECS::World world(nullptr);
    SkinningUploadSystem uploadSystem(&m_RenderServices);
    std::vector<uint32_t> crowd;

    // 0.6, 1.2 and 2.3 MiB of palettes: frames 1 and 2 overflow the ring the
    // previous frame used.
    uint32_t frameIndex = 0;
    for (const uint32_t instances : {200u, 400u, 800u})
    {
        while (crowd.size() < instances)
        {
            const uint32_t runtimeId = MakeRuntime(crowdSkeleton);
            ASSERT_NE(runtimeId, 0u);
            crowd.push_back(runtimeId);
            world.Create().Set(Components::SkeletonRef{crowdSkeleton, runtimeId});
        }
        world.ProcessCommands();

        BeginPaletteFrame(frameIndex++);
        uploadSystem.Update(world, kDt);

        uint32_t refused = 0;
        for (const uint32_t runtimeId : crowd)
        {
            if (store.GetRuntime(runtimeId)->AtlasPaletteOffsetBones < SkinPaletteAtlas::kIdentityBoneCount)
                ++refused;
        }
        EXPECT_EQ(refused, 0u) << instances << " instances: " << refused
                               << " palettes were refused and render bind pose";
    }
}

// A scene that finishes loading creates its runtimes after the frame's reserve.
// The ring grows in that frame, so no palette is refused, and the bytes the frame
// wrote before the growth stay at their offsets.
TEST_F(SkinPaletteRefusalTest, RuntimesCreatedAfterTheFrameReserveAreNeverRefused)
{
    SkeletonStore& store = SkeletonStore::Instance();
    const uint32_t crowdSkeleton = store.CreateSkeleton(kCrowdJointCount);
    ASSERT_NE(crowdSkeleton, 0u);
    store.Get(crowdSkeleton)->SkinJointCount = kCrowdJointCount;

    ECS::World world(nullptr);
    SkinningUploadSystem uploadSystem(&m_RenderServices);
    SkinPaletteAtlas& atlas = m_RenderServices.GetSkinPaletteAtlas();

    BeginPaletteFrame(0);
    const size_t reservedBones = store.GetLivePaletteBoneCount();

    // A palette written before the growth: diagonal (2, 3, 4), packed to 3 rows.
    std::vector<float> marker(kTestJointCount * 16u, 0.0f);
    for (uint32_t bone = 0; bone < kTestJointCount; ++bone)
    {
        const size_t base = static_cast<size_t>(bone) * 16u;
        marker[base + 0] = 2.0f;
        marker[base + 5] = 3.0f;
        marker[base + 10] = 4.0f;
        marker[base + 15] = 1.0f;
    }
    const PaletteAllocation markerAlloc = atlas.Upload(marker.data(), kTestJointCount);
    ASSERT_TRUE(markerAlloc.valid);

    // 400 x 64 bones x 48 B = 1.17 MiB, all created after the reserve.
    constexpr uint32_t kInstances = 400;
    std::vector<uint32_t> crowd;
    for (uint32_t i = 0; i < kInstances; ++i)
    {
        const uint32_t runtimeId = MakeRuntime(crowdSkeleton);
        ASSERT_NE(runtimeId, 0u);
        crowd.push_back(runtimeId);
        world.Create().Set(Components::SkeletonRef{crowdSkeleton, runtimeId});
    }
    world.ProcessCommands();
    uploadSystem.Update(world, kDt);

    uint32_t refused = 0;
    for (const uint32_t runtimeId : crowd)
    {
        if (store.GetRuntime(runtimeId)->AtlasPaletteOffsetBones < SkinPaletteAtlas::kIdentityBoneCount)
            ++refused;
    }
    EXPECT_EQ(refused, 0u) << refused << " of " << kInstances << " palettes were refused: the reserve held "
                           << reservedBones << " bones, the frame wrote " << atlas.GetCurrentFrameTotalBones();
    ASSERT_GT(ExecutePaletteGrowthCopies(), 0u) << "the crowd must grow the ring in the frame";

    const auto* rows = static_cast<const float*>(m_Device->MapBuffer(atlas.GetBuffer()));
    ASSERT_NE(rows, nullptr);
    static constexpr float kIdentityRows[BonePaletteLayout::kFloatsPerBone] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f};
    static constexpr float kMarkerRows[BonePaletteLayout::kFloatsPerBone] = {
        2.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 3.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 4.0f, 0.0f};
    const float* lastIdentityBone =
        rows + static_cast<size_t>(SkinPaletteAtlas::kIdentityBoneCount - 1u) * BonePaletteLayout::kFloatsPerBone;
    EXPECT_TRUE(std::equal(kIdentityRows, kIdentityRows + BonePaletteLayout::kFloatsPerBone, lastIdentityBone))
        << "the identity block did not survive the growth";
    const float* markerBone = rows + markerAlloc.offsetInFloats;
    EXPECT_TRUE(std::equal(kMarkerRows, kMarkerRows + BonePaletteLayout::kFloatsPerBone, markerBone))
        << "a palette written before the growth is not at its offset after it";
}

// Multiple refused runtimes across consecutive frames report one episode warning at the atlas.
TEST_F(SkinPaletteRefusalTest, MultipleRefusedRuntimesAcrossFramesLogOneAtlasWarningPerEpisode)
{
    SetBonePaletteCapacity(1);

    const uint32_t runtimeA = MakeRuntime();
    const uint32_t runtimeB = MakeRuntime();
    const uint32_t runtimeC = MakeRuntime();
    ASSERT_NE(runtimeA, 0u);
    ASSERT_NE(runtimeB, 0u);
    ASSERT_NE(runtimeC, 0u);

    ECS::World world(nullptr);
    world.Create().Set(Components::SkeletonRef{m_SkeletonId, runtimeA});
    world.Create().Set(Components::SkeletonRef{m_SkeletonId, runtimeB});
    world.Create().Set(Components::SkeletonRef{m_SkeletonId, runtimeC});
    world.ProcessCommands();

    SkinningUploadSystem uploadSystem(&m_RenderServices);
    SkinPaletteAtlas& atlas = m_RenderServices.GetSkinPaletteAtlas();

    std::vector<Logger::LogMessage> records;
    TestLog::ScopedEngineLogCapture capture(&records, Logger::LogLevel::Warning);
    Logger::Log::Warning("SkinPaletteRefusalTest sink live");

    for (uint32_t frameIndex = 0; frameIndex < 2u; ++frameIndex)
    {
        BeginPaletteFrame(frameIndex);
        uploadSystem.Update(world, kDt);
        atlas.EndFrame();
        EXPECT_EQ(atlas.GetCurrentFrameDroppedCount(), 2u);
        EXPECT_EQ(atlas.GetCurrentFrameDroppedBones(), 2u * kTestJointCount);
    }

    Logger::Log::Flush();
    const size_t atlasWarnings = static_cast<size_t>(std::count_if(
        records.begin(), records.end(),
        [](const Logger::LogMessage& record)
        {
            return record.Level == Logger::LogLevel::Warning &&
                   record.Message.find("SkinPaletteAtlas:") != std::string::npos;
        }));
    EXPECT_EQ(atlasWarnings, 1u);
}
