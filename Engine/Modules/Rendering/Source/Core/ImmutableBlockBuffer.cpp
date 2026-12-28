/**
 * @file ImmutableBlockBuffer.cpp
 * @brief Writes appended blocks once and carries them into a larger buffer on the GPU.
 */

#include "Rendering/Core/ImmutableBlockBuffer.h"

#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RetiredBufferQueue.h"

#include <algorithm>
#include <cassert>
#include <utility>

namespace GameEngine
{
namespace Rendering
{

namespace
{
constexpr size_t kFirstCapacityBytes = size_t{64} << 10;
// Kernels read some buffers as vec4 arrays.
constexpr size_t kCapacityAlignment = 16;
} // namespace

void ImmutableBlockBuffer::Append(Block&& block)
{
    assert(block.FirstWord == m_WordCount && "a block was appended after the block that began before it");
    m_WordCount = block.NextWord();
    m_Blocks.push_back(std::move(block));
}

void ImmutableBlockBuffer::Flush(IDevice& device, CommandList& commands, RetiredBufferQueue& retired)
{
    if (m_HeldBlocks == m_Blocks.size())
        return;
    if ((!m_Buffer.IsValid() || m_CapacityBytes < SizeBytes()) && !Grow(device, commands, retired))
        return;

    std::vector<BufferUpdateRange> ranges;
    ranges.reserve(m_Blocks.size() - m_HeldBlocks);
    for (const Block& block : std::span<const Block>(m_Blocks).subspan(m_HeldBlocks))
        ranges.push_back({size_t{block.FirstWord} * sizeof(uint32), block.Words.size() * sizeof(uint32), block.Words.data()});
    device.UpdateBufferRanges(m_Buffer, ranges);
    m_HeldBlocks = m_Blocks.size();
}

bool ImmutableBlockBuffer::Grow(IDevice& device, CommandList& commands, RetiredBufferQueue& retired)
{
    // Half of the capacity more at the least, so a run of small appends grows the buffer few times.
    const size_t capacity = Utils::AlignUp(
        std::max({SizeBytes(), m_CapacityBytes + m_CapacityBytes / 2, kFirstCapacityBytes}), kCapacityAlignment);
    // Host-visible memory that the GPU reads in place, so a write is one copy with no staging buffer.
    BufferDesc desc{};
    desc.size = capacity;
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferSrc | BufferUsage::TransferDst);
    desc.memoryUsage = BufferMemoryUsage::Upload;
    desc.flags = BufferCreateFlags::PersistentlyMapped;
    desc.persistent = true;
    desc.debugName = m_DebugName;
    const BufferHandle grown = device.CreateBuffer(desc);
    if (!grown.IsValid())
        return false;

    // Flush calls Grow only while a block is not held, and the held blocks end where that block starts.
    const size_t heldBytes = size_t{m_Blocks[m_HeldBlocks].FirstWord} * sizeof(uint32);
    if (heldBytes > 0)
    {
        commands.Barrier(
            ResourceBarrier::CreateBufferBarrier(m_Buffer, ResourceState::ShaderResource, ResourceState::CopySource));
        commands.CopyBuffer(m_Buffer, grown, heldBytes);
        commands.Barrier(
            ResourceBarrier::CreateBufferBarrier(grown, ResourceState::CopyDest, ResourceState::ShaderResource));
    }
    retired.Retire(m_Buffer);
    m_Buffer = grown;
    m_CapacityBytes = capacity;
    return true;
}

void ImmutableBlockBuffer::ForgetBuffer()
{
    m_Buffer = {};
    m_CapacityBytes = 0;
    m_HeldBlocks = 0;
}

void ImmutableBlockBuffer::Clear(RetiredBufferQueue& retired)
{
    retired.Retire(m_Buffer);
    ForgetBuffer();
    m_Blocks.clear();
    m_WordCount = 0;
    m_DeadWords = 0;
}

} // namespace Rendering
} // namespace GameEngine
