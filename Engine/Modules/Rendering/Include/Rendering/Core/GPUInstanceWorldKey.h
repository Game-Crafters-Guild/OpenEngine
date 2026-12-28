#pragma once

#include <cstdint>

namespace GameEngine
{
namespace Rendering
{

/// Folds a 64-bit world id into the 16-bit world tag that GPUInstance.flags
/// carries in bits 16..31 and that draw_command_scatter.comp compares against
/// the view's key. Instance stamping and view filtering must use this one fold:
/// a mismatch filters the world's instances out of its own views.
inline constexpr uint32_t PackWorldKey16(uint64_t worldId)
{
    return static_cast<uint32_t>((worldId ^ (worldId >> 32)) & 0xFFFFu);
}

/// The world tag that a view of `viewWorldId` keeps the instances of: 0, which keeps every instance, for an
/// untagged view (world id 0). draw_command_scatter.comp applies this filter to the view's slices.
inline constexpr uint32_t ViewWorldKey16(uint64_t viewWorldId)
{
    return viewWorldId == 0 ? 0u : PackWorldKey16(viewWorldId);
}

/// The 16-bit world tag in bits 16..31 of GPUInstance.flags, to compare with a PackWorldKey16 result.
/// draw_command_scatter.comp reads the same bits in its world-key filter: change both together.
inline constexpr uint32_t UnpackWorldKey16(uint32_t instanceFlags)
{
    return instanceFlags >> 16u;
}

} // namespace Rendering
} // namespace GameEngine
