#pragma once

// The capture of the match check (designs/rendering/far-representation.md, 2f): a perspective camera at the
// distance where the far form's sphere spans a ladder size in the reference view, and one pass whose tiles hold,
// per direction, the reference parts in row 0 and the candidate in row 1, in the surface capture shape.

#include "Assets/FarRepresentationCache.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "FarCapturePass.h"
#include "FarFrameGrid.h"
#include "Mathematics/Matrix4x4.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Types/Types.h"

#include <atomic>
#include <span>

namespace GameEngine::Engine::Renderer
{

class Material;
class RenderServices;
struct FarMatchScore;

/// The reference view that a size in pixels refers to: 60 degrees of vertical field over 659 pixels.
inline constexpr float kFarMatchViewFovDegrees = 60.0f;
inline constexpr float kFarMatchViewHeightPx = 659.0f;

/// A direction is scored when either image covers at least this many texels.
inline constexpr uint32 kFarMatchScoredTexels = 16u;

/// The sizes that the check draws a far form of switch size `switchSizePx` at, largest first:
/// switchSizePx * 2^(k / StepsPerOctave) from k = TopStep down to the last size at or above the floor. A size
/// above the reference view's height is not in the ladder: the model fills the view there. Empty when every
/// size is under the floor.
Vector<float> FarMatchLadder(float switchSizePx, const FarMatchLadderSpec& ladder);

/// The camera of one ladder size: at the origin looking along +Z, the sphere's center at Distance, the sphere's
/// diameter spanning the Tile samples of an image.
struct FarMatchView
{
    Rendering::CameraData Camera{};
    float NearPlane = 0.0f;
    float FarPlane = 0.0f;
    float Distance = 0.0f;
    /// The resolved image's side in texels, and its side in samples.
    uint32 SizePx = 0;
    uint32 Tile = 0;
};

/// The view at which a sphere of `sphereRadius` spans `sizePx` pixels of the reference view
/// (kFarMatchViewFovDegrees over kFarMatchViewHeightPx).
FarMatchView MakeFarMatchView(float sphereRadius, uint32 sizePx);

/// The model matrix that turns the model so that its eye along `axes` looks along +Z from the origin, the sphere
/// of `layout` centered at `distance`.
Mathematics::Matrix4x4 FarMatchModelMatrix(const FarFrameAxes& axes, const FarFormLayout& layout, float distance);

/// One part that a tile draws: a registered submesh's range, with its material, its node transform and the
/// winding that the capture variant was asked for.
struct FarMatchPart
{
    const Material* DrawMaterial = nullptr;
    const Rendering::MeshGPUEntry* Entry = nullptr;
    Rendering::MeshGPUEntryBindings Bindings{};
    FarCaptureRange Range;
    Mathematics::Matrix4x4 Node = Mathematics::Matrix4x4::Identity();
    Rendering::FrontFace Winding{};
};

/// The directions that one pass of `tile` samples holds, so that its four targets (two rows of tiles) stay
/// within the pass budget; at least one.
uint32 FarMatchDirectionsPerPass(uint32 tile);

/// Records one pass: for each of `models`, the tile in row 0 with the `reference` parts and the tile in row 1
/// with the `candidate` parts, each with that direction's model matrix times the part's node. Sets `failed`
/// when a draw does not record.
void RecordFarMatchTiles(RenderServices& services, Rendering::ViewId viewId, Rendering::RenderGraph::RGContext& ctx,
                         ResolvedPassResources resources, std::span<const FarMatchPart> reference,
                         std::span<const FarMatchPart> candidate, std::span<const Mathematics::Matrix4x4> models,
                         uint32 tile, std::atomic<bool>& failed);

/// Folds the score of `direction` into the worst values of `size`. A direction where both images cover fewer
/// than kFarMatchScoredTexels texels counts as unscored, moves no worst value and returns false. Of two directions
/// with the same worst value, the lower one stays, so the folds give the same record in any order.
bool FoldFarMatchScore(FarMatchSizeRecord& size, const FarMatchScore& score, uint32 direction);

/// Folds M4 at the anchor, `response` of `direction`, into `record`: the response of the largest magnitude stays.
/// Of two directions with the same magnitude, the lower one stays, so the folds give the same record in any order.
void FoldFarMatchNormalResponse(FarMatchRecord& record, float response, uint32 direction);

} // namespace GameEngine::Engine::Renderer
