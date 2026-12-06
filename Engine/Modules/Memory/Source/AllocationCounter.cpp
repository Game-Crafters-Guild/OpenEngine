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
};

constinit thread_local ThreadCounters t_Counters;
/// Open process windows, read on every allocation. Padded so it never shares a line with
/// s_ProcessAllocations, which open windows write from every allocating thread.
constinit FalseSharingPadded<std::atomic<std::uint32_t>> s_ProcessWindows;
/// Incremented only while a process window is open, so with none open an allocation
/// costs one relaxed load of s_ProcessWindows here.
constinit FalseSharingPadded<std::atomic<std::uint64_t>> s_ProcessAllocations;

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

} // namespace Detail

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
        m_Start = t_Counters.Allocations;
    }
}

AllocationCountScope::~AllocationCountScope()
{
    if (m_Window == CountWindow::Process)
        s_ProcessWindows.Value.fetch_sub(1, std::memory_order_relaxed);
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
