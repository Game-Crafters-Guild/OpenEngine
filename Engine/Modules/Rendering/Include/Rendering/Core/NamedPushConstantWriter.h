#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Rendering/Core/CommandList.h"
#include "Types/InlineVector.h"

namespace GameEngine { namespace Rendering {

/// Builds a push-constant payload by member name from a program's reflected range.
/// The writer borrows the range's member table from the program's ShaderMeta, which must outlive it.
/// Building a writer for a range of up to 128 bytes and setting its members allocates nothing.
class NamedPushConstantWriter {
public:
    /// Binds the range with this name. When no range has the name, the writer is not valid.
    NamedPushConstantWriter(const ShaderMeta& meta, std::string_view rangeName)
    {
        for (const PushConstantRangeMeta& range : meta.PushConstants)
            if (range.Name == rangeName) { Bind(range); break; }
    }

    /// Binds the range with this id. When no range has the id, the writer is not valid.
    NamedPushConstantWriter(const ShaderMeta& meta, uint32_t rangeId)
    {
        for (const PushConstantRangeMeta& range : meta.PushConstants)
            if (range.Id == rangeId) { Bind(range); break; }
    }

    /// True when the constructor found the range.
    bool IsValid() const { return m_Range != nullptr; }
    /// The bound range's id, or UINT32_MAX when the writer is not valid.
    uint32_t GetRangeId() const { return m_Range ? m_Range->Id : UINT32_MAX; }
    /// The bound range's size in bytes, or 0 when the writer is not valid.
    uint32_t GetRangeSize() const { return m_Range ? m_Range->Size : 0u; }

    /// True when the range has a top-level member with this name.
    bool Has(std::string_view memberName) const { return FindMember(memberName) != nullptr; }

    /// The member's byte offset and size in the range, or no value for a wrong name.
    std::optional<std::pair<uint32_t,uint32_t>> GetOffsetAndSize(std::string_view memberName) const {
        const Member* member = FindMember(memberName);
        if (!member) return std::nullopt;
        return std::pair<uint32_t,uint32_t>{ member->Offset, member->Size };
    }

    /// Sets every byte of the payload to this value.
    void Clear(uint8_t value = 0) {
        std::fill(m_Buffer.begin(), m_Buffer.end(), value);
    }

    /// Copies `size` bytes to the member. Returns false and writes nothing for a wrong name,
    /// a size larger than the member, or bytes past the range's end.
    bool AddRaw(std::string_view memberName, const void* data, size_t size) {
        const Member* member = FindMember(memberName);
        if (!member) return false;
        m_NextMember = static_cast<std::size_t>(member - m_Range->Block.Members.data()) + 1;
        if (size > member->Size || (member->Offset + size) > m_Buffer.Size()) return false;
        std::memcpy(m_Buffer.begin() + member->Offset, data, size);
        return true;
    }

    /// Copies the value's bytes to the member, as AddRaw does.
    template<typename T>
    bool Add(std::string_view memberName, const T& value) {
        return AddRaw(memberName, &value, sizeof(T));
    }

    /// Sends the payload by the range's name, or by its id when the range has no name.
    /// Returns false when the writer is not valid or the command list is null.
    bool Flush(CommandList* cl, uint32_t offset = 0) const {
        if (!cl || !m_Range) return false;
        if (!m_Range->Name.empty()) {
            return cl->SetPushConstantsByName(m_Range->Name.c_str(), m_Buffer.begin(), m_Buffer.Size(), offset);
        } else {
            return cl->SetPushConstantsById(m_Range->Id, m_Buffer.begin(), m_Buffer.Size(), offset);
        }
    }

    /// A view of the whole payload, GetRangeSize() bytes. It is valid until the writer is destroyed.
    std::span<const uint8_t> GetBuffer() const { return { m_Buffer.begin(), m_Buffer.Size() }; }

private:
    /// Bytes of payload the writer keeps inline: the engine's push-constant policy, Vulkan's guaranteed size.
    static constexpr std::size_t kInlinePayloadBytes = 128;

    void Bind(const PushConstantRangeMeta& range) {
        m_Range = &range;
        m_Buffer.Resize(range.Size, 0);
    }

    // Top-level members only, matched by name. The scan starts after the member AddRaw found last
    // and wraps, so members set in the program's reflected order take one check each.
    const Member* FindMember(std::string_view memberName) const {
        if (!m_Range) return nullptr;
        const std::vector<Member>& members = m_Range->Block.Members;
        for (std::size_t i = m_NextMember; i < members.size(); ++i)
            if (members[i].Name == memberName) return &members[i];
        for (std::size_t i = 0; i < m_NextMember; ++i)
            if (members[i].Name == memberName) return &members[i];
        return nullptr;
    }

    const PushConstantRangeMeta* m_Range = nullptr;
    std::size_t m_NextMember = 0;
    InlineVector<uint8_t, kInlinePayloadBytes> m_Buffer;
};

}} // namespace
