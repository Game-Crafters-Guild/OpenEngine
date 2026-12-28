/**
 * @file RetiredBufferQueue.cpp
 * @brief Frame-counted destruction of replaced buffers.
 */

#include "Rendering/Core/RetiredBufferQueue.h"

namespace GameEngine
{
namespace Rendering
{

void RetiredBufferQueue::Retire(BufferHandle buffer)
{
    if (buffer.IsValid())
        m_Entries.push_back({buffer, kFrames});
}

void RetiredBufferQueue::Tick(IDevice& device)
{
    // Compacts in place and keeps the order of the entries that stay.
    size_t write = 0;
    for (size_t read = 0; read < m_Entries.size(); ++read)
    {
        Entry entry = m_Entries[read];
        if (--entry.FramesLeft == 0u)
        {
            device.DestroyBuffer(entry.Buffer);
            continue;
        }
        m_Entries[write++] = entry;
    }
    m_Entries.resize(write);
}

void RetiredBufferQueue::DestroyAll(IDevice& device)
{
    for (const Entry& entry : m_Entries)
        device.DestroyBuffer(entry.Buffer);
    m_Entries.clear();
}

void RetiredBufferQueue::Forget()
{
    m_Entries.clear();
}

} // namespace Rendering
} // namespace GameEngine
