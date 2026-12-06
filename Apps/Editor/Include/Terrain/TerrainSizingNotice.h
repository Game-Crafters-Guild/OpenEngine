#pragma once

#include "Types/Types.h"

#include <string>

namespace GameEngine
{
class UIElement;
namespace TerrainECS
{
struct TerrainSizingPlan;
}
} // namespace GameEngine

namespace GameEngine::Editor
{

// Size and Samples Per Meter are two raw float drags that between them decide the terrain's
// resolution, its tile grid, which height source it resolves through, how much VRAM it costs,
// and how much of it is held at full detail — none of which either row shows. An author could
// set a legal pair and get a terrain that rendered nothing, with the only signal a log warning.
//
// These sentences are the derived consequence, rendered AT the rows that cause it. Kept in their
// own TU, like TerrainRuleNotices and TerrainVolumeNotices, so the wording is reachable from a
// test rather than only from a running editor.

// The summary of what the authored size and density buy: first the stored size when the tile grid
// is larger than the authored size, then resolution, meters per sample, and the tile grid or that
// nothing streams. Always present, so an author never has to guess what a drag did.
std::string DescribeTerrainSizing(const TerrainECS::TerrainSizingPlan& plan);

// What the terrain costs and what it gives up: the VRAM figure of its textures, the resident window
// for a terrain past the unified ceiling, and for a height pyramid that streams the density and the
// memory of the pinned pages it shows where no finer page is loaded. Empty for a degenerate terrain.
std::string DescribeTerrainResidency(const TerrainECS::TerrainSizingPlan& plan);

// Renders the two above under the size/density rows, warning-styled when the terrain is only
// partially resident (the far-field detail call). Adds nothing for a size that creation refuses.
void AddTerrainSizingNotice(UIElement* parent, float32 sizeX, float32 sizeZ, float32 samplesPerMeter);

} // namespace GameEngine::Editor
