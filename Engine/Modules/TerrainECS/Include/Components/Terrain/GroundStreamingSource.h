#pragma once

#include "Types/Types.h"

#include <type_traits>

namespace GameEngine::Components
{

/// Asks for ground collision at this entity's place, wherever the cameras are. With a WorldTransform, the
/// entity is a ground point: each streamed terrain keeps its finest height pages and their page colliders
/// for Radius meters around it. Put it on a kinematic body that casts rays for its ground, at a place that a
/// game casts rays at far from every camera, or at a spawn point some frames before the spawn.
///
/// Sources are served before the dynamic bodies and characters, in at most a quarter of the pages the
/// terrain keeps for them (docs/terrain/ground-height.mdx); a source whose Radius does not fit keeps only
/// the ground around its place. A switched-off entity asks for nothing.
struct GroundStreamingSource
{
    // @ge-tooltip Meters around the entity that keep their ground collision. 0 keeps about half a terrain page on every side (64 m at 1 sample per meter), so a radius up to that adds nothing. A large radius can need more pages than the terrain keeps for sources; the source then keeps only the ground around its place, and the log says so. The terrain uses at most 256 m.
    // @ge-range 0 256
    float32 Radius = 0.0f;
};

static_assert(std::is_trivially_copyable_v<GroundStreamingSource>);
static_assert(std::is_standard_layout_v<GroundStreamingSource>);

} // namespace GameEngine::Components
