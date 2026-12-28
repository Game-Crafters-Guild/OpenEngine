#pragma once

#include "Rendering/Core/Device.h"
#include "Types/FlatMap.h"

#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

// Descriptor sets keyed by their content: a layout and every write, in order. IDevice owns one,
// builds each miss through the backend and destroys the sets that Age and TakeAll hand back and
// that AgeAndDestroy passes to its callback. No backend call runs under m_Mutex, so it stays a
// leaf lock below every backend lock.
class DescriptorSetCache
{
  public:
    // With three frames in flight the upload buffer repeats every five frames. A pass that
    // runs every third frame shifts later offsets. Allow both to line up again before expiry.
    static constexpr uint64_t kFramesKeptAfterLastUse = 3u * IDevice::FrameRingDepth(3u);
    // Invalidated sets cannot hit again. Their retirement delay starts at last use.
    static constexpr uint64_t kEvictedFramesAfterLastUse = 5u + IDevice::kMaxSupportedFramesInFlight;

    static uint64_t HashContent(const DescriptorSetLayoutDesc& layout, std::span<const DescriptorWrite> writes);

    // The cached set that holds this content, marked as used in this frame. Invalid on a miss.
    DescriptorSetHandle Find(uint64_t key, const DescriptorSetLayoutDesc& layout,
                             std::span<const DescriptorWrite> writes);
    // Keep `set` for this content and return it, or return the set that another thread kept first.
    DescriptorSetHandle Insert(uint64_t key, const DescriptorSetLayoutDesc& layout,
                               std::span<const DescriptorWrite> writes, DescriptorSetHandle set);
    // Advance one frame. Move out unused and invalidated sets as their respective delays expire.
    void Age(std::vector<DescriptorSetHandle>& expired);
    // Advance one frame and pass each expired set to `destroy` outside m_Mutex. The scratch keeps its
    // capacity: a frame allocates only when more sets expire than in any earlier frame. Only the
    // device's frame step calls this, once per frame. `destroy` must not age the cache again.
    template <typename DestroyFn>
    void AgeAndDestroy(DestroyFn&& destroy)
    {
        m_ExpiredScratch.clear();
        Age(m_ExpiredScratch);
        for (const DescriptorSetHandle set : m_ExpiredScratch)
            destroy(set);
        m_ExpiredScratch.clear();
    }
    // Stop returning the sets that bind this resource. Age retires them after the GPU delay.
    void EvictUsing(BufferHandle buffer);
    void EvictUsing(TextureHandle texture);
    void EvictUsing(TextureViewHandle view);
    void EvictUsing(SamplerHandle sampler);
    // Move out every set, cached or evicted, for the device teardown.
    void TakeAll(std::vector<DescriptorSetHandle>& sets);

  private:
    struct Entry
    {
        DescriptorSetLayoutDesc Layout;
        std::vector<DescriptorWrite> Writes;
        DescriptorSetHandle Set{};
        uint64_t LastUsedFrame = 0;
    };
    struct EvictedSet
    {
        DescriptorSetHandle Set{};
        uint64_t LastUsedFrame = 0;
    };

    template <typename BindsResource>
    void EvictWhere(BindsResource bindsResource);

    std::mutex m_Mutex;
    FlatMap<uint64_t, Entry> m_Cached;
    std::vector<EvictedSet> m_Evicted;
    uint64_t m_Frame = 0;

    // Reused by AgeAndDestroy on the frame step. Empty outside that call.
    std::vector<DescriptorSetHandle> m_ExpiredScratch;
};

} // namespace Rendering
} // namespace GameEngine
