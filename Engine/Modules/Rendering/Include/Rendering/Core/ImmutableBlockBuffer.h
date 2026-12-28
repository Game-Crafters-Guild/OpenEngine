/**
 * @file ImmutableBlockBuffer.h
 * @brief A storage buffer of blocks that never change. It gains new blocks at its end.
 */

#pragma once

#include "Rendering/Core/Handle.h"
#include "Types/Types.h"

#include <cstddef>
#include <span>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

class CommandList;
class IDevice;
class RetiredBufferQueue;

/// A storage buffer of 32-bit words for data that is written once and read in many frames, such as animation clips.
/// Append keeps each block in CPU memory of its own, so it moves no earlier block. Flush writes the blocks that the
/// buffer does not hold yet. The blocks stay on the CPU for a device rebuild, so each place in the buffer stays valid.
/// One thread at a time uses a buffer.
class ImmutableBlockBuffer
{
  public:
    /// The words of one append. Words[i] lies at word FirstWord + i of the buffer.
    struct Block
    {
        uint32 FirstWord = 0;
        std::vector<uint32> Words;

        /// The place in the buffer of the next word that is added to Words.
        uint32 NextWord() const { return FirstWord + static_cast<uint32>(Words.size()); }
    };

    explicit ImmutableBlockBuffer(const char* debugName) : m_DebugName(debugName) {}

    /// Starts a block at the end of the buffer. Append it before the next BeginBlock, or drop it to add nothing.
    Block BeginBlock() const { return {m_WordCount, {}}; }
    void Append(Block&& block);

    /// Writes the blocks that the buffer does not hold yet, in one call. Records no command and writes nothing when it
    /// holds them all. Call it while the frame records, before the frame binds GetBuffer: frames in flight read only
    /// earlier blocks. When the device refuses a larger buffer, the next Flush tries again.
    void Flush(IDevice& device, CommandList& commands, RetiredBufferQueue& retired);

    /// The buffer when it holds every block. Otherwise invalid, because a kernel would read past its end.
    BufferHandle GetBuffer() const { return m_HeldBlocks == m_Blocks.size() ? m_Buffer : BufferHandle{}; }
    size_t SizeBytes() const { return size_t{m_WordCount} * sizeof(uint32); }
    size_t CapacityBytes() const { return m_CapacityBytes; }
    /// Every block, in the order of the buffer.
    std::span<const Block> GetBlocks() const { return m_Blocks; }

    /// The dead bytes below which a Clear does not pay for packing the live blocks again.
    static constexpr size_t kClearFloorBytes = 64 * 1024;
    /// Counts `words` words of earlier blocks as dead: no new reader names them. Clear drops them with the rest.
    void CountDead(uint32 words) { m_DeadWords = m_WordCount - m_DeadWords < words ? m_WordCount : m_DeadWords + words; }
    /// Counts every block as dead.
    void CountAllDead() { m_DeadWords = m_WordCount; }
    /// True when the dead words pass the live words and kClearFloorBytes. The buffer then holds less than twice its
    /// live words plus the floor after each owner's Clear check.
    bool IsWorthClearing() const
    {
        return size_t{m_DeadWords} * sizeof(uint32) > kClearFloorBytes && m_DeadWords > m_WordCount - m_DeadWords;
    }

    /// Drops the buffer with no destroy and keeps the blocks. For a device rebuild, which freed the buffer already.
    void ForgetBuffer();
    /// Drops the blocks and gives the buffer to `retired`.
    void Clear(RetiredBufferQueue& retired);

  private:
    // Replaces the buffer with one that has room for every block. This is the one place that carries held blocks over:
    // `commands` copies them on the GPU, and `retired` keeps the old buffer for the frames that read it.
    bool Grow(IDevice& device, CommandList& commands, RetiredBufferQueue& retired);

    const char* m_DebugName;
    std::vector<Block> m_Blocks;
    uint32 m_WordCount = 0;
    // The words of blocks that no new reader names. They stay until Clear.
    uint32 m_DeadWords = 0;
    BufferHandle m_Buffer;
    size_t m_CapacityBytes = 0;
    // The first m_HeldBlocks blocks are in m_Buffer.
    size_t m_HeldBlocks = 0;
};

} // namespace Rendering
} // namespace GameEngine
