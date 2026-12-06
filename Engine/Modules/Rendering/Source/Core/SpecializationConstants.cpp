/**
 * @file SpecializationConstants.cpp
 * @brief The pipeline cache hash of SpecializationConstants
 */

#include "Rendering/Core/SpecializationConstants.h"
#include <functional>

namespace GameEngine {
namespace Rendering {

    uint64_t SpecializationConstants::GetHash() const {
        // The entries walk in ascending id order, so the same constants added in
        // a different order give the same hash. The pipeline cache needs this:
        // otherwise it keeps one pipeline per call site.
        uint64_t hash = 0;
        for (const auto& [constantId, entry] : m_Entries) {
            hash ^= std::hash<uint32_t>{}(constantId) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
            hash ^= std::hash<uint32_t>{}(static_cast<uint32_t>(entry.Size))
                    + 0x9e3779b9 + (hash << 6) + (hash >> 2);
            for (size_t i = 0; i < entry.Size; ++i) {
                uint8_t byte = m_Data[entry.Offset + i];
                hash ^= std::hash<uint8_t>{}(byte) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
            }
        }
        return hash;
    }

} // namespace Rendering
} // namespace GameEngine
