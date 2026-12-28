// Where CPU-written, GPU-read buffers land in memory, and that asking for that
// residency never costs the mapping the engine depends on.
//
// Two layers:
//   * The policy itself is a pure function, so its table is asserted on every
//     platform without a GPU.
//   * The resolved memory type is a property of the running device, so those
//     assertions run against a real VkDevice and skip when none can be created.

#include "Source/Vulkan/VulkanBufferResidency.h"
#include "Source/Vulkan/VulkanDevice/VulkanDevice.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"

using namespace GameEngine::Rendering;

namespace
{

constexpr uint32_t kStorage = static_cast<uint32_t>(BufferUsage::Storage);
constexpr uint32_t kUniform = static_cast<uint32_t>(BufferUsage::Uniform);
constexpr uint32_t kVertex = static_cast<uint32_t>(BufferUsage::Vertex);
constexpr uint32_t kIndex = static_cast<uint32_t>(BufferUsage::Index);
constexpr uint32_t kIndirect = static_cast<uint32_t>(BufferUsage::Indirect);
constexpr uint32_t kTransferSrc = static_cast<uint32_t>(BufferUsage::TransferSrc);
constexpr uint32_t kTransferDst = static_cast<uint32_t>(BufferUsage::TransferDst);
constexpr uint32_t kDeviceAddress = static_cast<uint32_t>(BufferUsage::ShaderDeviceAddress);
constexpr uint32_t kAsBuildInput =
    static_cast<uint32_t>(BufferUsage::AccelerationStructureBuildInput);

constexpr bool kDiscrete = false;
constexpr bool kIntegrated = true;

constexpr uint64_t kMiB = 1024ull * 1024ull;

// (widest host-writable device-local window, total device-local bytes) — the
// gate's numerator and denominator in that order.
std::optional<DeviceMemoryTopology> MakeTopology(bool unified,
                                                 uint64_t apertureBytes,
                                                 uint64_t deviceLocalTotalBytes)
{
    DeviceMemoryTopology topology{};
    topology.isUnifiedMemory = unified;
    topology.largestHostVisibleDeviceLocalHeapBytes = apertureBytes;
    topology.deviceLocalHeapBytesTotal = deviceLocalTotalBytes;
    return topology;
}

// A backend that does not walk its heaps (WebGPU today). Must never be read as
// a device whose numbers happen to compare equal at zero.
const std::optional<DeviceMemoryTopology> kNoTopology = std::nullopt;
// Resizable BAR: the host-visible device-local type is backed by the VRAM heap
// itself, so the two numbers are the same heap's size. Matches the RTX 5080
// reading that motivated this gate (15977 MiB / 15977 MiB).
const std::optional<DeviceMemoryTopology> kResizableBar = MakeTopology(false, 15977 * kMiB, 15977 * kMiB);
// Classic BAR: a small separate device-local heap against a large VRAM heap.
const std::optional<DeviceMemoryTopology> kClassicBar = MakeTopology(false, 256 * kMiB, 8192 * kMiB);
// Unified: every byte is both device-local and host-visible, so the saturation
// comparison holds and only the unified flag refuses it.
const std::optional<DeviceMemoryTopology> kUnifiedTopology = MakeTopology(true, 8192 * kMiB, 8192 * kMiB);

// Every topology a device can report, for arms that must not read any of them.
const std::vector<std::optional<DeviceMemoryTopology>> kAllTopologies = {
    kNoTopology, kResizableBar, kClassicBar, kUnifiedTopology};

// The residency policy this branch replaces, transcribed verbatim from
// origin/main (VulkanBufferResidency.h: BufferIsGeometryStreamOnly plus the
// Upload arm that consumed it). Kept here so "the ineligible arm is
// byte-identical to today" is a computed equality rather than an argument about
// the shape of the gate.
BufferResidencyPolicy PolicyBeforeThisBranch(uint32_t bufferUsage, bool isIntegratedGpu)
{
    constexpr uint32_t kGeometry = kVertex | kIndex;
    constexpr uint32_t kGeometryCompanions =
        kGeometry | kTransferSrc | kTransferDst | kDeviceAddress | kAsBuildInput;
    const bool geometryStreamOnly =
        (bufferUsage & kGeometry) != 0 && (bufferUsage & ~kGeometryCompanions) == 0;

    const bool preferDeviceHeap =
        BufferHasDirectDeviceAccess(bufferUsage) && !isIntegratedGpu && !geometryStreamOnly;

    BufferResidencyPolicy policy{};
    policy.Usage = preferDeviceHeap ? VMA_MEMORY_USAGE_AUTO : VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    policy.Flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
    return policy;
}

// The mesh-pool usage masks without Storage (MeshGPURegistry.cpp, CreateBucketStreamPool): vertex or index, plus the
// device-address / AS-build-input pair added when ray query is available.
const std::vector<uint32_t> kMeshPoolUsages = {kVertex,
                                               kIndex,
                                               kVertex | kDeviceAddress | kAsBuildInput,
                                               kIndex | kDeviceAddress | kAsBuildInput};

// Every topology on which the gate refuses. The aperture sizes are the three
// the 460-report survey actually observed (214 / 246 / 256 MiB) against small
// and large cards alike — no absolute size was ever safe, so all of them are
// pinned rather than one representative.
const std::vector<std::optional<DeviceMemoryTopology>> kIneligibleTopologies = {
    kNoTopology,
    kUnifiedTopology,
    MakeTopology(false, 0, 0),
    MakeTopology(false, 214 * kMiB, 8192 * kMiB),
    MakeTopology(false, 246 * kMiB, 8192 * kMiB),
    MakeTopology(false, 256 * kMiB, 8192 * kMiB),
    MakeTopology(false, 214 * kMiB, 2048 * kMiB),
    MakeTopology(false, 246 * kMiB, 2048 * kMiB),
    MakeTopology(false, 256 * kMiB, 1024 * kMiB),
    // The carve-out shape the max-denominator gate used to grant: a genuine
    // 256 MiB classic BAR on a card small enough that the unmappable remainder
    // no longer dominates. Refused now, on the same terms as every other
    // classic BAR.
    MakeTopology(false, 256 * kMiB, 512 * kMiB)};

void SetEnvHeadless()
{
#if defined(_WIN32)
    _putenv_s("GE_HEADLESS_TEST", "1");
#else
    setenv("GE_HEADLESS_TEST", "1", 1);
#endif
}

// Null when no Vulkan device can be created (no ICD, no adapter, CI without a
// GPU). Callers GTEST_SKIP rather than fail — the policy layer above still runs.
std::unique_ptr<IDevice> CreateHeadlessDevice()
{
    SetEnvHeadless();
    DeviceDesc dd{};
    dd.preferredAPI = GraphicsAPI::Vulkan;
    dd.enableDynamicRendering = true;
    auto device = DeviceFactory::CreateDevice(dd);
    if (!device || !device->Initialize(dd))
        return nullptr;
    return device;
}

// A policy arm's VMA preferences on a discrete GPU with a classic BAR.
MemoryTypePreferences PreferencesOnClassicBar(BufferMemoryUsage memoryUsage, uint32_t engineUsage,
                                              VkBufferUsageFlags vkUsage)
{
    return ResolveMemoryTypePreferences(
        ResolveBufferResidencyPolicy(memoryUsage, engineUsage, kDiscrete, kClassicBar), vkUsage);
}

// The report's group with this debug name, or null.
const IDevice::BufferResidencyGroup* FindResidencyGroup(const IDevice::MemoryResidencyReport& report,
                                                        const std::string& name)
{
    for (const IDevice::BufferResidencyGroup& group : report.buffers)
    {
        if (group.name == name)
            return &group;
    }
    return nullptr;
}

// Log lines that contain a marker, from construction until destruction. The
// destructor puts the console back: a binary left with no sink is silent.
class CapturedLogLines
{
  public:
    explicit CapturedLogLines(std::string marker)
        : m_State(std::make_shared<State>())
    {
        m_State->Marker = std::move(marker);
        Logger::Log::Initialize({Logger::LogLevel::Info});
        auto sink = std::make_unique<Logger::CallbackSink>();
        sink->RegisterCallback(
            [state = m_State](const Logger::LogMessage& message)
            {
                if (message.Message.find(state->Marker) == std::string::npos)
                    return;
                std::lock_guard<std::mutex> lock(state->Mutex);
                state->Lines.push_back({message.Level, message.Message});
            });
        Logger::Log::AddSink(std::move(sink));
    }

    ~CapturedLogLines()
    {
        Logger::Log::ClearSinks();
        Logger::Log::Initialize({Logger::LogLevel::Info});
    }

    CapturedLogLines(const CapturedLogLines&) = delete;
    CapturedLogLines& operator=(const CapturedLogLines&) = delete;

    struct Line
    {
        Logger::LogLevel Level;
        std::string Text;
    };

    std::vector<Line> Take()
    {
        Logger::Log::Flush();
        std::lock_guard<std::mutex> lock(m_State->Mutex);
        return m_State->Lines;
    }

  private:
    struct State
    {
        std::string Marker;
        std::mutex Mutex;
        std::vector<Line> Lines;
    };
    std::shared_ptr<State> m_State;
};

} // namespace

// A buffer the GPU reads directly must not have DEVICE_LOCAL excluded from its
// candidate set: AUTO_PREFER_HOST marks DEVICE_LOCAL not-preferred, which is
// what kept every Upload buffer out of BAR VRAM.
TEST(BufferResidency, GpuReadUploadPrefersDeviceHeapOnDiscrete)
{
    // Looped over every topology on purpose: plain Upload must not read the
    // memory topology at all. Only UploadDeviceLocalPreferred does, and this is
    // the pin that keeps that arm from leaking into the general one.
    for (const auto& topology : kAllTopologies)
    {
        for (const uint32_t usage : {kStorage, kUniform, kStorage | kTransferDst, 0u})
        {
            const BufferResidencyPolicy policy =
                ResolveBufferResidencyPolicy(BufferMemoryUsage::Upload, usage, kDiscrete, topology);
            EXPECT_EQ(policy.Usage, VMA_MEMORY_USAGE_AUTO) << "usage bits " << usage;
            EXPECT_EQ(policy.Flags, VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT)
                << "usage bits " << usage;
        }
    }
}

// Staging exists to be copied out once. Preferring a device heap for it spends
// a scarce BAR window on bytes that are never re-read.
TEST(BufferResidency, TransferOnlyUploadStaysHostPreferred)
{
    for (const auto& topology : kAllTopologies)
    {
        for (const uint32_t usage : {kTransferSrc, kTransferDst, kTransferSrc | kTransferDst})
        {
            const BufferResidencyPolicy policy =
                ResolveBufferResidencyPolicy(BufferMemoryUsage::Upload, usage, kDiscrete, topology);
            EXPECT_EQ(policy.Usage, VMA_MEMORY_USAGE_AUTO_PREFER_HOST) << "usage bits " << usage;
        }
    }
}

// One physical pool: preferring DEVICE_LOCAL cannot win bandwidth there, and can
// only steer the allocation into a smaller carve-out where a driver exposes one.
TEST(BufferResidency, IntegratedGpuKeepsTheHostPreference)
{
    for (const auto& topology : kAllTopologies)
    {
        for (const uint32_t usage : {kStorage, kUniform, kVertex, 0u})
        {
            const BufferResidencyPolicy policy = ResolveBufferResidencyPolicy(
                BufferMemoryUsage::Upload, usage, kIntegrated, topology);
            EXPECT_EQ(policy.Usage, VMA_MEMORY_USAGE_AUTO_PREFER_HOST) << "usage bits " << usage;
        }
    }
}

// ALLOW_TRANSFER_INSTEAD demotes HOST_VISIBLE from required to preferred, so an
// Upload buffer could resolve to memory the engine cannot map. Every Upload
// caller here maps, so the flag must never appear — including on the
// device-preferring arm, where a caller might reasonably fear it does.
TEST(BufferResidency, UploadNeverAllowsTransferInstead)
{
    for (const BufferMemoryUsage memoryUsage :
         {BufferMemoryUsage::Upload, BufferMemoryUsage::UploadDeviceLocalPreferred})
    {
        for (const auto& topology : kAllTopologies)
        {
            for (const bool integrated : {kDiscrete, kIntegrated})
            {
                for (const uint32_t usage : {kStorage, kTransferSrc, kVertex, 0u})
                {
                    const BufferResidencyPolicy policy = ResolveBufferResidencyPolicy(
                        memoryUsage, usage, integrated, topology);
                    EXPECT_EQ(policy.Flags &
                                  VMA_ALLOCATION_CREATE_HOST_ACCESS_ALLOW_TRANSFER_INSTEAD_BIT,
                              0u);
                }
            }
        }
    }
}

// The CPU reads these. HOST_ACCESS_RANDOM is what asks VMA for a cached type;
// SEQUENTIAL_WRITE would ask for the write-combined type instead.
TEST(BufferResidency, ReadbackAsksForRandomHostAccess)
{
    for (const bool integrated : {kDiscrete, kIntegrated})
    {
        const BufferResidencyPolicy policy = ResolveBufferResidencyPolicy(
            BufferMemoryUsage::Readback, kStorage | kTransferDst, integrated, kResizableBar);
        EXPECT_EQ(policy.Usage, VMA_MEMORY_USAGE_AUTO_PREFER_HOST);
        EXPECT_EQ(policy.Flags, VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT);
    }
}

TEST(BufferResidency, DeviceLocalAndAutoPreferTheDeviceHeap)
{
    for (const BufferMemoryUsage memoryUsage :
         {BufferMemoryUsage::DeviceLocal, BufferMemoryUsage::Auto})
    {
        const BufferResidencyPolicy policy =
            ResolveBufferResidencyPolicy(memoryUsage, kStorage, kDiscrete, kResizableBar);
        EXPECT_EQ(policy.Usage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE);
        EXPECT_EQ(policy.Flags, 0u);
    }
}

TEST(BufferResidency, UsageWithNoBitsCountsAsDeviceAccess)
{
    // CreateBuffer turns a zero usage mask into storage + uniform, so the GPU
    // does read it.
    EXPECT_TRUE(BufferHasDirectDeviceAccess(0u));
    EXPECT_FALSE(BufferHasDirectDeviceAccess(kTransferSrc | kTransferDst));
    EXPECT_TRUE(BufferHasDirectDeviceAccess(kTransferSrc | kStorage));
}

// The gate, and the whole of it: no size constant, only the question of whether
// the CPU-writable device-local window IS the device-local heap.
TEST(BufferResidency, FullyHostWritableDeviceLocalPredicate)
{
    // Resizable BAR / SAM: the host-visible type is backed by the VRAM heap, so
    // the two numbers are the same heap's size.
    EXPECT_TRUE(DeviceLocalMemoryIsFullyHostWritable(kResizableBar));

    // A classic BAR is a small separate heap. This is the case the gate exists
    // for: the window is a scarce shared aperture, so mesh pools must not be
    // allowed to compete for it.
    EXPECT_FALSE(DeviceLocalMemoryIsFullyHostWritable(kClassicBar));

    // A backend that does not walk its heaps keeps today's behaviour. Reading a
    // disengaged optional as "0 >= 0" would classify every unimplemented backend
    // as fully host-writable, which is the failure the optional exists to make
    // impossible.
    EXPECT_FALSE(DeviceLocalMemoryIsFullyHostWritable(kNoTopology));

    // Unified memory satisfies the comparison and must still be refused: there
    // is no separate device-local heap to move bytes into.
    EXPECT_FALSE(DeviceLocalMemoryIsFullyHostWritable(kUnifiedTopology));

    // A device reporting no device-local heap at all is not a device whose
    // window covers it.
    EXPECT_FALSE(DeviceLocalMemoryIsFullyHostWritable(MakeTopology(false, 0, 0)));

    // Partial BAR resize (firmware exposing 512 MB / 1 GB / 2 GB steps) is
    // deliberately refused rather than cut at some fraction. Conservative:
    // forgoes a win, never risks the contention.
    EXPECT_FALSE(DeviceLocalMemoryIsFullyHostWritable(MakeTopology(false, 2048 * kMiB, 8192 * kMiB)));

    // Strictly greater is eligible too: a device exposing a host-visible
    // device-local heap larger than its largest single device-local heap has no
    // scarce aperture to protect.
    EXPECT_TRUE(DeviceLocalMemoryIsFullyHostWritable(MakeTopology(false, 16384 * kMiB, 8192 * kMiB)));
}

// The mesh-pool arm. Granted only where the window is the heap; everywhere else
// it resolves exactly as Upload did before this value existed, which is what
// keeps every other device byte-identical.
TEST(BufferResidency, DeviceLocalPreferredUploadIsGrantedOnlyWhenTheWindowIsTheHeap)
{
    // Every usage mask that CreateBucketStreamPool sets: vertex or index, Storage on the pools that compute skinning reads,
    // and the device-address / AS-build-input pair under ray query. kVertex | kTransferDst pins a bit that no pool sets.
    const std::vector<uint32_t> poolUsages = {kVertex,
                                              kVertex | kStorage,
                                              kIndex,
                                              kVertex | kDeviceAddress | kAsBuildInput,
                                              kVertex | kStorage | kDeviceAddress | kAsBuildInput,
                                              kIndex | kDeviceAddress | kAsBuildInput,
                                              kVertex | kTransferDst};

    for (const uint32_t usage : poolUsages)
    {
        EXPECT_EQ(ResolveBufferResidencyPolicy(BufferMemoryUsage::UploadDeviceLocalPreferred,
                                               usage, kDiscrete, kResizableBar).Usage,
                  VMA_MEMORY_USAGE_AUTO)
            << "usage bits " << usage;

        for (const auto& refused : {kClassicBar, kNoTopology, kUnifiedTopology})
        {
            EXPECT_EQ(ResolveBufferResidencyPolicy(BufferMemoryUsage::UploadDeviceLocalPreferred,
                                                   usage, kDiscrete, refused).Usage,
                      VMA_MEMORY_USAGE_AUTO_PREFER_HOST)
                << "usage bits " << usage;
        }
    }
}

// The invariant the value's whole contract rests on: the preference changes
// where the bytes land and nothing else. Both arms must ask for the same host
// access, or a caller would need a fallback path for its mapping.
TEST(BufferResidency, DeviceLocalPreferredUploadNeverLosesHostAccess)
{
    for (const auto& topology : kAllTopologies)
    {
        const BufferResidencyPolicy policy = ResolveBufferResidencyPolicy(
            BufferMemoryUsage::UploadDeviceLocalPreferred, kVertex, kDiscrete, topology);
        EXPECT_EQ(policy.Flags, VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
        // Never AUTO_PREFER_DEVICE: that branch of VMA's resolver drops
        // HOST_VISIBLE from required to merely preferred.
        EXPECT_NE(policy.Usage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE);
    }
}

// Geometry bits no longer carry a policy of their own. Mesh pools declare their
// shape through the memory usage, so plain Upload with geometry-only bits now
// follows the same rule as every other GPU-read Upload buffer instead of a
// special case that inferred "this is a mesh pool" from a usage mask.
TEST(BufferResidency, GeometryBitsNoLongerGetTheirOwnUploadPolicy)
{
    for (const uint32_t usage : {kVertex,
                                 kIndex,
                                 kVertex | kTransferDst,
                                 kVertex | kDeviceAddress | kAsBuildInput,
                                 kIndex | kDeviceAddress | kAsBuildInput})
    {
        const BufferResidencyPolicy policy = ResolveBufferResidencyPolicy(
            BufferMemoryUsage::Upload, usage, kDiscrete, kClassicBar);
        EXPECT_EQ(policy.Usage, VMA_MEMORY_USAGE_AUTO) << "usage bits " << usage;
        EXPECT_EQ(policy.Flags, VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT)
            << "usage bits " << usage;
    }
}

// ===========================================================================
// The INELIGIBLE arm — classic BAR / ReBAR disabled in firmware / a backend
// that reports no topology. This is the arm nobody here can put on hardware, so
// it is pinned by equality against the policy this branch deletes rather than
// by inspection.
// ===========================================================================

// Byte-identical, computed: for every mesh-pool usage mask on every topology
// the gate refuses, the requested VMA usage AND flags must equal what
// origin/main produced for the same buffer.
TEST(BufferResidencyIneligibleArm, MeshPoolPolicyEqualsThePreBranchPolicyExactly)
{
    for (const auto& topology : kIneligibleTopologies)
    {
        for (const uint32_t usage : kMeshPoolUsages)
        {
            const BufferResidencyPolicy before = PolicyBeforeThisBranch(usage, kDiscrete);
            const BufferResidencyPolicy after = ResolveBufferResidencyPolicy(
                BufferMemoryUsage::UploadDeviceLocalPreferred, usage, kDiscrete, topology);

            EXPECT_EQ(after.Usage, before.Usage) << "usage bits " << usage;
            EXPECT_EQ(after.Flags, before.Flags) << "usage bits " << usage;
            // Stated absolutely as well as relatively, so a change to the
            // transcribed pre-branch policy cannot make this pass vacuously.
            EXPECT_EQ(after.Usage, VMA_MEMORY_USAGE_AUTO_PREFER_HOST) << "usage bits " << usage;
            EXPECT_EQ(after.Flags, VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT)
                << "usage bits " << usage;
        }
    }
}

// The same equality on an integrated part, where the Upload arm's own
// integrated guard and the gate's wider unified guard both have to agree.
TEST(BufferResidencyIneligibleArm, IntegratedMeshPoolPolicyEqualsThePreBranchPolicy)
{
    for (const auto& topology : kIneligibleTopologies)
    {
        for (const uint32_t usage : kMeshPoolUsages)
        {
            EXPECT_EQ(ResolveBufferResidencyPolicy(BufferMemoryUsage::UploadDeviceLocalPreferred,
                                                   usage, kIntegrated, topology).Usage,
                      PolicyBeforeThisBranch(usage, kIntegrated).Usage)
                << "usage bits " << usage;
        }
    }
}

// The control that keeps the equality above from being vacuous: on an eligible
// device the two policies must DIFFER, or the pin would pass even if the branch
// did nothing.
TEST(BufferResidencyIneligibleArm, EligibleArmDiffersFromThePreBranchPolicy)
{
    for (const uint32_t usage : kMeshPoolUsages)
    {
        const BufferResidencyPolicy before = PolicyBeforeThisBranch(usage, kDiscrete);
        const BufferResidencyPolicy after = ResolveBufferResidencyPolicy(
            BufferMemoryUsage::UploadDeviceLocalPreferred, usage, kDiscrete, kResizableBar);

        EXPECT_EQ(before.Usage, VMA_MEMORY_USAGE_AUTO_PREFER_HOST) << "usage bits " << usage;
        EXPECT_EQ(after.Usage, VMA_MEMORY_USAGE_AUTO) << "usage bits " << usage;
        EXPECT_NE(after.Usage, before.Usage) << "usage bits " << usage;
    }
}

// The one place the ineligible arm is NOT byte-identical: plain Upload with
// geometry-only bits. Three callers in the tree have that shape and all three
// are test-only — Tests/Rendering/MaterialLitCubeTests.cpp (a cube VB and IB)
// and DeviceMemoryTopologyTests.cpp's own observation buffer — so shipped code
// is byte-identical and this is the pin that will notice when a shipped caller
// reappears.
TEST(BufferResidencyIneligibleArm, PlainGeometryOnlyUploadNoLongerMatchesThePreBranchPolicy)
{
    for (const uint32_t usage : kMeshPoolUsages)
    {
        const BufferResidencyPolicy before = PolicyBeforeThisBranch(usage, kDiscrete);
        const BufferResidencyPolicy after =
            ResolveBufferResidencyPolicy(BufferMemoryUsage::Upload, usage, kDiscrete, kClassicBar);

        EXPECT_EQ(before.Usage, VMA_MEMORY_USAGE_AUTO_PREFER_HOST) << "usage bits " << usage;
        EXPECT_EQ(after.Usage, VMA_MEMORY_USAGE_AUTO)
            << "a geometry-only Upload buffer would now spend the classic BAR window; usage bits "
            << usage;
    }
}

// A buffer the shaders read as a uniform or storage buffer gets the device
// heap. Covers the per-frame upload ring's own usage mask, which pairs Vertex
// with Uniform|Storage.
TEST(BufferResidency, ShaderReadableUploadStillPrefersTheDeviceHeap)
{
    for (const uint32_t usage : {kUniform,
                                 kStorage,
                                 kVertex | kStorage,
                                 kUniform | kStorage | kVertex | kTransferSrc,
                                 kIndex | kIndirect})
    {
        const BufferResidencyPolicy policy =
            ResolveBufferResidencyPolicy(BufferMemoryUsage::Upload, usage, kDiscrete, kResizableBar);
        EXPECT_EQ(policy.Usage, VMA_MEMORY_USAGE_AUTO) << "usage bits " << usage;
    }
}

// The whole change is only safe because HOST_VISIBLE stays a hard requirement.
// If a driver or a VMA upgrade ever breaks that, this fails before anything
// dereferences a null mapping.
TEST(BufferResidency, MappedUploadBufferIsStillMappable)
{
    auto device = CreateHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    auto* vk = static_cast<VulkanDevice*>(device.get());

    BufferDesc desc{};
    desc.size = 64 * 1024;
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    desc.memoryUsage = BufferMemoryUsage::Upload;
    desc.flags = BufferCreateFlags::PersistentlyMapped;
    desc.debugName = "ResidencyTest_UploadMapped";
    const BufferHandle buffer = device->CreateBuffer(desc);
    ASSERT_TRUE(buffer.IsValid());

    const VkMemoryPropertyFlags resolved = vk->GetBufferResolvedMemoryProperties(buffer);
    EXPECT_NE(resolved & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0u)
        << "Upload resolved to a non-host-visible type; every mapped write would fault";

    void* mapped = device->MapBuffer(buffer);
    ASSERT_NE(mapped, nullptr);
    const std::vector<uint8_t> pattern(desc.size, 0xA5);
    std::memcpy(mapped, pattern.data(), pattern.size());
    device->UnmapBuffer(buffer);

    device->DestroyBuffer(buffer);
}

// The mesh-pool shape on the real device: it must stay MAPPABLE. That is the
// whole precondition — both arms of the gate keep HOST_VISIBLE required, and a
// pool that lost its mapping would fault on the next write.
//
// Coherence is deliberately NOT asserted. Every byte written into pool memory
// goes through MeshGPURegistry::UploadMesh -> IDevice::UpdateBuffer, whose
// persistent-map branch calls vmaFlushAllocation after the memcpy;
// VmaAllocator_T::GetFlushOrInvalidateRange gates the flush on
// IsMemoryTypeNonCoherent, so vkFlushMappedMemoryRanges is issued exactly when
// the resolved type needs it and skipped otherwise. A non-coherent
// DEVICE_LOCAL|HOST_VISIBLE type is therefore correct on this write path, and
// requiring coherence here would reject hardware the engine handles. VMA does
// not ask for it either: the AUTO / AUTO_PREFER_HOST + SEQUENTIAL_WRITE branch
// of FindMemoryPreferences sets HOST_VISIBLE required and HOST_CACHED
// not-preferred, and names HOST_COHERENT nowhere.
TEST(BufferResidency, MeshPoolShapedUploadStaysMappable)
{
    auto device = CreateHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    auto* vk = static_cast<VulkanDevice*>(device.get());

    BufferDesc desc{};
    desc.size = 4 * 1024 * 1024;
    desc.usage = static_cast<uint32_t>(BufferUsage::Vertex);
    desc.memoryUsage = BufferMemoryUsage::UploadDeviceLocalPreferred;
    desc.flags = BufferCreateFlags::PersistentlyMapped;
    desc.debugName = "ResidencyTest_MeshPoolShaped";
    const BufferHandle buffer = device->CreateBuffer(desc);
    ASSERT_TRUE(buffer.IsValid());

    const VkMemoryPropertyFlags resolved = vk->GetBufferResolvedMemoryProperties(buffer);
    const IDevice::BufferMemoryResidency residency = device->GetBufferMemoryResidency(buffer);
    const auto& topology = device->GetCapabilities().memoryTopology;

    // Recorded, not asserted: whether this lands device-local is a property of
    // the machine the test runs on. The gate's decision is asserted against the
    // topology below, which is the part that must agree everywhere.
    std::cout << "[ residency ] mesh-pool-shaped Upload resolved flags=0x" << std::hex << resolved
              << std::dec << " deviceLocal=" << residency.deviceLocal
              << " hostVisible=" << residency.hostVisible
              << " hostCoherent=" << residency.hostCoherent
              << " heapIndex=" << residency.heapIndex
              << " eligible=" << DeviceLocalMemoryIsFullyHostWritable(topology) << std::endl;

    EXPECT_NE(resolved & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0u)
        << "mesh pool resolved to non-host-visible memory; every mapped write would fault";

    // The gate is an observation, so it is checked against one: on an eligible
    // device the pool must actually be device-local, not merely asked to be.
    if (residency.reported && DeviceLocalMemoryIsFullyHostWritable(topology))
    {
        EXPECT_TRUE(residency.deviceLocal)
            << "device reports a fully host-writable device-local heap, but the pool did not land in it";
    }

    void* mapped = device->MapBuffer(buffer);
    ASSERT_NE(mapped, nullptr);
    const std::vector<uint8_t> pattern(desc.size, 0x5A);
    std::memcpy(mapped, pattern.data(), pattern.size());
    device->UnmapBuffer(buffer);

    device->DestroyBuffer(buffer);
}

// Transfer-only staging must not be pulled into a device heap by the change
// above — its bytes are copied out once.
TEST(BufferResidency, StagingUploadStaysHostVisible)
{
    auto device = CreateHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    auto* vk = static_cast<VulkanDevice*>(device.get());

    BufferDesc desc{};
    desc.size = 4096;
    desc.usage = static_cast<uint32_t>(BufferUsage::TransferSrc);
    desc.memoryUsage = BufferMemoryUsage::Upload;
    desc.flags = BufferCreateFlags::PersistentlyMapped;
    desc.debugName = "ResidencyTest_Staging";
    const BufferHandle buffer = device->CreateBuffer(desc);
    ASSERT_TRUE(buffer.IsValid());

    const VkMemoryPropertyFlags resolved = vk->GetBufferResolvedMemoryProperties(buffer);
    EXPECT_NE(resolved & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0u);

    device->DestroyBuffer(buffer);
}

// Readback buffers are read by the CPU, so they must land in a cached type
// wherever the device exposes one. Skipped on devices that expose none
// (HOST_CACHED is not universal — VMA's own comment cites Raspberry Pi).
TEST(BufferResidency, ReadbackResolvesToAHostCachedTypeWhenOneExists)
{
    auto device = CreateHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    auto* vk = static_cast<VulkanDevice*>(device.get());

    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(vk->GetVkPhysicalDevice(), &memProps);
    bool deviceHasCachedType = false;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
    {
        const VkMemoryPropertyFlags flags = memProps.memoryTypes[i].propertyFlags;
        if ((flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0 &&
            (flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0)
        {
            deviceHasCachedType = true;
            break;
        }
    }
    if (!deviceHasCachedType)
        GTEST_SKIP() << "Device exposes no host-cached memory type";

    BufferDesc desc{};
    desc.size = 256 * 1024;
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage) |
                 static_cast<uint32_t>(BufferUsage::TransferDst);
    desc.memoryUsage = BufferMemoryUsage::Readback;
    desc.flags = BufferCreateFlags::PersistentlyMapped;
    desc.debugName = "ResidencyTest_Readback";
    const BufferHandle buffer = device->CreateBuffer(desc);
    ASSERT_TRUE(buffer.IsValid());

    const VkMemoryPropertyFlags resolved = vk->GetBufferResolvedMemoryProperties(buffer);
    // Coherence is reported, not asserted: a host-cached type need not be
    // coherent, and MapBuffer invalidates before every read. It is recorded
    // because UnmapBuffer does NOT flush, so a CPU *write* into a Readback
    // buffer relies on the resolved type being coherent.
    std::cout << "[ residency ] Readback resolved flags=0x" << std::hex << resolved << std::dec
              << " hostCached=" << ((resolved & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0)
              << " hostCoherent=" << ((resolved & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0)
              << std::endl;
    EXPECT_NE(resolved & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0u);
    EXPECT_NE(resolved & VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0u)
        << "Readback landed in uncached memory; the CPU-side copy reads write-combined bytes";

    device->DestroyBuffer(buffer);
}

// Reports the resolved type for a GPU-read Upload buffer. On a discrete part
// with a usable BAR the DEVICE_LOCAL bit is the point of the change; a part
// without one legitimately reports system RAM, so this records rather than
// asserts residency and only enforces the mappability invariant.
TEST(BufferResidency, ReportsResolvedUploadResidency)
{
    auto device = CreateHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    auto* vk = static_cast<VulkanDevice*>(device.get());

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(vk->GetVkPhysicalDevice(), &props);

    BufferDesc desc{};
    desc.size = 1024 * 1024;
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    desc.memoryUsage = BufferMemoryUsage::Upload;
    desc.debugName = "ResidencyTest_UploadResidency";
    const BufferHandle buffer = device->CreateBuffer(desc);
    ASSERT_TRUE(buffer.IsValid());

    const VkMemoryPropertyFlags resolved = vk->GetBufferResolvedMemoryProperties(buffer);
    std::cout << "[ residency ] " << props.deviceName << " deviceType=" << props.deviceType
              << " GPU-read Upload resolved flags=0x" << std::hex << resolved << std::dec
              << " deviceLocal=" << ((resolved & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0)
              << " hostVisible=" << ((resolved & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0)
              << " hostCached=" << ((resolved & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0)
              << std::endl;

    EXPECT_NE(resolved & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0u);

    device->DestroyBuffer(buffer);
}

// The preferences VMA derives from each policy arm (vk_mem_alloc.h,
// FindMemoryPreferences). The spill line compares the received type against them.
TEST(BufferResidency, MemoryTypePreferencesMirrorVmaForEveryPolicyArm)
{
    constexpr VkBufferUsageFlags kTransfer = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    constexpr VkBufferUsageFlags kGpuRead = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | kTransfer;
    constexpr VkMemoryPropertyFlags kHostVisible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    constexpr VkMemoryPropertyFlags kDeviceLocal = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    constexpr VkMemoryPropertyFlags kHostCached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    constexpr VkMemoryPropertyFlags kUncachedAmd = VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD;
    const MemoryTypePreferences upload = PreferencesOnClassicBar(BufferMemoryUsage::Upload, kStorage, kGpuRead);
    EXPECT_EQ(upload.Required, kHostVisible);
    EXPECT_EQ(upload.Preferred, kDeviceLocal);
    EXPECT_EQ(upload.NotPreferred, kHostCached | kUncachedAmd);

    // Staging turns DEVICE_LOCAL away with or without the device-address bit
    // that the descriptor-buffer path adds to every buffer.
    for (const VkBufferUsageFlags vkUsage : {kTransfer, kTransfer | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT})
    {
        const MemoryTypePreferences staging = PreferencesOnClassicBar(BufferMemoryUsage::Upload, kTransferSrc, vkUsage);
        EXPECT_EQ(staging.Required, kHostVisible) << "vkUsage " << vkUsage;
        EXPECT_EQ(staging.Preferred, 0u) << "vkUsage " << vkUsage;
        EXPECT_EQ(staging.NotPreferred, kDeviceLocal | kHostCached | kUncachedAmd) << "vkUsage " << vkUsage;
    }

    const MemoryTypePreferences readback = PreferencesOnClassicBar(BufferMemoryUsage::Readback, kStorage, kGpuRead);
    EXPECT_EQ(readback.Required, kHostVisible);
    EXPECT_EQ(readback.Preferred, kHostCached);
    EXPECT_EQ(readback.NotPreferred, kUncachedAmd);

    const MemoryTypePreferences deviceLocal = PreferencesOnClassicBar(BufferMemoryUsage::DeviceLocal, kStorage, kGpuRead);
    EXPECT_EQ(deviceLocal.Required, 0u);
    EXPECT_EQ(deviceLocal.Preferred, kDeviceLocal);
    EXPECT_EQ(deviceLocal.NotPreferred, kUncachedAmd);
}

// A buffer the allocator cannot place is refused with one Error line that names
// it, its size and the result, and states the fix.
TEST(BufferResidency, FailedBufferCreationLogsTheBufferAndTheFix)
{
    auto device = CreateHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    CapturedLogLines lines("ResidencyTest_TooLarge");
    BufferDesc desc{};
    desc.size = 1ull << 50; // 1 PiB: larger than any heap
    desc.usage = kStorage;
    desc.memoryUsage = BufferMemoryUsage::DeviceLocal;
    desc.debugName = "ResidencyTest_TooLarge";
    const BufferHandle buffer = device->CreateBuffer(desc);
    EXPECT_FALSE(buffer.IsValid());

    const std::vector<CapturedLogLines::Line> captured = lines.Take();
    ASSERT_EQ(captured.size(), 1u) << "one line per failed creation";
    EXPECT_EQ(captured[0].Level, Logger::LogLevel::Error);
    EXPECT_NE(captured[0].Text.find("1125899906842624 B, DeviceLocal"), std::string::npos) << captured[0].Text;
    EXPECT_NE(captured[0].Text.find("vmaCreateBuffer returned VK_ERROR_"), std::string::npos) << captured[0].Text;
    EXPECT_NE(captured[0].Text.find("Lower the capacity"), std::string::npos) << captured[0].Text;
}

// The memory report groups live buffers by debug name and landing, and states
// for each group how UpdateBuffer writes it.
TEST(BufferResidency, MemoryReportGroupsLiveBuffersByNameAndLanding)
{
    auto device = CreateHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    BufferDesc upload{};
    upload.size = 64 * 1024;
    upload.usage = kStorage;
    upload.memoryUsage = BufferMemoryUsage::Upload;
    upload.debugName = "ResidencyTest_ReportUpload";
    const BufferHandle first = device->CreateBuffer(upload);
    upload.size = 32 * 1024;
    const BufferHandle second = device->CreateBuffer(upload);
    BufferDesc deviceLocal = upload;
    deviceLocal.memoryUsage = BufferMemoryUsage::DeviceLocal;
    deviceLocal.debugName = "ResidencyTest_ReportDeviceLocal";
    const BufferHandle third = device->CreateBuffer(deviceLocal);
    ASSERT_TRUE(first.IsValid() && second.IsValid() && third.IsValid());

    const IDevice::MemoryResidencyReport report = device->GetMemoryResidencyReport();
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(static_cast<VulkanDevice*>(device.get())->GetVkPhysicalDevice(), &memProps);
    ASSERT_EQ(report.heaps.size(), memProps.memoryHeapCount);
    for (uint32_t heap = 0; heap < memProps.memoryHeapCount; ++heap)
        EXPECT_EQ(report.heaps[heap].sizeBytes, memProps.memoryHeaps[heap].size) << "heap " << heap;

    const IDevice::BufferResidencyGroup* uploads = FindResidencyGroup(report, "ResidencyTest_ReportUpload");
    ASSERT_NE(uploads, nullptr);
    EXPECT_EQ(uploads->count, 2u) << "two buffers of one name and one landing are one group";
    EXPECT_EQ(uploads->totalBytes, 96u * 1024u);
    EXPECT_TRUE(uploads->residency.hostVisible);
    EXPECT_FALSE(uploads->residency.writesStaged);
    EXPECT_EQ(uploads->residency.memoryTypeIndex, device->GetBufferMemoryResidency(first).memoryTypeIndex);

    const IDevice::BufferResidencyGroup* deviceLocals = FindResidencyGroup(report, "ResidencyTest_ReportDeviceLocal");
    ASSERT_NE(deviceLocals, nullptr);
    EXPECT_EQ(deviceLocals->count, 1u);
    EXPECT_TRUE(deviceLocals->residency.writesStaged);

    device->DestroyBuffer(first);
    device->DestroyBuffer(second);
    device->DestroyBuffer(third);
}


// For each policy arm on the running device, the type that the spill check takes as
// VMA's first choice is the type that VMA itself picks for the same request.
TEST(BufferResidency, FirstChoiceMatchesTheAllocatorOnThisDevice)
{
    auto device = CreateHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    auto* vk = static_cast<VulkanDevice*>(device.get());
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(vk->GetVkPhysicalDevice(), &memProps);
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(vk->GetVkPhysicalDevice(), &props);
    const bool integrated = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    const std::optional<DeviceMemoryTopology>& topology = device->GetCapabilities().memoryTopology;

    constexpr VkBufferUsageFlags kTransfer = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    struct Arm
    {
        const char* Name;
        BufferMemoryUsage MemoryUsage;
        uint32_t EngineUsage;
        VkBufferUsageFlags VkUsage;
    };
    std::vector<Arm> arms = {
        {"GPU-read Upload", BufferMemoryUsage::Upload, kStorage, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | kTransfer},
        {"staging Upload", BufferMemoryUsage::Upload, kTransferSrc, kTransfer},
        {"Readback", BufferMemoryUsage::Readback, kStorage | kTransferDst, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | kTransfer},
        {"DeviceLocal", BufferMemoryUsage::DeviceLocal, kStorage, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | kTransfer},
        {"mesh pool", BufferMemoryUsage::UploadDeviceLocalPreferred, kVertex, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | kTransfer},
    };
    if (device->GetCapabilities().supportsBufferDeviceAddress)
        arms.push_back({"staging Upload with device address", BufferMemoryUsage::Upload, kTransferSrc,
                        kTransfer | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT});

    for (const Arm& arm : arms)
    {
        const BufferResidencyPolicy policy =
            ResolveBufferResidencyPolicy(arm.MemoryUsage, arm.EngineUsage, integrated, topology);
        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = 64 * 1024;
        bufferInfo.usage = arm.VkUsage;
        bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VmaAllocationCreateInfo createInfo{};
        createInfo.usage = policy.Usage;
        createInfo.flags = policy.Flags;
        uint32_t vmaType = UINT32_MAX;
        ASSERT_EQ(vmaFindMemoryTypeIndexForBufferInfo(vk->GetVmaAllocator(), &bufferInfo, &createInfo, &vmaType),
                  VK_SUCCESS)
            << arm.Name;

        VkBuffer probe = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateBuffer(vk->GetVkDevice(), &bufferInfo, nullptr, &probe), VK_SUCCESS) << arm.Name;
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(vk->GetVkDevice(), probe, &requirements);
        vkDestroyBuffer(vk->GetVkDevice(), probe, nullptr);

        const BufferPlacement placement = ClassifyBufferPlacement(
            memProps, requirements.memoryTypeBits, ResolveMemoryTypePreferences(policy, arm.VkUsage), vmaType);
        EXPECT_EQ(placement.FirstChoiceType, vmaType) << arm.Name;
        EXPECT_FALSE(placement.Spilled) << arm.Name;
    }
}

namespace
{
// A headless device created with GE_VK_HOST_WINDOW set to `value`; the variable is unset again after.
std::unique_ptr<IDevice> CreateHeadlessDeviceWithHostWindow(const char* value)
{
#if defined(_WIN32)
    _putenv_s("GE_VK_HOST_WINDOW", value);
#else
    setenv("GE_VK_HOST_WINDOW", value, 1);
#endif
    std::unique_ptr<IDevice> device = CreateHeadlessDevice();
#if defined(_WIN32)
    _putenv_s("GE_VK_HOST_WINDOW", "");
#else
    unsetenv("GE_VK_HOST_WINDOW");
#endif
    return device;
}

// The largest heap that a DEVICE_LOCAL and HOST_VISIBLE type uses, or 0.
uint64_t LargestWindowHeapBytes(const VkPhysicalDeviceMemoryProperties& memProps)
{
    const uint32_t windowBits = HostWindowMemoryTypeBits(memProps);
    uint64_t largest = 0;
    for (uint32_t type = 0; type < memProps.memoryTypeCount; ++type)
    {
        if ((windowBits & (1u << type)) != 0)
            largest = std::max<uint64_t>(largest, memProps.memoryHeaps[memProps.memoryTypes[type].heapIndex].size);
    }
    return largest;
}

// Bytes of the report's live buffers in DEVICE_LOCAL and HOST_VISIBLE memory: what the device counts.
uint64_t WindowBytesInReport(const IDevice::MemoryResidencyReport& report)
{
    uint64_t bytes = 0;
    for (const IDevice::BufferResidencyGroup& group : report.buffers)
    {
        if (group.residency.deviceLocal && group.residency.hostVisible)
            bytes += group.totalBytes;
    }
    return bytes;
}
} // namespace

// GE_VK_HOST_WINDOW takes "device" (or nothing), "none" or a window size in MiB.
// Anything else is refused, and the device then runs as "device".
TEST(BufferResidencyHostWindow, TheSwitchTakesDeviceNoneOrASizeAndRefusesTheRest)
{
    using Kind = HostWindowEmulation::Kind;
    EXPECT_EQ(ParseHostWindowEmulation(nullptr)->EmulationKind, Kind::Device);
    EXPECT_EQ(ParseHostWindowEmulation("")->EmulationKind, Kind::Device);
    EXPECT_EQ(ParseHostWindowEmulation("device")->EmulationKind, Kind::Device);
    EXPECT_EQ(ParseHostWindowEmulation("none")->EmulationKind, Kind::None);
    const std::optional<HostWindowEmulation> sized = ParseHostWindowEmulation("214");
    ASSERT_TRUE(sized.has_value());
    EXPECT_EQ(sized->EmulationKind, Kind::Size);
    EXPECT_EQ(sized->WindowBytes, 214 * kMiB);
    EXPECT_EQ(DescribeHostWindowEmulation(*sized), "214 MiB");
    EXPECT_TRUE(ParseHostWindowEmulation("1048576").has_value());
    for (const char* refused : {"0", "1048577", "-214", "214MiB", " 214", "small", "NONE"})
        EXPECT_FALSE(ParseHostWindowEmulation(refused).has_value()) << refused;
}

// With the switch unset, every policy input and the memory-type mask are what
// they are without the switch, on every device class: no allocation changes.
TEST(BufferResidencyHostWindow, DeviceLeavesEveryRequestAsItIs)
{
    const HostWindowEmulation device{};
    for (const auto& topology : {kResizableBar, kClassicBar, kUnifiedTopology})
    {
        const DeviceMemoryTopology emulated = EmulateHostWindow(*topology, device);
        EXPECT_EQ(emulated.largestHostVisibleDeviceLocalHeapBytes, topology->largestHostVisibleDeviceLocalHeapBytes);
        EXPECT_EQ(emulated.deviceLocalHeapBytesTotal, topology->deviceLocalHeapBytesTotal);
        EXPECT_EQ(emulated.isUnifiedMemory, topology->isUnifiedMemory);
        for (const BufferMemoryUsage memoryUsage :
             {BufferMemoryUsage::Auto, BufferMemoryUsage::DeviceLocal, BufferMemoryUsage::Upload,
              BufferMemoryUsage::Readback, BufferMemoryUsage::UploadDeviceLocalPreferred})
        {
            for (const uint32_t usage : {kStorage, kVertex, kIndex, kTransferSrc, 0u})
            {
                for (const bool integrated : {kDiscrete, kIntegrated})
                {
                    const BufferResidencyPolicy before =
                        ResolveBufferResidencyPolicy(memoryUsage, usage, integrated, topology);
                    const BufferResidencyPolicy after = ResolveBufferResidencyPolicy(
                        memoryUsage, usage, integrated, std::optional<DeviceMemoryTopology>(emulated));
                    EXPECT_EQ(before.Usage, after.Usage);
                    EXPECT_EQ(before.Flags, after.Flags);
                }
            }
        }
    }
    // 0 is VMA's "every memory type", the value a default VmaAllocationCreateInfo holds.
    for (const uint64_t inUse : {0ull, 1ull << 30, 1ull << 40})
        EXPECT_EQ(EmulatedMemoryTypeBits(device, 0b1000u, inUse, 1ull << 30), 0u);
}

// A sized window makes a full-window device read as a classic BAR, so the mesh
// pools take the host arm; "none" leaves no window at all.
TEST(BufferResidencyHostWindow, ASizeAndNoneClassifyTheDeviceAsASeparateWindow)
{
    const HostWindowEmulation sized{HostWindowEmulation::Kind::Size, 214 * kMiB};
    const DeviceMemoryTopology small = EmulateHostWindow(*kResizableBar, sized);
    EXPECT_EQ(small.largestHostVisibleDeviceLocalHeapBytes, 214 * kMiB);
    EXPECT_FALSE(DeviceLocalMemoryIsFullyHostWritable(small));
    EXPECT_EQ(ResolveBufferResidencyPolicy(BufferMemoryUsage::UploadDeviceLocalPreferred, kVertex, kDiscrete, small)
                  .Usage,
              VMA_MEMORY_USAGE_AUTO_PREFER_HOST);

    const DeviceMemoryTopology none =
        EmulateHostWindow(*kResizableBar, HostWindowEmulation{HostWindowEmulation::Kind::None, 0});
    EXPECT_EQ(none.largestHostVisibleDeviceLocalHeapBytes, 0u);
    EXPECT_FALSE(DeviceLocalMemoryIsFullyHostWritable(none));

    // A device whose window is already smaller keeps it.
    const DeviceMemoryTopology tiny = EmulateHostWindow(*MakeTopology(false, 128 * kMiB, 8192 * kMiB), sized);
    EXPECT_EQ(tiny.largestHostVisibleDeviceLocalHeapBytes, 128 * kMiB);
}

// A sized window refuses the window's memory types only past its size; "none" always.
TEST(BufferResidencyHostWindow, ASizedWindowRefusesTheWindowOnlyPastItsSize)
{
    constexpr uint32_t kWindowBits = 0b1000u;
    const HostWindowEmulation sized{HostWindowEmulation::Kind::Size, 256 * kMiB};
    EXPECT_EQ(EmulatedMemoryTypeBits(sized, kWindowBits, 0, 256 * kMiB), 0u);
    EXPECT_EQ(EmulatedMemoryTypeBits(sized, kWindowBits, 200 * kMiB, 56 * kMiB), 0u);
    EXPECT_EQ(EmulatedMemoryTypeBits(sized, kWindowBits, 200 * kMiB, 57 * kMiB), ~kWindowBits);
    EXPECT_EQ(EmulatedMemoryTypeBits(HostWindowEmulation{HostWindowEmulation::Kind::None, 0}, kWindowBits, 0, 1),
              ~kWindowBits);

    VkPhysicalDeviceMemoryProperties properties{};
    properties.memoryTypeCount = 4;
    properties.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    properties.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    properties.memoryTypes[2].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    properties.memoryTypes[3].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    EXPECT_EQ(HostWindowMemoryTypeBits(properties), kWindowBits);
}

// The emulation needs host-visible memory outside the window to spill to. Unified
// memory, or a device whose host-visible types are all in the window, has none,
// and the device then runs as "device".
TEST(BufferResidencyHostWindow, TheSwitchHasNoEffectWithoutHostMemoryOutsideTheWindow)
{
    VkPhysicalDeviceMemoryProperties discrete{};
    discrete.memoryTypeCount = 3;
    discrete.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    discrete.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    discrete.memoryTypes[2].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    EXPECT_TRUE(HostWindowCanBeEmulated(*kResizableBar, discrete));
    EXPECT_FALSE(HostWindowCanBeEmulated(*kUnifiedTopology, discrete)) << "unified memory";

    VkPhysicalDeviceMemoryProperties allInWindow{};
    allInWindow.memoryTypeCount = 2;
    allInWindow.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    allInWindow.memoryTypes[1].propertyFlags =
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    EXPECT_FALSE(HostWindowCanBeEmulated(*kResizableBar, allInWindow)) << "every host-visible type in the window";
}

// Under "none", a GPU-read Upload buffer on a device with a window spills to
// host memory, and the device says so in one line and one count.
TEST(BufferResidencyHostWindow, NoneSpillsAnUploadBufferAndLogsIt)
{
    auto device = CreateHeadlessDeviceWithHostWindow("none");
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(static_cast<VulkanDevice*>(device.get())->GetVkPhysicalDevice(), &memProps);
    const auto& topology = device->GetCapabilities().memoryTopology;
    if (!topology.has_value() || !HostWindowCanBeEmulated(*topology, memProps))
        GTEST_SKIP() << "The device has no host-visible memory outside its device-local window";
    if (HostWindowMemoryTypeBits(memProps) == 0)
        GTEST_SKIP() << "The device has no host-visible device-local memory type to refuse";

    CapturedLogLines lines("ResidencyTest_NoWindow");
    const uint64_t spillsBefore = device->GetMemoryResidencyReport().bufferSpillCount;
    BufferDesc desc{};
    desc.size = 64 * 1024;
    desc.usage = kStorage;
    desc.memoryUsage = BufferMemoryUsage::Upload;
    desc.debugName = "ResidencyTest_NoWindow";
    const BufferHandle buffer = device->CreateBuffer(desc);
    ASSERT_TRUE(buffer.IsValid());

    const IDevice::BufferMemoryResidency residency = device->GetBufferMemoryResidency(buffer);
    EXPECT_TRUE(residency.hostVisible);
    EXPECT_FALSE(residency.deviceLocal) << "the window's types are refused";
    EXPECT_EQ(device->GetMemoryResidencyReport().bufferSpillCount, spillsBefore + 1);
    const std::vector<CapturedLogLines::Line> captured = lines.Take();
    ASSERT_EQ(captured.size(), 1u);
    EXPECT_EQ(captured[0].Level, Logger::LogLevel::Info);
    EXPECT_NE(captured[0].Text.find("preferred DEVICE_LOCAL not met"), std::string::npos) << captured[0].Text;

    device->DestroyBuffer(buffer);
}

// Under a sized window, GPU-read Upload buffers fill the window, and the one that
// would take it past its size spills: the device counts the window's live bytes.
TEST(BufferResidencyHostWindow, ASizedWindowFillsThenSpills)
{
    constexpr uint64_t kWindowMebibytes = 100;
    auto device = CreateHeadlessDeviceWithHostWindow("100");
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(static_cast<VulkanDevice*>(device.get())->GetVkPhysicalDevice(), &memProps);
    const auto& topology = device->GetCapabilities().memoryTopology;
    if (!topology.has_value() || !HostWindowCanBeEmulated(*topology, memProps))
        GTEST_SKIP() << "The device has no host-visible memory outside its device-local window";
    if (LargestWindowHeapBytes(memProps) < 2 * kWindowMebibytes * kMiB)
        GTEST_SKIP() << "The device's own window is too small to hold the emulated one";

    const uint64_t inUse = WindowBytesInReport(device->GetMemoryResidencyReport());
    ASSERT_LT(inUse, kWindowMebibytes * kMiB / 2) << "the device starts with the window half full";
    const uint64_t halfOfTheRest = (kWindowMebibytes * kMiB - inUse) / 2;

    CapturedLogLines lines("ResidencyTest_SizedWindow");
    const uint64_t spillsBefore = device->GetMemoryResidencyReport().bufferSpillCount;
    BufferDesc desc{};
    desc.usage = kStorage;
    desc.memoryUsage = BufferMemoryUsage::Upload;
    desc.debugName = "ResidencyTest_SizedWindow";
    desc.size = halfOfTheRest;
    const BufferHandle first = device->CreateBuffer(desc);
    const BufferHandle second = device->CreateBuffer(desc);
    desc.size = kMiB;
    const BufferHandle third = device->CreateBuffer(desc);
    ASSERT_TRUE(first.IsValid() && second.IsValid() && third.IsValid());

    EXPECT_TRUE(device->GetBufferMemoryResidency(first).deviceLocal) << "the first buffer fits";
    EXPECT_TRUE(device->GetBufferMemoryResidency(second).deviceLocal) << "the second buffer fills the window";
    EXPECT_FALSE(device->GetBufferMemoryResidency(third).deviceLocal) << "the third buffer is past the window";
    EXPECT_EQ(device->GetMemoryResidencyReport().bufferSpillCount, spillsBefore + 1);
    EXPECT_EQ(lines.Take().size(), 1u) << "one spill line, for the third buffer";

    device->DestroyBuffer(first);
    device->DestroyBuffer(second);
    device->DestroyBuffer(third);
}
