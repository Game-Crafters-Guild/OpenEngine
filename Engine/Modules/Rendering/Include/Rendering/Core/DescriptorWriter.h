#pragma once

#include "Rendering/Core/Device.h"
#include "Types/InlineVector.h"
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

// Collects the writes of one descriptor set and applies them in order at Flush, one
// UpdateDescriptorSet for each write. Up to kInlineWrites one-resource writes request no
// memory after the thread's first write.
class DescriptorWriter
{
  public:
    explicit DescriptorWriter(IDevice* device, DescriptorSetHandle set)
        : m_Device(device), m_Set(set) {}

    // Single-element helpers
    DescriptorWriter& AddUniformBuffer(uint32_t binding, BufferHandle buf, size_t offset, size_t size)
    {
        PendingWrite w{};
        w.Type = DescriptorType::UniformBuffer;
        w.Binding = binding;
        w.Buffer = buf;
        w.Offset = offset;
        w.Size = size;
        m_Writes.PushBack(w);
        return *this;
    }
    DescriptorWriter& AddStorageBuffer(uint32_t binding, BufferHandle buf, size_t offset, size_t size)
    {
        PendingWrite w{};
        w.Type = DescriptorType::StorageBuffer;
        w.Binding = binding;
        w.Buffer = buf;
        w.Offset = offset;
        w.Size = size;
        m_Writes.PushBack(w);
        return *this;
    }
    DescriptorWriter& AddTexture(uint32_t binding, TextureHandle tex, uint32_t arrayElement = 0)
    {
        PendingWrite w{};
        w.Type = DescriptorType::Texture;
        w.Binding = binding;
        w.ArrayElement = arrayElement;
        w.Texture = tex;
        m_Writes.PushBack(w);
        return *this;
    }
    DescriptorWriter& AddSampler(uint32_t binding, SamplerHandle samp, uint32_t arrayElement = 0)
    {
        PendingWrite w{};
        w.Type = DescriptorType::Sampler;
        w.Binding = binding;
        w.ArrayElement = arrayElement;
        w.Sampler = samp;
        m_Writes.PushBack(w);
        return *this;
    }
    DescriptorWriter& AddCombinedImageSampler(uint32_t binding, TextureHandle tex, SamplerHandle samp, uint32_t arrayElement = 0)
    {
        PendingWrite w{};
        w.Type = DescriptorType::CombinedImageSampler;
        w.Binding = binding;
        w.ArrayElement = arrayElement;
        w.Texture = tex;
        w.Sampler = samp;
        m_Writes.PushBack(w);
        return *this;
    }
    DescriptorWriter& AddCombinedImageSampler(uint32_t binding, TextureViewHandle view, SamplerHandle samp)
    {
        PendingWrite w{};
        w.Type = DescriptorType::CombinedImageSampler;
        w.Binding = binding;
        w.TextureView = view;
        w.Sampler = samp;
        m_Writes.PushBack(w);
        return *this;
    }
    DescriptorWriter& AddStorageImage(uint32_t binding, TextureHandle tex)
    {
        PendingWrite w{};
        w.Type = DescriptorType::StorageImage;
        w.Binding = binding;
        w.Texture = tex;
        m_Writes.PushBack(w);
        return *this;
    }
    DescriptorWriter& AddStorageImage(uint32_t binding, TextureViewHandle view)
    {
        PendingWrite w{};
        w.Type = DescriptorType::StorageImage;
        w.Binding = binding;
        w.TextureView = view;
        m_Writes.PushBack(w);
        return *this;
    }

    DescriptorWriter& AddAccelerationStructure(uint32_t binding, TlasSlotHandle tlas)
    {
        PendingWrite w{};
        w.Type = DescriptorType::AccelerationStructure;
        w.Binding = binding;
        w.AccelerationStructure = tlas;
        m_Writes.PushBack(w);
        return *this;
    }

    // Array helpers: each keeps its lists as given, in a DescriptorSetUpdate of its own.
    DescriptorWriter& AddUniformBuffers(uint32_t binding, const std::vector<BufferHandle>& bufs, const std::vector<size_t>& offsets, const std::vector<size_t>& sizes)
    {
        DescriptorSetUpdate u{};
        u.binding = binding;
        u.type = DescriptorType::UniformBuffer;
        u.buffers = bufs;
        u.bufferOffsets = offsets;
        u.bufferRanges = sizes;
        AddList(std::move(u));
        return *this;
    }
    DescriptorWriter& AddStorageBuffers(uint32_t binding, const std::vector<BufferHandle>& bufs, const std::vector<size_t>& offsets, const std::vector<size_t>& sizes)
    {
        DescriptorSetUpdate u{};
        u.binding = binding;
        u.type = DescriptorType::StorageBuffer;
        u.buffers = bufs;
        u.bufferOffsets = offsets;
        u.bufferRanges = sizes;
        AddList(std::move(u));
        return *this;
    }
    DescriptorWriter& AddTextures(uint32_t binding, const std::vector<TextureHandle>& texs, uint32_t arrayElement = 0)
    {
        DescriptorSetUpdate u{};
        u.binding = binding;
        u.arrayElement = arrayElement;
        u.type = DescriptorType::Texture;
        u.textures = texs;
        AddList(std::move(u));
        return *this;
    }
    DescriptorWriter& AddSamplers(uint32_t binding, const std::vector<SamplerHandle>& samps, uint32_t arrayElement = 0)
    {
        DescriptorSetUpdate u{};
        u.binding = binding;
        u.arrayElement = arrayElement;
        u.type = DescriptorType::Sampler;
        u.samplers = samps;
        AddList(std::move(u));
        return *this;
    }
    DescriptorWriter& AddCombinedImageSamplers(uint32_t binding, const std::vector<TextureHandle>& texs, const std::vector<SamplerHandle>& samps, uint32_t arrayElement = 0)
    {
        DescriptorSetUpdate u{};
        u.binding = binding;
        u.arrayElement = arrayElement;
        u.type = DescriptorType::CombinedImageSampler;
        u.textures = texs;
        u.samplers = samps;
        AddList(std::move(u));
        return *this;
    }

    bool HasPendingUpdates() const { return !m_Writes.Empty(); }

    void Flush()
    {
        if (!m_Device || !m_Set.IsValid())
            return;
        for (const PendingWrite& w : m_Writes)
            Apply(w);
        m_Writes.Clear();
        m_Lists.clear();
    }

  private:
    // The ListIndex of a single-resource write, which has no list in m_Lists.
    static constexpr uint32_t kNoList = UINT32_MAX;
    // One Add: a single resource in its fields, or with ListIndex set, an array write in m_Lists.
    struct PendingWrite
    {
        DescriptorType Type = DescriptorType::UniformBuffer;
        uint32_t Binding = 0;
        uint32_t ArrayElement = 0;
        uint32_t ListIndex = kNoList;
        BufferHandle Buffer{};
        size_t Offset = 0;
        size_t Size = 0;
        TextureHandle Texture{};
        // A view write when valid, else Texture is written.
        TextureViewHandle TextureView{};
        SamplerHandle Sampler{};
        TlasSlotHandle AccelerationStructure{};
    };
    // The largest pass set takes 23 writes (the DDGI hardware trace), so every pass writer stays inline.
    // A writer with more writes requests memory once for each writer.
    static constexpr size_t kInlineWrites = 32;

    void AddList(DescriptorSetUpdate&& u)
    {
        PendingWrite w{};
        w.Type = u.type;
        w.Binding = u.binding;
        w.ListIndex = static_cast<uint32_t>(m_Lists.size());
        m_Lists.push_back(std::move(u));
        m_Writes.PushBack(w);
    }

    void Apply(const PendingWrite& w) const
    {
        if (w.ListIndex != kNoList)
        {
            const DescriptorSetUpdate& u = m_Lists[w.ListIndex];
            Validate(u);
            m_Device->UpdateDescriptorSet(m_Set, u);
            return;
        }
        switch (w.Type)
        {
        case DescriptorType::UniformBuffer:
            m_Device->UpdateBufferBinding(m_Set, w.Binding, w.Buffer, w.Offset, w.Size);
            return;
        case DescriptorType::StorageBuffer:
        {
            // Send the range as given, also 0. Every backend binds a range of 0 from the offset to the end of
            // the buffer, the same as no range.
            DescriptorSetUpdate& update = IDevice::ReusedBindingUpdate(w.Binding, 0, DescriptorType::StorageBuffer);
            update.buffers.push_back(w.Buffer);
            update.bufferOffsets.push_back(w.Offset);
            update.bufferRanges.push_back(w.Size);
            m_Device->UpdateDescriptorSet(m_Set, update);
            return;
        }
        case DescriptorType::Texture:
            m_Device->UpdateImageBinding(m_Set, w.Binding, w.Texture, w.ArrayElement);
            return;
        case DescriptorType::Sampler:
            m_Device->UpdateSamplerBinding(m_Set, w.Binding, w.Sampler, w.ArrayElement);
            return;
        case DescriptorType::CombinedImageSampler:
            if (w.TextureView.IsValid())
                m_Device->UpdateCombinedImageSamplerBinding(m_Set, w.Binding, w.TextureView, w.Sampler, w.ArrayElement);
            else
                m_Device->UpdateCombinedImageSamplerBinding(m_Set, w.Binding, w.Texture, w.Sampler, w.ArrayElement);
            return;
        case DescriptorType::AccelerationStructure:
            m_Device->UpdateAccelerationStructureBinding(m_Set, w.Binding, w.AccelerationStructure);
            return;
        case DescriptorType::StorageImage:
            if (w.TextureView.IsValid())
                m_Device->UpdateStorageImageBinding(m_Set, w.Binding, w.TextureView, w.ArrayElement);
            else
                m_Device->UpdateStorageImageBinding(m_Set, w.Binding, w.Texture, w.ArrayElement);
            return;
        }
    }

    static void Validate(const DescriptorSetUpdate& u)
    {
        if (!u.buffers.empty())
        {
            assert(u.bufferOffsets.size() == u.buffers.size() && "Offsets must match buffers length");
            assert(u.bufferRanges.size() == u.buffers.size() && "Ranges must match buffers length");
        }
        if (!u.textures.empty())
        {
            if (!u.samplers.empty())
            {
                assert(u.samplers.size() == u.textures.size() && "Samplers must match textures when using CombinedImageSampler");
            }
        }
    }

    IDevice* m_Device = nullptr;
    DescriptorSetHandle m_Set = INVALID_HANDLE;
    InlineVector<PendingWrite, kInlineWrites> m_Writes;
    std::vector<DescriptorSetUpdate> m_Lists;
};

} // namespace Rendering
} // namespace GameEngine
