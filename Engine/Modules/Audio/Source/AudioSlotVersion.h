#pragma once

#include <cstdint>
#include <limits>

namespace GameEngine::Audio
{

/// The version that a voice slot issues after `version`. The version skips 0, which names nothing, so the slot
/// stays in use after its last version: an old handle repeats only after 4,294,967,295 sounds in one slot.
constexpr std::uint32_t NextSlotVersion(std::uint32_t version)
{
    return version == std::numeric_limits<std::uint32_t>::max() ? 1u : version + 1u;
}

} // namespace GameEngine::Audio
