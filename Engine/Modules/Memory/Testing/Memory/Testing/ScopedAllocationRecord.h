#pragma once

#include <cstddef>
#include <cstdint>
#include <thread>

namespace GameEngine::Memory::Testing
{

/// Records the size and the asking thread of the first `kCapacity` allocations that a
/// `CountWindow::Process` scope counts while the record is armed, so that a test can say
/// what its nonzero count was.
///
///     Memory::Testing::ScopedAllocationRecord record;
///     std::uint64_t count = 0;
///     {
///         Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
///         RunTheFrame();
///         count = allocations.Count();
///     }
///     for (std::uint32_t i = 0; i < record.RecordedCount(); ++i)
///         Print(record.At(i).Bytes, record.At(i).Thread);
///
/// It reaches every image the allocation hook reaches. The records live in the counter, so
/// recording allocates nothing. Arm, read and disarm on one thread; one armed record per process
/// (asserted). A thread still inside the hook can leave its slot unwritten; `At` then reads 0 bytes.
class ScopedAllocationRecord
{
  public:
    /// The most allocations one arming records; later ones are counted only.
    static constexpr std::uint32_t kCapacity = 16;

    struct Request
    {
        std::size_t Bytes = 0;
        std::thread::id Thread;
    };

    /// Arms the record and clears what an earlier arming recorded.
    ScopedAllocationRecord();
    ~ScopedAllocationRecord();

    ScopedAllocationRecord(const ScopedAllocationRecord&) = delete;
    ScopedAllocationRecord& operator=(const ScopedAllocationRecord&) = delete;
    ScopedAllocationRecord(ScopedAllocationRecord&&) = delete;
    ScopedAllocationRecord& operator=(ScopedAllocationRecord&&) = delete;

    /// The allocations recorded since arming, at most `kCapacity`.
    std::uint32_t RecordedCount() const;

    /// The `index`-th recorded allocation, in the order the threads claimed their records.
    Request At(std::uint32_t index) const;
};

} // namespace GameEngine::Memory::Testing
