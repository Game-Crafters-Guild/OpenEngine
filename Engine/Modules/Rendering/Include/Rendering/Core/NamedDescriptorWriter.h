#pragma once

#include "Rendering/Core/DescriptorWriter.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include <cstdint>
#include <optional>
#include <source_location>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

/// Writes the whole of one set by binding name, from a ShaderMeta that must outlive the writer.
/// Flush reports each declared binding that no Add wrote (an array counts as written when one element is), and
/// Add* reports a name the set does not declare: one error for each call site and shader, then an assert where
/// asserts are compiled in. TryAdd* does not report. The constructor reports a binding above 63, which no mask holds.
class NamedDescriptorWriter
{
  public:
    NamedDescriptorWriter(IDevice* device,
                          DescriptorSetHandle set,
                          const ShaderMeta& meta,
                          uint32_t setIndex,
                          std::source_location site = std::source_location::current())
        : m_Writer(device, set), m_Meta(&meta), m_SetIndex(setIndex)
    {
        for (const auto& s : meta.Sets)
        {
            if (s.Set != setIndex)
                continue;
            for (const auto& b : s.Bindings)
            {
                if (b.Binding < kCheckedBindings)
                    m_DeclaredBindings |= uint64_t{1} << b.Binding;
                else
                    ReportUncheckedBinding(b, site);
            }
        }
    }
    // The writer reads the meta at each Add, so it cannot keep a temporary.
    NamedDescriptorWriter(IDevice*, DescriptorSetHandle, const ShaderMeta&&, uint32_t) = delete;

    bool Has(std::string_view name) const { return FindBinding(name).has_value(); }

    // Optional guard: allow caller to check if any writes are pending before Flush
    bool HasPendingUpdates() const { return m_Writer.HasPendingUpdates(); }

    // Single element helpers. The set must declare `name`.
    NamedDescriptorWriter& AddUniformBuffer(std::string_view name, BufferHandle buf, size_t offset, size_t size,
                                            std::source_location site = std::source_location::current())
    {
        if (!TryAddUniformBuffer(name, buf, offset, size))
            ReportUndeclaredName(name, site);
        return *this;
    }
    NamedDescriptorWriter& AddStorageBuffer(std::string_view name, BufferHandle buf, size_t offset, size_t size,
                                            std::source_location site = std::source_location::current())
    {
        if (!TryAddStorageBuffer(name, buf, offset, size))
            ReportUndeclaredName(name, site);
        return *this;
    }
    NamedDescriptorWriter& AddTexture(std::string_view name, TextureHandle tex, uint32_t arrayElement = 0,
                                      std::source_location site = std::source_location::current())
    {
        if (!TryAddTexture(name, tex, arrayElement))
            ReportUndeclaredName(name, site);
        return *this;
    }
    NamedDescriptorWriter& AddSampler(std::string_view name, SamplerHandle samp, uint32_t arrayElement = 0,
                                      std::source_location site = std::source_location::current())
    {
        if (!TryAddSampler(name, samp, arrayElement))
            ReportUndeclaredName(name, site);
        return *this;
    }
    NamedDescriptorWriter& AddCombinedImageSampler(std::string_view name, TextureHandle tex, SamplerHandle samp,
                                                   uint32_t arrayElement = 0,
                                                   std::source_location site = std::source_location::current())
    {
        if (!TryAddCombinedImageSampler(name, tex, samp, arrayElement))
            ReportUndeclaredName(name, site);
        return *this;
    }
    NamedDescriptorWriter& AddStorageImage(std::string_view name, TextureHandle tex,
                                           std::source_location site = std::source_location::current())
    {
        if (!TryAddStorageImage(name, tex))
            ReportUndeclaredName(name, site);
        return *this;
    }
    NamedDescriptorWriter& AddStorageImage(std::string_view name, TextureViewHandle view,
                                           std::source_location site = std::source_location::current())
    {
        if (!TryAddStorageImage(name, view))
            ReportUndeclaredName(name, site);
        return *this;
    }

    // Array helpers
    NamedDescriptorWriter& AddUniformBuffers(std::string_view name,
                                             const std::vector<BufferHandle>& bufs,
                                             const std::vector<size_t>& offs,
                                             const std::vector<size_t>& sizes,
                                             std::source_location site = std::source_location::current())
    {
        if (!TryAddUniformBuffers(name, bufs, offs, sizes))
            ReportUndeclaredName(name, site);
        return *this;
    }
    NamedDescriptorWriter& AddStorageBuffers(std::string_view name,
                                             const std::vector<BufferHandle>& bufs,
                                             const std::vector<size_t>& offs,
                                             const std::vector<size_t>& sizes,
                                             std::source_location site = std::source_location::current())
    {
        if (!TryAddStorageBuffers(name, bufs, offs, sizes))
            ReportUndeclaredName(name, site);
        return *this;
    }
    NamedDescriptorWriter& AddTextures(std::string_view name, const std::vector<TextureHandle>& texs,
                                       uint32_t arrayElement = 0,
                                       std::source_location site = std::source_location::current())
    {
        if (!TryAddTextures(name, texs, arrayElement))
            ReportUndeclaredName(name, site);
        return *this;
    }

    // TryAdd variants that return false when the binding name is missing
    bool TryAddUniformBuffer(std::string_view name, BufferHandle buf, size_t offset, size_t size)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddUniformBuffer(*binding, buf, offset, size);
        MarkWritten(*binding);
        return true;
    }
    bool TryAddStorageBuffer(std::string_view name, BufferHandle buf, size_t offset, size_t size)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddStorageBuffer(*binding, buf, offset, size);
        MarkWritten(*binding);
        return true;
    }
    bool TryAddTexture(std::string_view name, TextureHandle tex, uint32_t arrayElement = 0)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddTexture(*binding, tex, arrayElement);
        MarkWritten(*binding);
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
        MarkWritten(*binding);
        return true;
    }
    bool TryAddSampler(std::string_view name, SamplerHandle samp, uint32_t arrayElement = 0)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddSampler(*binding, samp, arrayElement);
        MarkWritten(*binding);
        return true;
    }
    bool TryAddCombinedImageSampler(std::string_view name, TextureHandle tex, SamplerHandle samp, uint32_t arrayElement = 0)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddCombinedImageSampler(*binding, tex, samp, arrayElement);
        MarkWritten(*binding);
        return true;
    }
    bool TryAddCombinedImageSampler(std::string_view name, TextureViewHandle view, SamplerHandle samp)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddCombinedImageSampler(*binding, view, samp);
        MarkWritten(*binding);
        return true;
    }
    bool TryAddStorageImage(std::string_view name, TextureHandle tex)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddStorageImage(*binding, tex);
        MarkWritten(*binding);
        return true;
    }
    bool TryAddStorageImage(std::string_view name, TextureViewHandle view)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddStorageImage(*binding, view);
        MarkWritten(*binding);
        return true;
    }
    bool TryAddTextures(std::string_view name, const std::vector<TextureHandle>& texs, uint32_t arrayElement = 0)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddTextures(*binding, texs, arrayElement);
        MarkWritten(*binding);
        return true;
    }
    bool TryAddSamplers(std::string_view name, const std::vector<SamplerHandle>& samps, uint32_t arrayElement = 0)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddSamplers(*binding, samps, arrayElement);
        MarkWritten(*binding);
        return true;
    }
    bool TryAddUniformBuffers(std::string_view name, const std::vector<BufferHandle>& bufs, const std::vector<size_t>& offs, const std::vector<size_t>& sizes)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddUniformBuffers(*binding, bufs, offs, sizes);
        MarkWritten(*binding);
        return true;
    }
    bool TryAddStorageBuffers(std::string_view name, const std::vector<BufferHandle>& bufs, const std::vector<size_t>& offs, const std::vector<size_t>& sizes)
    {
        const std::optional<uint32_t> binding = FindBinding(name);
        if (!binding)
            return false;
        m_Writer.AddStorageBuffers(*binding, bufs, offs, sizes);
        MarkWritten(*binding);
        return true;
    }

    // Applies the writes, then reports each binding of the set that no Add of this writer wrote.
    void Flush(std::source_location site = std::source_location::current())
    {
        m_Writer.Flush();
        const uint64_t unwritten = m_DeclaredBindings & ~m_WrittenBindings;
        if (unwritten != 0)
            ReportUnwrittenBindings(unwritten, site);
    }

  private:
    // The masks hold bindings 0 to 63, one bit each; the constructor reports a higher binding.
    static constexpr uint32_t kCheckedBindings = 64;

    // The binding that `name` has in the set; the last declaration of a name wins, so Flush reports
    // the other declarations of a repeated name. An empty name has none.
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

    void MarkWritten(uint32_t binding)
    {
        if (binding < kCheckedBindings)
            m_WrittenBindings |= uint64_t{1} << binding;
    }

    friend struct NamedDescriptorWriterTestAccess;

    // True the first time that the call site `site` reports for `shader`, false after that, from any thread.
    // The list grows once for each new pair.
    static bool IsFirstReport(const std::source_location& site, const ShaderMeta* shader);

    // Cold paths: an error once for each call site and shader, then an assert where asserts are compiled in.
    void ReportUndeclaredName(std::string_view name, const std::source_location& site) const;
    void ReportUnwrittenBindings(uint64_t unwritten, const std::source_location& site) const;
    void ReportUncheckedBinding(const DescriptorBindingMeta& binding, const std::source_location& site) const;

    DescriptorWriter m_Writer;
    const ShaderMeta* m_Meta = nullptr;
    uint32_t m_SetIndex = 0;
    // One bit for each binding that the set declares, and one for each binding that an Add wrote.
    uint64_t m_DeclaredBindings = 0;
    uint64_t m_WrittenBindings = 0;
};

} // namespace Rendering
} // namespace GameEngine
