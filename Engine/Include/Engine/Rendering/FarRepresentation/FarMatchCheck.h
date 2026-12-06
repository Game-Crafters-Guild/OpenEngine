#pragma once

// The match check of a far form on the host (designs/rendering/far-representation.md, 2f): the directions it
// scores, the presets of its thresholds, and the size up to which a far form matches its mesh. The baker runs the
// check at bake time and stores its record in the far form's file.

#include "Assets/FarRepresentationCache.h"
#include "Engine/Rendering/FarRepresentation/FarMatchPreset.h"
#include "Mathematics/Vector3.h"
#include "Types/Types.h"

#include <cstdint>

namespace GameEngine::Engine::Renderer
{

/// The kFarMatchDirectionCount directions that the check scores, from the model's center toward the eye in the
/// model's frame: 64 triangle centers of the frame grid (every other cell on both axes, the lower and the upper
/// triangle in turn), 16 directions of a ground ring 4 degrees below the center, and the two poles.
const Vector<Mathematics::Vector3>& FarMatchDirections();

/// The gates of each size: the lowest tolerant coverage overlap (M1), the largest luminance difference (M3) and the
/// lowest share of the mesh's thin coverage that the far form keeps; at the anchor, the one size where the check reads
/// the normals, the largest diffuse light share difference (M4), in shares of full light. The density difference is
/// recorded and gates nothing.
struct FarMatchThresholds
{
    float TolerantOverlap = 0.0f;
    float Luminance = 0.0f;
    float ThinPartsKept = 0.0f;
    float NormalResponse = 0.0f;
};

FarMatchThresholds FarMatchThresholdsOf(FarMatchPreset preset);

/// How a far form matches its mesh under one set of thresholds.
struct FarMatch
{
    enum class Kind : uint8
    {
        Matched,     ///< it matches at its switch size, or its ladder is under the floor and nothing was checked
        Limited,     ///< a size under its switch size fails: it matches only below SizePx
        AboveLadder, ///< every checked size passes, but its switch size is above the largest checked size, where
                     ///< the model fills the reference view: it is used only below SizePx, the largest checked size
        NoSize,      ///< the smallest size of its ladder fails
    };

    Kind Result = Kind::Matched;
    /// The largest ladder size at and below which every size passes; the switch size when Matched.
    float SizePx = 0.0f;
    /// For Limited and NoSize, the index in the record of the smallest size that fails.
    uint32 FailedSize = 0;
};

/// The match of `record` under `thresholds`: the largest ladder size such that it and every smaller size pass,
/// never a size that the record does not hold. An M4 difference above its gate fails the anchor size.
FarMatch EvaluateFarMatch(const FarMatchRecord& record, const FarMatchThresholds& thresholds);

/// Where a far form's rows switch to its quad in a camera view, at an LOD bias of 0, as radii on screen in pixels.
/// A model draws its quad below both edges (lod_select.glsl, ge_FarDecision), so the smaller edge is the switch.
/// A near model goes far below it; a far model goes near again only above (1 + the view's dwell band) times it.
struct FarSwitchRadius
{
    /// The switch: the smaller of the two edges.
    float RadiusPx = 0.0f;
    /// The density term over the square root of the view's density budget; 0 when the budget is off.
    float BudgetRadiusPx = 0.0f;
    /// The match term: half the match size under the project's impostor match.
    float MatchRadiusPx = 0.0f;
    /// True when the budget edge is the switch, false when the match edge is.
    bool BudgetRules = false;
};

} // namespace GameEngine::Engine::Renderer
