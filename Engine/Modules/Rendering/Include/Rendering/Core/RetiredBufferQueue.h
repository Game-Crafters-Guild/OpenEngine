/**
 * @file RetiredBufferQueue.h
 * @brief Buffers that an owner replaced while frames in flight can still read them.
 */

#pragma once

#include "Rendering/Core/Device.h"

#include <cstdint>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

/// Holds replaced buffers until every frame that can read them is complete on the GPU.
/// A pass that the frame declared before the replacement still binds the old handle; Metal ends a destroyed handle at once.
/// The owner calls Tick once per device frame, and the kFrames-th Tick after Retire destroys the buffer.
class RetiredBufferQueue
{
  public:
    /// Ticks that a retired buffer stays alive: one more than the deepest frame pacing of any device.
    static constexpr uint32_t kFrames = IDevice::kMaxSupportedFramesInFlight + 1u;

    /// Keeps `buffer` alive for kFrames ticks. An invalid handle is ignored.
    /// Can allocate when the queue holds more buffers than ever before; a retire comes with a growth, not in a steady frame.
    void Retire(BufferHandle buffer);

    /// Counts one frame and destroys each buffer whose count ends. Allocates nothing.
    void Tick(IDevice& device);

    /// Destroys every retired buffer now. For an owner's shutdown, when no frame reads them.
    void DestroyAll(IDevice& device);

    /// Drops every retired handle with no destroy. For a device rebuild, which freed the buffers already.
    void Forget();

  private:
    struct Entry
    {
        BufferHandle Buffer{};
        uint32_t FramesLeft = 0;
    };
    std::vector<Entry> m_Entries;
};

} // namespace Rendering
} // namespace GameEngine
