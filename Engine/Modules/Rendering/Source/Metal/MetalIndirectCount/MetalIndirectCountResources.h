#pragma once

#include <Metal/Metal.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

class MetalIndirectCommandArena;

// One run of consecutive records of a DrawIndexedIndirectCount call, as the
// translate kernel reads it. A call whose maxDrawCount exceeds one command
// page is split into several. The call draws min(*count, MaxDrawCount)
// records; this segment covers records FirstRecord to
// FirstRecord + CommandCount - 1 of them, starting at RecordsAddress with
// RecordStride bytes between records. With ArgumentsAddress zero, the kernel
// encodes the drawn ones into the indirect command buffer from FirstCommand on
// and writes the execution range the render encoder runs them with to
// RangeAddress. Otherwise the render encoder has one indirect draw for each of
// the CommandCount records, and the kernel writes their arguments to
// ArgumentsAddress, all zero for a record that is not drawn. Layout mirrors
// the kernel's `Segment` struct.
struct MetalIndirectCountSegment
{
    MTL::ResourceID CommandBuffer{};
    uint64_t RecordsAddress = 0;
    uint64_t CountAddress = 0;
    uint64_t IndexBufferAddress = 0;
    uint64_t RangeAddress = 0;
    uint64_t ArgumentsAddress = 0;
    uint32_t FirstCommand = 0;
    uint32_t MaxDrawCount = 0;
    uint32_t FirstRecord = 0;
    uint32_t CommandCount = 0;
    uint32_t RecordStride = 0;
    uint32_t IndexType = 0;     // MTL::IndexType
    uint32_t PrimitiveType = 0; // MTL::PrimitiveType
    uint32_t Padding = 0;
};
static_assert(sizeof(MetalIndirectCountSegment) == 80, "mirrors the translate kernel's Segment");

// One translate dispatch: its first 12 bytes are the dispatch's own indirect
// threadgroup counts (one threadgroup per segment), so the CPU can add
// segments after the dispatch is encoded, up to the command buffer's commit.
struct MetalIndirectCountTranslation
{
    uint32_t ThreadgroupCount[3] = {0, 1, 1};
    uint32_t SegmentCount = 0;
    uint64_t SegmentsAddress = 0;
};
static_assert(sizeof(MetalIndirectCountTranslation) == 24, "mirrors the translate kernel's Translation");

// The translation kernel and the arena pool. Each arena owns the residency set for
// its pages. A pass can add upload pages after it encodes the dispatch that will read them, but no command
// pages: the dispatch reaches a command page through its resource id, and frames whose dispatch was encoded
// before the pages it wrote to were made lost draws or never ended on the GPU (Apple M5 Pro, macOS 27.2).
class MetalIndirectCountResources
{
  public:
    // Threads per translate threadgroup; each threadgroup walks one segment.
    static constexpr uint32_t kTranslateThreads = 64;

    explicit MetalIndirectCountResources(MTL::Device* device);
    ~MetalIndirectCountResources();

    MetalIndirectCountResources(const MetalIndirectCountResources&) = delete;
    MetalIndirectCountResources& operator=(const MetalIndirectCountResources&) = delete;

    // Refuse indirect-count draws if the first arena cannot get a residency set.
    bool Initialize();

    // Compiled on first use; nullptr if the kernel failed to build.
    MTL::ComputePipelineState* GetTranslatePipeline();

    // An arena no in-flight command buffer uses, or null if Metal refused a new set. Thread-safe.
    MetalIndirectCommandArena* AcquireArena();
    // Returns `arena` once the GPU no longer reads it (a command buffer
    // completion handler). Thread-safe.
    void ReleaseArena(MetalIndirectCommandArena* arena);

    // The most record slots that the draws of one pass have had; arenas reserve commands for them before the
    // next translation. Thread-safe.
    void NotePassRecordSlots(uint32_t slots);
    uint32_t GetMostPassRecordSlots() const { return m_MostPassRecordSlots.load(std::memory_order_relaxed); }

    // Page allocations for arenas; owned (+1) by the caller. nullptr when
    // the memory is refused.
    MTL::IndirectCommandBuffer* CreateCommandPage(uint32_t commandCapacity);
    MTL::Buffer* CreateUploadPage(size_t bytes);

    // Test hook: once this many pages of a kind exist, a new page of that
    // kind is refused as Metal refuses memory. Pages live until shutdown, so
    // the count of pages made is the count of pages alive.
    struct PageLimits
    {
        uint32_t CommandPages = UINT32_MAX;
        uint32_t UploadPages = UINT32_MAX;
    };
    void SetPageLimitsForTests(const PageLimits& limits);
    uint32_t GetCommandPagesMadeForTests() const { return m_CommandPagesMade.load(std::memory_order_relaxed); }

  private:
    MTL::Device* m_Device = nullptr;                                    // not owned
    MTL::IndirectCommandBufferDescriptor* m_CommandPageDesc = nullptr;  // owned (+1)
    MTL::ComputePipelineState* m_TranslatePipeline = nullptr;           // owned (+1)

    std::mutex m_Mutex;
    std::vector<std::unique_ptr<MetalIndirectCommandArena>> m_Arenas;
    std::vector<MetalIndirectCommandArena*> m_FreeArenas;

    std::atomic<uint32_t> m_MostPassRecordSlots{1};

    // Pages made and the test hook's limits; arenas of several command lists
    // make pages at once.
    std::atomic<uint32_t> m_CommandPagesMade{0};
    std::atomic<uint32_t> m_UploadPagesMade{0};
    std::atomic<uint32_t> m_CommandPageLimit{UINT32_MAX};
    std::atomic<uint32_t> m_UploadPageLimit{UINT32_MAX};
};

} // namespace Rendering
} // namespace GameEngine
