#include "Terrain/TerrainGrass/TerrainGrassVocabulary.h"

#include "Types/StringUtils.h"

#include <array>
#include <format>

namespace GameEngine::Editor::TerrainGrassVocabulary
{

std::string RenderModeTooltip(bool needsAlpha)
{
    std::string tooltip =
        "Dither: depth-correct dithered coverage (alpha-to-coverage under MSAA, "
        "screen-door otherwise). Blend: smooth alpha blending, far band drawn first; "
        "blades within a band composite in placement order.";
    if (!needsAlpha)
        tooltip += " Inactive while this grass carries no live alpha: with no alpha "
                   "anywhere in the view the draw is Opaque and neither mode applies.";
    return tooltip;
}

std::string RenderModeInactiveNote(bool needsAlpha)
{
    if (needsAlpha)
        return {};
    return "No live alpha here, so neither mode has anything to resolve and this row changes "
           "nothing — grass draws Opaque. To use Dither or Blend, enable Texture Grass and "
           "bind an albedo (or alpha map) that carries alpha. One draw serves every active "
           "terrain, so this row still counts while any other terrain needs the alpha path.";
}

std::string GroundTintHeightInactiveNote(bool automaticRootColor, bool splatRootColor)
{
    if (automaticRootColor && splatRootColor)
        return {};
    return "No ground color in the blade's gradient, so Ground Tint Height changes nothing. To use it, set "
           "Root Color to Auto and turn Splat Root Color on.";
}

std::string RangeTooltip()
{
    return "Distance at which density reaches zero, and the ceiling on how far grass is placed. "
           "The per-view instance budget can shorten it: near density is delivered as authored and "
           "distance is what pays for it, so a high density spends range.";
}

std::string RangeFitNote(float authoredRange, float deliveredRange, bool textureCards, float densityScale)
{
    if (densityScale <= 0.0f)
        return "Grass is off for this session. Restart without GE_TERRAIN_GRASS_DENSITY_SCALE to restore it.";
    std::string note;
    if (densityScale < 1.0f)
        note = std::format("GE_TERRAIN_GRASS_DENSITY_SCALE sets near density to {:g}% for this session.", densityScale * 100.0f);
    if (!(deliveredRange > 0.0f) || deliveredRange >= authoredRange - 0.5f)
        return note;
    // Names the density the fit was actually run on. A card terrain is fitted on cards/m², so
    // telling its author to lower a blade density would name a dial that did not shorten anything.
    const std::string unit = textureCards ? "cards per m²" : "blades per m²";
    const std::string range = "Grass reaches about " + std::to_string(static_cast<int>(deliveredRange + 0.5f)) + " m of the "
        + std::to_string(static_cast<int>(authoredRange + 0.5f)) + " m range. The per-view instance "
        "budget limits range. To reach farther, raise Density Falloff (Advanced) or lower the density in " + unit + ".";
    return note.empty() ? range : Join(std::array<std::string_view, 2>{note, range}, " ");
}

} // namespace GameEngine::Editor::TerrainGrassVocabulary
