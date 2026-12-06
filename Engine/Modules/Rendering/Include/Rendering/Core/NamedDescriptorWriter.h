#pragma once

#include "Rendering/Core/DescriptorWriter.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

// Name-based descriptor writer built on top of DescriptorWriter.
// Resolves binding names in one set of a ShaderMeta, which must outlive the writer.
class NamedDescriptorWriter
{
  public:
    NamedDescriptorWriter(IDevice* device,
                          DescriptorSetHandle set,
                          const ShaderMeta& meta,
                          uint32_t setIndex)
        : m_Writer(device, set), m_Meta(&meta), m_SetIndex(setIndex)
    {
    }
    // The writer reads the meta at each Add, so it cannot keep a temporary.
    NamedDescriptorWriter(IDevice*, DescriptorSetHandle, const ShaderMeta&&, uint32_t) = delete;

    bool Has(std::string_view name) const { return FindBinding(name).has_value(); }

    // Optional guard: allow caller to check if any writes are pending before Flush
    bool HasPendingUpdates() const { return m_Writer.HasPendingUpdates(); }

    // Single element helpers
    NamedDescriptorWriter& AddUniformBuffer(std::string_view name, BufferHandle buf, size_t offset, size_t size)
    {
        TryAddUniformBuffer(name, buf, offset, size);
        return *this;
    }
    NamedDescriptorWriter& AddStorageBuffer(std::string_view name, BufferHandle buf, size_t offset, size_t size)
    {
        TryAddStorageBuffer(name, buf, offset, size);
        return *this;
    }
    NamedDescriptorWriter& AddTexture(std::string_view name, TextureHandle tex, uint32_t arrayElement = 0)
    {
        TryAddTexture(name, tex, arrayElement);
        return *this;
    }
    NamedDescriptorWriter& AddSampler(std::string_view name, SamplerHandle samp, uint32_t arrayElement = 0)
    {
        TryAddSampler(name, samp, arrayElement);
        return *this;
    }
    NamedDescriptorWriter& AddCombinedImageSampler(std::string_view name, TextureHandle tex, SamplerHandle samp, uint32_t arrayElement = 0)
    {
        TryAddCombinedImageSampler(name, tex, samp, arrayElement);
        return *this;
    }

    // Array helpers
    NamedDescriptorWriter& AddUniformBuffers(std::string_view name,
                                             const std::vector<BufferHandle>& bufs,
                                             const std::vector<size_t>& offs,
                                             const std::vector<size_t>& sizes)
    {
        TryAddUniformBuffers(name, bufs, offs, sizes);
        return *this;
    }
    NamedDescriptorWriter& AddStorageBuffers(std::string_view name,
                                             const std::vector<BufferHandle>& bufs,
                                             const std::vector<size_t>& offs,
                                             const std::vector<size_t>& sizes)
    {
        TryAddStorageBuffers(name, bufs, offs, sizes);
        return *this;
    }
    NamedDescriptorWriter& AddTextures(std::string_view name, const std::vector<TextureHandle>& texs, uint32_t arrayElement = 0)
    {
        TryAddTextures(name, texs, arrayElement);
        return *this;
    }

    // TryAdd variants that return false when the binding name is missing
    bool TryAddUniformBuffer(std::string_view name, BufferHandle buf, size_t offset, size_t size)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddUniformBuffer(*binding, buf, offset, size);
        return true;
    }
    bool TryAddStorageBuffer(std::string_view name, BufferHandle buf, size_t offset, size_t size)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddStorageBuffer(*binding, buf, offset, size);
        return true;
    }
    bool TryAddTexture(std::string_view name, TextureHandle tex, uint32_t arrayElement = 0)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddTexture(*binding, tex, arrayElement);
        return true;
    }
    // No silent Add* twin on purpose: an unbound acceleration structure is not
    // a dimmer frame, it is a ray query reading an unwritten descriptor slot.
    // Callers must handle the miss.
    bool TryAddAccelerationStructure(std::string_view name, TlasSlotHandle tlas)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddAccelerationStructure(*binding, tlas);
        return true;
    }
    bool TryAddSampler(std::string_view name, SamplerHandle samp, uint32_t arrayElement = 0)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddSampler(*binding, samp, arrayElement);
        return true;
    }
    bool TryAddCombinedImageSampler(std::string_view name, TextureHandle tex, SamplerHandle samp, uint32_t arrayElement = 0)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddCombinedImageSampler(*binding, tex, samp, arrayElement);
        return true;
    }
    bool TryAddTextures(std::string_view name, const std::vector<TextureHandle>& texs, uint32_t arrayElement = 0)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddTextures(*binding, texs, arrayElement);
        return true;
    }
    bool TryAddSamplers(std::string_view name, const std::vector<SamplerHandle>& samps, uint32_t arrayElement = 0)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddSamplers(*binding, samps, arrayElement);
        return true;
    }
    bool TryAddUniformBuffers(std::string_view name, const std::vector<BufferHandle>& bufs, const std::vector<size_t>& offs, const std::vector<size_t>& sizes)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddUniformBuffers(*binding, bufs, offs, sizes);
        return true;
    }
    bool TryAddStorageBuffers(std::string_view name, const std::vector<BufferHandle>& bufs, const std::vector<size_t>& offs, const std::vector<size_t>& sizes)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddStorageBuffers(*binding, bufs, offs, sizes);
        return true;
    }

    void Flush() { m_Writer.Flush(); }

  private:
    // The binding that `name` has in the set; the last declaration of a name wins. An empty name has none.
    std::optional<uint32_t> FindBinding(std::string_view name) const
    {
        std::optional<uint32_t> found;
        if (name.empty())
            return found;
        for (const auto& s : m_Meta->Sets)
        {
            if (s.Set != m_SetIndex)
                continue;
            for (const auto& b : s.Bindings)
            {
                if (b.Name == name)
                    found = b.Binding;
            }
        }
        return found;
    }

    DescriptorWriter m_Writer;
    const ShaderMeta* m_Meta = nullptr;
    uint32_t m_SetIndex = 0;
};

} // namespace Rendering
} // namespace GameEngine
