#pragma once

#include "Types/FlatMap.h"

#include <vector>
#include <cstdint>
#include <type_traits>
#include <cstring>

namespace GameEngine {
namespace Rendering {

    /**
     * @brief Specialization constant values of one pipeline, packed into one byte buffer.
     *
     * Each entry holds a constant id and the offset and size of its value in the buffer.
     * The Vulkan and Metal backends build their specialization info from the entries and
     * the buffer. GetHash keys the pipeline cache on the ids and the values.
     */
    class SpecializationConstants {
    public:
        /**
         * @brief Specialization constant entry
         */
        struct Entry {
            uint32_t ConstantId;
            uint32_t Offset;
            size_t Size;
        };

        SpecializationConstants() = default;
        ~SpecializationConstants() = default;

        /**
         * @brief Add a specialization constant
         * @tparam T Type of the constant (must be POD)
         * @param constantId Shader constant ID
         * @param value Initial value
         */
        template<typename T>
        void AddConstant(uint32_t constantId, const T& value) {
            static_assert(std::is_trivially_copyable_v<T>, "Specialization constants must be trivially copyable");
            
            Entry entry;
            entry.ConstantId = constantId;
            entry.Offset = static_cast<uint32_t>(m_Data.size());
            entry.Size = sizeof(T);

            // Add to data buffer
            size_t oldSize = m_Data.size();
            m_Data.resize(oldSize + sizeof(T));
            std::memcpy(m_Data.data() + oldSize, &value, sizeof(T));

            // Store entry
            m_Entries.InsertOrAssign(constantId, entry);
        }

        // Backend-agnostic accessors should be implemented in backend-specific layers.

        /**
         * @brief Check if there are any constants defined
         */
        bool IsEmpty() const { return m_Entries.Empty(); }

        /**
         * @brief Get total data size
         */
        size_t GetDataSize() const { return m_Data.size(); }

        /**
         * @brief Get raw data pointer (may be null if empty)
         */
        const uint8_t* GetDataPtr() const { return m_Data.empty() ? nullptr : m_Data.data(); }

        /**
         * @brief Get all constant entries in ascending id order; the backends build their specialization info from them
         */
        const FlatMap<uint32_t, Entry>& GetEntries() const { return m_Entries; }

        /**
         * @brief Generate a hash for shader variant management
         */
        uint64_t GetHash() const;

    private:
        FlatMap<uint32_t, Entry> m_Entries;
        std::vector<uint8_t> m_Data;
    };

} // namespace Rendering
} // namespace GameEngine
