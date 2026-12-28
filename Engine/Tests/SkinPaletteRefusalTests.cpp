// A producer whose palette the atlas refuses sets the runtime's offset to the identity
// block at slot 0 (bind pose); a kept offset names another runtime's slot this frame.
// The atlas reserves the frame's palettes and grows in the frame, so it refuses only past the cap.

#include <gtest/gtest.h>

#include "Assets/ModelAsset.h"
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
#include "GltfTestFiles.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"

#include <algorithm>
#include <memory>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;

#include "SharedHeadlessDevice.h"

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

// One matrix for each test joint with the diagonal (2, 3, 4): no other palette of these tests has its rows.
SkinPalette MakeMarkerPalette()
{
    SkinPalette palette;
    std::vector<float>& matrices = palette.Write();
    matrices.assign(kTestJointCount * 16u, 0.0f);
    for (uint32_t bone = 0; bone < kTestJointCount; ++bone)
    {
        const size_t base = static_cast<size_t>(bone) * 16u;
        matrices[base + 0] = 2.0f;
        matrices[base + 5] = 3.0f;
        matrices[base + 10] = 4.0f;
        matrices[base + 15] = 1.0f;
    }
    return palette;
}
} // namespace

class SkinPaletteRefusalTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = MakeHeadlessDevice();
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
    const PaletteAllocation alloc = atlas.Upload(MakeRuntime(), MakeMarkerPalette(), kTestJointCount);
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

TEST_F(SkinPaletteRefusalTest, MorePartsOnWarmRuntimesNeedNoMoreUploadStorage)
{
    ECS::World world(nullptr);
    SkinningUploadSystem upload(&m_RenderServices);
    auto& gpu = m_RenderServices.GetGPUAnimationDataStore();
    auto& store = SkeletonStore::Instance();
    const uint32 a = MakeRuntime();
    const uint32 b = MakeRuntime();
    const uint32 computed = MakeRuntime();
    ASSERT_NE(a, 0u);
    ASSERT_NE(b, 0u);
    ASSERT_NE(computed, 0u);

    const auto addPart = [&](uint32 id) { world.Create().Set(Components::SkeletonRef{m_SkeletonId, id}); };
    const uint32 first = std::min(a, b);
    const uint32 second = std::max(a, b);
    addPart(second);
    addPart(computed);
    addPart(first);
    world.ProcessCommands();
    const auto run = [&](uint32 frame, bool useCompute)
    {
        BeginPaletteFrame(frame);
        gpu.BeginFrame(frame);
        if (useCompute)
            gpu.MarkGPUHandled(computed);
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        upload.Update(world, kDt);
        return scope.Count();
    };
    run(0, true);
    for (int part = 0; part < 8; ++part)
    {
        addPart(second);
        addPart(computed);
        addPart(first);
    }
    world.ProcessCommands();
    const auto requests = run(1, true);
    EXPECT_EQ(store.GetRuntime(first)->AtlasPaletteOffsetBones, SkinPaletteAtlas::kIdentityBoneCount);
    EXPECT_EQ(store.GetRuntime(second)->AtlasPaletteOffsetBones, SkinPaletteAtlas::kIdentityBoneCount + kTestJointCount);
    EXPECT_FALSE(store.GetRuntime(computed)->AtlasPaletteWrittenThisFrame);

    // A runtime marked by compute last frame can need a CPU upload this frame.
    const auto fallbackRequests = run(2, false);
    EXPECT_TRUE(store.GetRuntime(computed)->AtlasPaletteWrittenThisFrame);
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u);
    EXPECT_EQ(fallbackRequests, 0u);
}

// The palettes of a scene at rest stay in the ring: the system publishes each one and writes none. A producer's write
// and a return to the bind pose are writes.
TEST_F(SkinPaletteRefusalTest, ASceneAtRestWritesNoPalette)
{
    ECS::World world(nullptr);
    SkinningUploadSystem upload(&m_RenderServices);
    SkeletonStore& store = SkeletonStore::Instance();
    const SkinPaletteAtlas& atlas = m_RenderServices.GetSkinPaletteAtlas();
    constexpr uint32_t kBodies = 8;
    uint32_t body = 0;
    for (uint32_t i = 0; i < kBodies; ++i)
    {
        body = MakeRuntime();
        ASSERT_NE(body, 0u);
        world.Create().Set(Components::SkeletonRef{m_SkeletonId, body});
    }
    world.ProcessCommands();

    const uint32_t ringDepth = m_Device->GetFrameRingDepth();
    uint32_t frameIndex = 0;
    const auto writtenInOneTurn = [&]
    {
        std::vector<uint32_t> written;
        for (uint32_t slot = 0; slot < ringDepth; ++slot)
        {
            BeginPaletteFrame(frameIndex++);
            upload.Update(world, kDt);
            EXPECT_EQ(atlas.GetCurrentFrameTotalBones(), kBodies * kTestJointCount);
            written.push_back(atlas.GetCurrentFrameWrittenBones());
        }
        return written;
    };
    const auto each = [&](uint32_t bones) { return std::vector<uint32_t>(ringDepth, bones); };
    const auto firstDiagonal = [&]
    {
        const auto* rows = static_cast<const float*>(m_Device->MapBuffer(atlas.GetBuffer()));
        const size_t offsetInBones = store.GetRuntime(body)->AtlasPaletteOffsetBones;
        return rows[offsetInBones * BonePaletteLayout::kFloatsPerBone];
    };

    EXPECT_EQ(writtenInOneTurn(), each(SkinPaletteAtlas::kIdentityBoneCount + kBodies * kTestJointCount));
    EXPECT_EQ(writtenInOneTurn(), each(0));

    *store.WriteRuntimePalette(body) = MakeMarkerPalette();
    EXPECT_EQ(writtenInOneTurn(), each(kTestJointCount));
    EXPECT_EQ(firstDiagonal(), 2.0f);

    store.ShowBindPose(body);
    EXPECT_EQ(writtenInOneTurn(), each(kTestJointCount));
    EXPECT_EQ(firstDiagonal(), 1.0f);
    EXPECT_EQ(writtenInOneTurn(), each(0));
}

// A producer whose upload is refused must retire the runtime's offset to the
// identity block. Leaving it stale points the entity at the slot the atlas has
// since handed to the runtime that took it.
TEST_F(SkinPaletteRefusalTest, RefusedUploadRetiresOffsetToIdentityBlock)
{
    // Room for the identity block and exactly one caller palette.
    SetBonePaletteCapacity(1);

    const uint32_t returning = MakeRuntime();
    const uint32_t taker = MakeRuntime();
    ASSERT_NE(returning, 0u);
    ASSERT_NE(taker, 0u);
    ASSERT_NE(returning, taker);

    ECS::World world(nullptr);
    SkinningUploadSystem uploadSystem(&m_RenderServices);
    SkeletonStore& store = SkeletonStore::Instance();

    // Frame 0: only one character in the scene, so it settles on the slot.
    ECS::Entity returningEntity = world.Create();
    returningEntity.Set(Components::SkeletonRef{m_SkeletonId, returning});
    world.ProcessCommands();
    BeginPaletteFrame(0);
    uploadSystem.Update(world, kDt);
    const uint32_t settledOffset = store.GetRuntime(returning)->AtlasPaletteOffsetBones;
    ASSERT_EQ(settledOffset, SkinPaletteAtlas::kIdentityBoneCount)
        << "premise: with room for one palette, the only character in the scene "
           "gets the slot immediately above the identity block";

    // Frames 1 and 2: the character leaves and another enters. The slot frees at frame 2's start, and the other
    // character takes it.
    returningEntity.Set(Components::SkeletonRef{m_SkeletonId, 0u});
    ECS::Entity takerEntity = world.Create();
    takerEntity.Set(Components::SkeletonRef{m_SkeletonId, taker});
    world.ProcessCommands();
    for (uint32_t frameIndex = 1; frameIndex < 3u; ++frameIndex)
    {
        BeginPaletteFrame(frameIndex);
        uploadSystem.Update(world, kDt);
    }
    ASSERT_EQ(store.GetRuntime(taker)->AtlasPaletteOffsetBones, settledOffset)
        << "premise: the other character took the one slot";
    ASSERT_EQ(store.GetRuntime(returning)->AtlasPaletteOffsetBones, settledOffset)
        << "premise: the character that left still names its last slot";

    // Frame 3: the character returns, and its upload is refused.
    returningEntity.Set(Components::SkeletonRef{m_SkeletonId, returning});
    world.ProcessCommands();
    BeginPaletteFrame(3);
    uploadSystem.Update(world, kDt);

    EXPECT_EQ(store.GetRuntime(taker)->AtlasPaletteOffsetBones, settledOffset);
    EXPECT_NE(store.GetRuntime(returning)->AtlasPaletteOffsetBones, settledOffset)
        << "the refused character kept the offset the atlas has since handed to "
           "another runtime — it would be skinned with that runtime's bones";
    EXPECT_EQ(store.GetRuntime(returning)->AtlasPaletteOffsetBones,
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

    // A palette written before the growth.
    const PaletteAllocation markerAlloc = atlas.Upload(MakeRuntime(), MakeMarkerPalette(), kTestJointCount);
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

// A static skinned entity has no animation system rewriting its palette; reloading its model with
// more or fewer joints must resize live runtimes so SkinningUploadSystem uploads valid identity rows.
TEST_F(SkinPaletteRefusalTest, HotReloadGrowingJointCountResizesLiveRuntimePaletteForSkinningUpload)
{
    constexpr uint32 kInitialJoints = 4u;
    constexpr uint32 kAdoptedJoints = 12u;
    constexpr uint32 kInPlaceJoints = 6u;
    constexpr size_t kFloatsPerMatrix = 16u;

    const GUID modelGuid = GUID::Generate();
    ModelAsset liveModel(modelGuid, std::filesystem::path("synthetic://reload_skin.gltf"));
    ASSERT_TRUE(liveModel.LoadFromData(TestFiles::FlatSkinnedGltfBytes(kInitialJoints)));
    const uint32 skeletonId = liveModel.GetSkeletonId();
    ASSERT_NE(skeletonId, 0u);

    SkeletonStore& store = SkeletonStore::Instance();
    const SkeletonData* initialSkeleton = store.Get(skeletonId);
    ASSERT_NE(initialSkeleton, nullptr);
    ASSERT_EQ(initialSkeleton->SkinJointCount, kInitialJoints);

    const uint32 runtimeId = MakeRuntime(skeletonId);
    ASSERT_NE(runtimeId, 0u);
    SkeletonRuntimeState* runtime = store.GetRuntime(runtimeId);
    ASSERT_NE(runtime, nullptr);
    ASSERT_EQ(runtime->CompactSkinMatrices.size(), kInitialJoints * kFloatsPerMatrix);

    ECS::World world(nullptr);
    world.Create().Set(Components::SkeletonRef{skeletonId, runtimeId});
    world.ProcessCommands();
    SkinningUploadSystem uploadSystem(&m_RenderServices);

    BeginPaletteFrame(0);
    uploadSystem.Update(world, kDt);
    ASSERT_GE(runtime->AtlasPaletteOffsetBones, SkinPaletteAtlas::kIdentityBoneCount);
    ASSERT_TRUE(runtime->AtlasPaletteWrittenThisFrame);

    // Async reload adopts a staged model with more joints into the live skeleton slot.
    ModelAsset stagedModel(modelGuid, std::filesystem::path("synthetic://reload_skin.gltf"));
    ASSERT_TRUE(stagedModel.LoadFromData(TestFiles::FlatSkinnedGltfBytes(kAdoptedJoints)));
    ASSERT_TRUE(liveModel.AdoptReload(stagedModel));
    EXPECT_EQ(liveModel.GetSkeletonId(), skeletonId);

    ASSERT_EQ(runtime->CompactSkinMatrices.size(), kAdoptedJoints * kFloatsPerMatrix)
        << "AdoptReload must resize live runtime palettes to match the reloaded joint count";
    EXPECT_FALSE(runtime->PrevAtlasPaletteValid);
    EXPECT_FALSE(runtime->AtlasPaletteWrittenThisFrame);

    BeginPaletteFrame(1);
    EXPECT_FALSE(runtime->PrevAtlasPaletteValid)
        << "rolling after reload must not report stale previous-frame history";
    uploadSystem.Update(world, kDt);
    const uint32 adoptedOffset = runtime->AtlasPaletteOffsetBones;
    ASSERT_GE(adoptedOffset, SkinPaletteAtlas::kIdentityBoneCount);
    (void)ExecutePaletteGrowthCopies();

    const auto* atlasRows = static_cast<const float*>(
        m_Device->MapBuffer(m_RenderServices.GetSkinPaletteAtlas().GetBuffer()));
    ASSERT_NE(atlasRows, nullptr);
    static constexpr float kIdentityRows[BonePaletteLayout::kFloatsPerBone] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f};
    for (uint32 joint = 0u; joint < kAdoptedJoints; ++joint)
    {
        const float* boneRows = atlasRows +
            static_cast<size_t>(adoptedOffset + joint) * BonePaletteLayout::kFloatsPerBone;
        EXPECT_TRUE(std::equal(kIdentityRows, kIdentityRows + BonePaletteLayout::kFloatsPerBone, boneRows))
            << "uploaded bone " << joint << " after AdoptReload is not identity";
    }

    // In-place Unload + LoadFromData refills the live slot directly and must also sync live runtimes.
    liveModel.Unload();
    ASSERT_TRUE(liveModel.LoadFromData(TestFiles::FlatSkinnedGltfBytes(kInPlaceJoints)));
    EXPECT_EQ(liveModel.GetSkeletonId(), skeletonId);
    ASSERT_EQ(runtime->CompactSkinMatrices.size(), kInPlaceJoints * kFloatsPerMatrix)
        << "in-place reload must resize live runtime palettes to match the reloaded joint count";
    EXPECT_FALSE(runtime->PrevAtlasPaletteValid);
    EXPECT_FALSE(runtime->AtlasPaletteWrittenThisFrame);

    BeginPaletteFrame(2);
    uploadSystem.Update(world, kDt);
    EXPECT_GE(runtime->AtlasPaletteOffsetBones, SkinPaletteAtlas::kIdentityBoneCount);
}

// Defense-in-depth: an undersized CompactSkinMatrices vector retires to the identity block.
TEST_F(SkinPaletteRefusalTest, UndersizedRuntimePaletteRetiresToIdentityBlockInsteadOfOverreading)
{
    SetBonePaletteCapacity(2);

    const uint32 runtimeId = MakeRuntime();
    ASSERT_NE(runtimeId, 0u);
    SkeletonRuntimeState* runtime = SkeletonStore::Instance().GetRuntime(runtimeId);
    ASSERT_NE(runtime, nullptr);

    ECS::World world(nullptr);
    world.Create().Set(Components::SkeletonRef{m_SkeletonId, runtimeId});
    world.ProcessCommands();
    SkinningUploadSystem uploadSystem(&m_RenderServices);

    BeginPaletteFrame(0);
    uploadSystem.Update(world, kDt);
    ASSERT_GE(runtime->AtlasPaletteOffsetBones, SkinPaletteAtlas::kIdentityBoneCount);

    runtime->CompactSkinMatrices.Write().resize(16u);
    BeginPaletteFrame(1);
    uploadSystem.Update(world, kDt);

    EXPECT_EQ(runtime->AtlasPaletteOffsetBones, SkinPaletteAtlas::kIdentityPaletteOffsetBones)
        << "an undersized runtime palette must retire to the identity block instead of uploading out of bounds";
}
