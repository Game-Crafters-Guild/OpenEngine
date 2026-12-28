// The process's one allocation counter: the state behind AllocationCountScope,
// AllocationSiteTag, Testing::ScopedAllocationFault, Testing::ScopedAllocationHold and
// Testing::ScopedAllocationRecord, fed by every image's allocation hook through
// Detail::OnAllocation.
//
// One copy per process. The Memory module compiles it into Engine; a test executable
// that links neither Engine nor the Memory module compiles its own copy. A target that
// links either sees GE_ALLOCATION_COUNTER_LINKED (set on the test target, from the
// link-interface property Memory and Engine carry: cmake/AllocationHook.cmake) and
// compiles this file empty, so its hook and its scopes reach the linked copy instead of
// a second counter that the linked images would never feed.
//
// No exported data and no exported thread_local: the state below has internal linkage,
// and the functions are plain (no GE_API), exported on Windows through Engine.dll's
// generated exports.def and on POSIX through default visibility.

#if !defined(GE_ALLOCATION_COUNTER_LINKED)

#include "Memory/AllocationCountScope.h"
#include "Memory/AllocationCounter.h"
#include "Memory/AllocationSiteTag.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "Memory/Testing/ScopedAllocationHold.h"
#include "Memory/Testing/ScopedAllocationRecord.h"
#include "Types/FalseSharing.h"

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <thread>

#if defined(__APPLE__)
#include "Memory/AddressSanitizer.h"

#include <array>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <os/lock.h>
#include <pthread.h>
#include <sched.h>
#include <string_view>
#if defined(__has_feature)
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
#endif
#endif

namespace GameEngine::Memory
{
namespace
{

/// One thread's counter state. Trivially destructible and constant-initialized, so the
/// hook may run on any thread at any time, static destruction and thread exit included.
struct ThreadCounters
{
    std::uint64_t Allocations = 0;
    AllocationSiteTag* Site = nullptr;
    Testing::ScopedAllocationFault* Fault = nullptr;
    Testing::ScopedAllocationHold* Hold = nullptr;
#if defined(__APPLE__)
    std::uint32_t ThreadWindows = 0;
    std::uintptr_t StackBottom = 0;
    std::uintptr_t StackTop = 0;
#endif
};

constinit thread_local ThreadCounters t_Counters;
/// Open process windows, read on every allocation. Padded so it never shares a line with
/// s_ProcessAllocations, which open windows write from every allocating thread.
constinit FalseSharingPadded<std::atomic<std::uint32_t>> s_ProcessWindows;
/// Incremented only while a process window is open, so with none open an allocation
/// costs one relaxed load of s_ProcessWindows here.
constinit FalseSharingPadded<std::atomic<std::uint64_t>> s_ProcessAllocations;

#if defined(__APPLE__)
constexpr std::size_t kMaxRegisteredImages = 256;
constexpr std::size_t kMaxCountedRanges = 256;
constexpr std::size_t kMaxPassthroughRanges = 16;
constexpr int kMaxPassthroughFrames = 16;

struct AtomicAddressRange
{
    std::atomic<std::uintptr_t> Start{0};
    std::atomic<std::uintptr_t> End{0};
};

struct AddressRange
{
    std::uintptr_t Start = 0;
    std::uintptr_t End = 0;
};

struct RegisteredImage
{
    const mach_header_64* Header = nullptr;
    std::uint32_t RefCount = 0;
};

// All registry state is constant-initialized and trivially destructible so hook calls and
// image unregistrations stay safe across static initialization, dlclose, and process exit.
constinit os_unfair_lock s_ImageRegistryLock = OS_UNFAIR_LOCK_INIT;
constinit std::array<RegisteredImage, kMaxRegisteredImages> s_RegisteredImages{};
constinit std::atomic<std::uint64_t> s_ImageTableSeq{0};
constinit std::atomic<std::size_t> s_CountedRangeCount{0};
constinit std::array<AtomicAddressRange, kMaxCountedRanges> s_CountedRanges{};

// C++ runtime images (libc++ and libc++abi) allocate on behalf of their caller; their
// executable ranges are populated once and never unloaded.
constinit std::atomic<bool> s_PassthroughInitialized{false};
constinit std::size_t s_PassthroughRangeCount = 0;
constinit std::array<AddressRange, kMaxPassthroughRanges> s_PassthroughRanges{};

std::uintptr_t StripReturnAddress(std::uintptr_t address) noexcept
{
#if defined(__has_feature)
#if __has_feature(ptrauth_calls)
    return reinterpret_cast<std::uintptr_t>(
        ptrauth_strip(reinterpret_cast<void*>(address), ptrauth_key_return_address));
#endif
#endif
    return address;
}

#if defined(GE_MEMORY_ASAN)
__attribute__((no_sanitize("address")))
#endif
void ReadFramePair(std::uintptr_t framePointer, std::uintptr_t& nextFramePointer,
                   std::uintptr_t& returnAddress) noexcept
{
    const auto* frame = reinterpret_cast<const std::uintptr_t*>(framePointer);
    nextFramePointer = frame[0];
    returnAddress = frame[1];
}

bool IsTextSegmentName(const char (&segname)[16]) noexcept
{
    constexpr std::string_view kTextSegment = "__TEXT";
    return std::string_view(segname, kTextSegment.size()) == kTextSegment && segname[kTextSegment.size()] == '\0';
}

// Appends every executable LC_SEGMENT_64 range of `header` to `sink(start, end)`.
template <typename Sink>
void ForEachExecutableSegment(const mach_header_64* header, Sink&& sink) noexcept
{
    if (header == nullptr || header->magic != MH_MAGIC_64)
        return;
    const auto* commands = reinterpret_cast<const std::uint8_t*>(header + 1);
    const std::size_t totalSize = header->sizeofcmds;
    bool hasSlide = false;
    std::uintptr_t slide = 0;
    std::size_t offset = 0;
    for (std::uint32_t i = 0; i < header->ncmds && offset + sizeof(load_command) <= totalSize; ++i)
    {
        const auto* cmd = reinterpret_cast<const load_command*>(commands + offset);
        if (cmd->cmdsize < sizeof(load_command) || offset + cmd->cmdsize > totalSize)
            return;
        if (cmd->cmd == LC_SEGMENT_64 && cmd->cmdsize >= sizeof(segment_command_64))
        {
            const auto* seg = reinterpret_cast<const segment_command_64*>(commands + offset);
            if (IsTextSegmentName(seg->segname))
            {
                slide = reinterpret_cast<std::uintptr_t>(header) - static_cast<std::uintptr_t>(seg->vmaddr);
                hasSlide = true;
                break;
            }
        }
        offset += cmd->cmdsize;
    }
    if (!hasSlide)
        return;

    offset = 0;
    for (std::uint32_t i = 0; i < header->ncmds && offset + sizeof(load_command) <= totalSize; ++i)
    {
        const auto* cmd = reinterpret_cast<const load_command*>(commands + offset);
        if (cmd->cmdsize < sizeof(load_command) || offset + cmd->cmdsize > totalSize)
            return;
        if (cmd->cmd == LC_SEGMENT_64 && cmd->cmdsize >= sizeof(segment_command_64))
        {
            const auto* seg = reinterpret_cast<const segment_command_64*>(commands + offset);
            if ((seg->initprot & VM_PROT_EXECUTE) != 0 && seg->vmsize > 0)
            {
                const std::uintptr_t start = static_cast<std::uintptr_t>(seg->vmaddr) + slide;
                sink(start, start + static_cast<std::uintptr_t>(seg->vmsize));
            }
        }
        offset += cmd->cmdsize;
    }
}

// Queries dyld outside s_ImageRegistryLock so image-table updates never invert dyld's lock order.
void EnsurePassthroughImages() noexcept
{
    if (s_PassthroughInitialized.load(std::memory_order_acquire))
        return;
    std::array<AddressRange, kMaxPassthroughRanges> localRanges{};
    std::size_t localCount = 0;
    const std::uint32_t imageCount = _dyld_image_count();
    for (std::uint32_t i = 0; i < imageCount; ++i)
    {
        const char* const rawName = _dyld_get_image_name(i);
        if (rawName == nullptr)
            continue;
        const std::string_view name(rawName);
        if (!name.ends_with("/libc++.1.dylib") && !name.ends_with("/libc++abi.dylib"))
            continue;
        const auto* header = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(i));
        ForEachExecutableSegment(header,
                                 [&localRanges, &localCount](std::uintptr_t start, std::uintptr_t end) noexcept
                                 {
                                     assert(localCount < kMaxPassthroughRanges &&
                                            "passthrough executable range capacity exceeded");
                                     if (localCount < kMaxPassthroughRanges)
                                         localRanges[localCount++] = AddressRange{start, end};
                                 });
    }

    os_unfair_lock_lock(&s_ImageRegistryLock);
    if (!s_PassthroughInitialized.load(std::memory_order_relaxed))
    {
        for (std::size_t i = 0; i < localCount; ++i)
            s_PassthroughRanges[i] = localRanges[i];
        s_PassthroughRangeCount = localCount;
        s_PassthroughInitialized.store(true, std::memory_order_release);
    }
    os_unfair_lock_unlock(&s_ImageRegistryLock);
}

void PublishCountedRangesLocked() noexcept
{
    const std::uint64_t seq = s_ImageTableSeq.load(std::memory_order_relaxed);
    s_ImageTableSeq.store(seq + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);

    std::size_t count = 0;
    for (const RegisteredImage& image : s_RegisteredImages)
    {
        if (image.RefCount == 0 || image.Header == nullptr)
            continue;
        ForEachExecutableSegment(image.Header,
                                 [&count](std::uintptr_t start, std::uintptr_t end) noexcept
                                 {
                                     assert(count < kMaxCountedRanges && "counted executable range capacity exceeded");
                                     if (count < kMaxCountedRanges)
                                     {
                                         s_CountedRanges[count].Start.store(start, std::memory_order_relaxed);
                                         s_CountedRanges[count].End.store(end, std::memory_order_relaxed);
                                         ++count;
                                     }
                                 });
    }
    s_CountedRangeCount.store(count, std::memory_order_relaxed);
    s_ImageTableSeq.store(seq + 2, std::memory_order_release);
}

bool IsInCountedRanges(std::uintptr_t address) noexcept
{
    for (;;)
    {
        const std::uint64_t seq1 = s_ImageTableSeq.load(std::memory_order_acquire);
        if ((seq1 & 1u) != 0)
        {
            ::sched_yield();
            continue;
        }
        const std::size_t count = s_CountedRangeCount.load(std::memory_order_relaxed);
        bool matched = false;
        for (std::size_t i = 0; i < count; ++i)
        {
            const std::uintptr_t start = s_CountedRanges[i].Start.load(std::memory_order_relaxed);
            const std::uintptr_t end = s_CountedRanges[i].End.load(std::memory_order_relaxed);
            if (address >= start && address < end)
            {
                matched = true;
                break;
            }
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        const std::uint64_t seq2 = s_ImageTableSeq.load(std::memory_order_relaxed);
        if (seq1 == seq2)
            return matched;
    }
}

bool IsInPassthroughRanges(std::uintptr_t address) noexcept
{
    if (!s_PassthroughInitialized.load(std::memory_order_acquire))
        return false;
    for (std::size_t i = 0; i < s_PassthroughRangeCount; ++i)
    {
        if (address >= s_PassthroughRanges[i].Start && address < s_PassthroughRanges[i].End)
            return true;
    }
    return false;
}

bool AnyMeasurementActive(const ThreadCounters& counters) noexcept
{
    return counters.Fault != nullptr || counters.Hold != nullptr || counters.Site != nullptr ||
           counters.ThreadWindows != 0 || s_ProcessWindows.Value.load(std::memory_order_relaxed) != 0;
}

// Attributes an allocation to the innermost frame outside libc++/libc++abi.
bool IsCountedCaller(ThreadCounters& counters, const void* callerAddress, const void* callerFrame) noexcept
{
    const std::uintptr_t directPc = StripReturnAddress(reinterpret_cast<std::uintptr_t>(callerAddress));
    if (IsInCountedRanges(directPc))
        return true;
    if (!IsInPassthroughRanges(directPc))
        return false;

    if (counters.StackTop == 0)
    {
        const pthread_t self = pthread_self();
        const auto top = reinterpret_cast<std::uintptr_t>(pthread_get_stackaddr_np(self));
        const std::size_t size = pthread_get_stacksize_np(self);
        counters.StackTop = top;
        counters.StackBottom = top > size ? top - size : 0;
    }

    std::uintptr_t fp = reinterpret_cast<std::uintptr_t>(callerFrame);
    for (int depth = 0; depth < kMaxPassthroughFrames; ++depth)
    {
        if (fp < counters.StackBottom || fp >= counters.StackTop ||
            counters.StackTop - fp < 2 * sizeof(std::uintptr_t) || (fp & (alignof(void*) - 1)) != 0)
        {
            return false;
        }
        std::uintptr_t nextFp = 0;
        std::uintptr_t rawLr = 0;
        ReadFramePair(fp, nextFp, rawLr);
        const std::uintptr_t lr = StripReturnAddress(rawLr);
        if (IsInCountedRanges(lr))
            return true;
        if (!IsInPassthroughRanges(lr))
            return false;
        if (nextFp <= fp)
            return false;
        fp = nextFp;
    }
    return false;
}
#endif

/// One recorded allocation. Atomic fields, so a reader that runs beside a late writer reads a
/// whole value and the program has no data race.
struct RecordedRequest
{
    std::atomic<std::size_t> Bytes;
    std::atomic<std::thread::id> Thread;
};

/// The armed `Testing::ScopedAllocationRecord`'s state. Static storage, so a writer that was
/// stopped inside the hook writes into live memory after the record closes.
constinit std::atomic<bool> s_RecordArmed{false};
/// Records claimed since arming. It stops at `kCapacity`: a later request is counted by its
/// window and not recorded.
constinit std::atomic<std::uint32_t> s_RecordClaims{0};
/// Not constinit: std::thread::id is not a literal type in every standard library. The hook
/// writes it only while a record is armed, which is after static initialization.
RecordedRequest s_RecordedRequests[Testing::ScopedAllocationRecord::kCapacity];

void RecordRequest(std::size_t bytes)
{
    // A claim is taken only below the capacity, so the claims are also the recorded count.
    std::uint32_t index = s_RecordClaims.load(std::memory_order_relaxed);
    do
    {
        if (index >= Testing::ScopedAllocationRecord::kCapacity)
            return;
    } while (!s_RecordClaims.compare_exchange_weak(index, index + 1, std::memory_order_relaxed));
    s_RecordedRequests[index].Thread.store(std::this_thread::get_id(), std::memory_order_relaxed);
    s_RecordedRequests[index].Bytes.store(bytes, std::memory_order_release);
}

/// True when the fault denies this allocation. Every match before the failOnMatch-th
/// passes; from then on a Once fault denies the first match only, an Every fault each.
bool FaultDenies(std::size_t matchBytes, std::uint32_t& matchesBeforeFailure, Testing::FaultRepeat repeat,
                 std::uint32_t deniedCount, std::size_t bytes)
{
    if (matchBytes != 0 && matchBytes != bytes)
        return false;
    if (matchesBeforeFailure != 0)
    {
        --matchesBeforeFailure;
        return false;
    }
    return repeat == Testing::FaultRepeat::Every || deniedCount == 0;
}

} // namespace

namespace Detail
{

bool OnAllocation(std::size_t bytes)
{
    ThreadCounters& counters = t_Counters;
    if (Testing::ScopedAllocationFault* fault = counters.Fault)
    {
        if (FaultDenies(fault->m_MatchBytes, fault->m_MatchesBeforeFailure, fault->m_Repeat, fault->m_DeniedCount,
                        bytes))
        {
            ++fault->m_DeniedCount;
            return false;
        }
    }
    if (Testing::ScopedAllocationHold* hold = counters.Hold)
        hold->ParkIfMatch(bytes);
    ++counters.Allocations;
    if (AllocationSiteTag* site = counters.Site)
        ++site->m_Count;
    if (s_ProcessWindows.Value.load(std::memory_order_relaxed) != 0)
    {
        s_ProcessAllocations.Value.fetch_add(1, std::memory_order_relaxed);
        if (s_RecordArmed.load(std::memory_order_relaxed))
            RecordRequest(bytes);
    }
    return true;
}

#if defined(__APPLE__)
const void* RegisterCountedImage(const void* addressInImage) noexcept
{
    EnsurePassthroughImages();
    const mach_header_64* header = nullptr;
    Dl_info info{};
    if (addressInImage != nullptr && ::dladdr(addressInImage, &info) != 0 && info.dli_fbase != nullptr)
    {
        const auto* candidate = reinterpret_cast<const mach_header_64*>(info.dli_fbase);
        if (candidate->magic == MH_MAGIC_64)
            header = candidate;
    }
    if (header == nullptr)
        return nullptr;

    os_unfair_lock_lock(&s_ImageRegistryLock);
    RegisteredImage* freeSlot = nullptr;
    bool found = false;
    for (RegisteredImage& image : s_RegisteredImages)
    {
        if (image.Header == header && image.RefCount > 0)
        {
            ++image.RefCount;
            found = true;
            break;
        }
        if (freeSlot == nullptr && image.RefCount == 0)
            freeSlot = &image;
    }
    if (!found)
    {
        assert(freeSlot != nullptr && "counted image registry capacity exceeded");
        if (freeSlot != nullptr)
        {
            freeSlot->Header = header;
            freeSlot->RefCount = 1;
            PublishCountedRangesLocked();
        }
        else
        {
            header = nullptr;
        }
    }
    os_unfair_lock_unlock(&s_ImageRegistryLock);
    return header;
}

void UnregisterCountedImage(const void* imageHeader) noexcept
{
    if (imageHeader == nullptr)
        return;
    const auto* header = reinterpret_cast<const mach_header_64*>(imageHeader);
    os_unfair_lock_lock(&s_ImageRegistryLock);
    for (RegisteredImage& image : s_RegisteredImages)
    {
        if (image.Header == header && image.RefCount > 0)
        {
            --image.RefCount;
            if (image.RefCount == 0)
            {
                image.Header = nullptr;
                PublishCountedRangesLocked();
            }
            break;
        }
    }
    os_unfair_lock_unlock(&s_ImageRegistryLock);
}

bool OnAllocationFromCaller(std::size_t bytes, const void* callerAddress, const void* callerFrame)
{
    ThreadCounters& counters = t_Counters;
    if (!AnyMeasurementActive(counters))
        return true;
    if (!IsCountedCaller(counters, callerAddress, callerFrame))
        return true;
    return OnAllocation(bytes);
}
#endif

} // namespace Detail

#if defined(__APPLE__)
namespace
{
// Registers the image carrying the counter (Engine in every configuration, or a standalone
// test executable) so Engine allocations remain counted in Release where its hook is empty.
struct CounterImageRegistration
{
    const void* ImageHeader = nullptr;

    CounterImageRegistration() noexcept
        : ImageHeader(Detail::RegisterCountedImage(reinterpret_cast<const void*>(&Detail::OnAllocation)))
    {
    }

    ~CounterImageRegistration() noexcept { Detail::UnregisterCountedImage(ImageHeader); }
};

CounterImageRegistration g_CounterImageRegistration;
} // namespace
#endif

// The window's open count is raised before the start value is read, so an allocation
// ordered after construction (on this thread, or on a thread a later fork or signal
// reaches) both sees the window open and lands after the start value. Relaxed suffices:
// that ordering comes from the program's own synchronization, which a join or a wait
// provides before Count() reads.
AllocationCountScope::AllocationCountScope(CountWindow window)
    : m_Window(window)
    , m_Thread(&t_Counters)
{
    if (window == CountWindow::Process)
    {
        s_ProcessWindows.Value.fetch_add(1, std::memory_order_relaxed);
        m_Start = s_ProcessAllocations.Value.load(std::memory_order_relaxed);
    }
    else
    {
#if defined(__APPLE__)
        ++t_Counters.ThreadWindows;
#endif
        m_Start = t_Counters.Allocations;
    }
}

AllocationCountScope::~AllocationCountScope()
{
    if (m_Window == CountWindow::Process)
    {
        s_ProcessWindows.Value.fetch_sub(1, std::memory_order_relaxed);
    }
    else
    {
#if defined(__APPLE__)
        assert(m_Thread == &t_Counters &&
               "a ThisThread AllocationCountScope closes on the thread that constructed it");
        --t_Counters.ThreadWindows;
#endif
    }
}

std::uint64_t AllocationCountScope::Count() const
{
    if (m_Window == CountWindow::Process)
        return s_ProcessAllocations.Value.load(std::memory_order_relaxed) - m_Start;
    assert(m_Thread == &t_Counters &&
           "a ThisThread AllocationCountScope counts its constructing thread; read it there, or open a "
           "CountWindow::Process scope to count every thread");
    return t_Counters.Allocations - m_Start;
}

AllocationSiteTag::AllocationSiteTag(const char* name)
    : m_Name(name)
    , m_Outer(t_Counters.Site)
{
    t_Counters.Site = this;
}

AllocationSiteTag::~AllocationSiteTag()
{
    assert(t_Counters.Site == this &&
           "AllocationSiteTags close on the thread that opened them, innermost first; declare each tag in "
           "the scope it measures");
    t_Counters.Site = m_Outer;
}

namespace Testing
{

ScopedAllocationFault::ScopedAllocationFault(std::size_t matchBytes, std::uint32_t failOnMatch, FaultRepeat repeat)
    : m_MatchBytes(matchBytes)
    , m_MatchesBeforeFailure(failOnMatch - 1)
    , m_Repeat(repeat)
{
    assert(failOnMatch != 0 && "ScopedAllocationFault's failOnMatch counts from 1: 1 fails the first match");
    assert(t_Counters.Fault == nullptr &&
           "this thread already has an armed ScopedAllocationFault; close it before arming another");
    t_Counters.Fault = this;
}

ScopedAllocationFault::~ScopedAllocationFault()
{
    assert(t_Counters.Fault == this && "a ScopedAllocationFault is destroyed on the thread that armed it");
    t_Counters.Fault = nullptr;
}

ScopedAllocationHold::ScopedAllocationHold(std::size_t matchBytes, std::uint32_t holdOnMatch)
    : m_MatchBytes(matchBytes)
    , m_MatchesBeforeHold(holdOnMatch - 1)
{
    assert(holdOnMatch != 0 && "ScopedAllocationHold's holdOnMatch counts from 1: 1 parks the first match");
    assert(t_Counters.Hold == nullptr &&
           "this thread already has an armed ScopedAllocationHold; close it before arming another");
    t_Counters.Hold = this;
}

ScopedAllocationHold::~ScopedAllocationHold()
{
    assert(t_Counters.Hold == this && "a ScopedAllocationHold is destroyed on the thread that armed it");
    t_Counters.Hold = nullptr;
}

void ScopedAllocationHold::ParkIfMatch(std::size_t bytes)
{
    if (m_State.load(std::memory_order_acquire) != State::Armed)
        return;
    if (m_MatchBytes != 0 && m_MatchBytes != bytes)
        return;
    if (m_MatchesBeforeHold != 0)
    {
        --m_MatchesBeforeHold;
        return;
    }
    State expected = State::Armed;
    if (!m_State.compare_exchange_strong(expected, State::Held, std::memory_order_acq_rel))
        return;
    while (m_State.load(std::memory_order_acquire) == State::Held)
        std::this_thread::yield();
}

void ScopedAllocationHold::WaitUntilHeld() const
{
    while (m_State.load(std::memory_order_acquire) == State::Armed)
        std::this_thread::yield();
}

void ScopedAllocationHold::Release()
{
    m_State.store(State::Released, std::memory_order_release);
}

ScopedAllocationRecord::ScopedAllocationRecord()
{
    for (RecordedRequest& request : s_RecordedRequests)
    {
        request.Bytes.store(0, std::memory_order_relaxed);
        request.Thread.store(std::thread::id(), std::memory_order_relaxed);
    }
    s_RecordClaims.store(0, std::memory_order_relaxed);
    [[maybe_unused]] const bool wasArmed = s_RecordArmed.exchange(true, std::memory_order_acq_rel);
    assert(!wasArmed && "a ScopedAllocationRecord is already armed in this process; close it before arming another");
}

ScopedAllocationRecord::~ScopedAllocationRecord()
{
    s_RecordArmed.store(false, std::memory_order_release);
}

std::uint32_t ScopedAllocationRecord::RecordedCount() const
{
    return s_RecordClaims.load(std::memory_order_acquire);
}

ScopedAllocationRecord::Request ScopedAllocationRecord::At(std::uint32_t index) const
{
    assert(index < RecordedCount() && "ScopedAllocationRecord::At reads only a recorded allocation");
    const RecordedRequest& request = s_RecordedRequests[index];
    const std::size_t bytes = request.Bytes.load(std::memory_order_acquire);
    return Request{bytes, request.Thread.load(std::memory_order_relaxed)};
}

} // namespace Testing

} // namespace GameEngine::Memory

#endif // !defined(GE_ALLOCATION_COUNTER_LINKED)
