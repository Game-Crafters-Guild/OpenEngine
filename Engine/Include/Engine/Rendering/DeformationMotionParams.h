// The producer side of the composed motion variant's per-view block.
//
// The block itself is declared once in GLSL
// (Shaders/Includes/deformation_motion.glsl) and read by both stages of the
// motion variant. This header is its processor mirror plus the decision the
// producer makes before it can fill it: whether the view's history can be
// differenced this frame.
#pragma once

#include "Mathematics/Rect.h"
#include "Mathematics/Vector3Int.h"
#include "Rendering/Core/Handle.h"

#include <cstddef>
#include <cstdint>

namespace GameEngine::Engine::Renderer
{
struct ViewTemporalSample;

/// std140 mirror of the `DeformationMotionParams` block. The layout is pinned
/// on the shader side by
/// `DeformationMotionVariant.TheMotionBlockLayoutIsTheProducersUploadContract`
/// (128 bytes, members at 0 / 64 / 80 / 96 / 112); the static assertions below are
/// this side of that contract.
struct DeformationMotionParamsGPU
{
    /// The UNJITTERED relative view-projection of the frame this view last rendered, moved into the
    /// current render origin sector. Jitter here would add jitter(n) - jitter(n-1) to every motion vector.
    float PrevViewProj[16]{};
    /// x = previous animation lane, y = previous scroll lane, both as
    /// `float(cumulative - origin)` against the one deformation origin every
    /// view shares (ViewTemporalHistory.h). zw unused.
    float PrevTimeParams[4]{};
    /// (x, y, width, height) exactly as handed to SetViewport: the viewport's
    /// top-left corner and size in framebuffer pixels, BEFORE the backend's
    /// negative-height flip. The fragment measures gl_FragCoord from that
    /// corner.
    float ViewportRect[4]{};
    /// xy = this frame's temporal jitter as a viewport-UV offset. zw unused.
    float JitterUv[4]{};
    /// xyz = the eye of the frame this view last rendered, relative to the current render origin, the
    /// frame of PrevViewProj. A modifier that shapes the surface from the eye reads it at the previous
    /// endpoint. w unused.
    float PrevEyeRel[4]{};
};
static_assert(sizeof(DeformationMotionParamsGPU) == 128,
              "must match Shaders/Includes/deformation_motion.glsl");
static_assert(offsetof(DeformationMotionParamsGPU, PrevTimeParams) == 64);
static_assert(offsetof(DeformationMotionParamsGPU, ViewportRect) == 80);
static_assert(offsetof(DeformationMotionParamsGPU, JitterUv) == 96);
static_assert(offsetof(DeformationMotionParamsGPU, PrevEyeRel) == 112);

/// Reflection names a uniform block by its INSTANCE name, and the world pass's
/// set-0 resolution keys on that name exactly as it does for `Cam` and `Light`.
/// A provider registered under the type name never binds.
inline constexpr const char* kDeformationMotionParamsName = "MotionParams";

/// Last frame's skin pose for the skinned meshes of the deformer lane.
struct DeformationMotionSkinHistory
{
    /// Last frame's palette atlas ring; this frame's ring when there is no previous one.
    Rendering::BufferHandle PreviousPalette{};
    /// The (instance index, bone-slot offset into PreviousPalette) pairs, sorted by instance index.
    /// Bound over [PreviousPosesBufferOffset, PreviousPosesBufferOffset + PreviousPosesBytes).
    Rendering::BufferHandle PreviousPoses{};
    uint64_t PreviousPosesBufferOffset = 0;
    uint64_t PreviousPosesBytes = 0;
};

/// The history half of the block: what the view last rendered, and whether
/// this frame can be differenced against it. Resolved by the target's owner,
/// which is the one that rotated the history.
struct DeformationMotionEndpoint
{
    /// Last frame's skin pose, filled by the producer for the motion pass to bind.
    DeformationMotionSkinHistory SkinHistory{};
    /// The frame this view last rendered, or null when it has none.
    const ViewTemporalSample* Previous = nullptr;
    /// Whether `Previous` is a real earlier rendered frame rather than a
    /// stand-in for this one (ViewTemporalHistory::Advance's outPrevValid).
    bool PreviousValid = false;
    /// The sample this frame renders, or null when it has none. The previous view-projection moves into
    /// its render origin sector.
    const ViewTemporalSample* Current = nullptr;
};

/// The raster half: what the producer's pass is about to rasterize with.
/// Built by that pass from the very expressions it hands SetViewport and
/// ResolveJitteredCameraData, so the fragment's reconstruction cannot disagree
/// with the raster that produced its gl_FragCoord.
struct DeformationMotionRaster
{
    /// The rect handed to SetViewport: top-left corner and size in framebuffer
    /// pixels, before the backend's negative-height flip.
    Mathematics::Rect Viewport{};
    /// The view's frozen NDC jitter for this frame; zero when no jittered
    /// anti-aliasing drives the view.
    float NdcJitterX = 0.0f;
    float NdcJitterY = 0.0f;
    /// The render origin sector of the camera the pass rasterizes with
    /// (CameraData::renderOriginSector). The vertex stage takes positions
    /// relative to it, so the previous view-projection moves into it.
    Mathematics::Vector3Int RenderOriginSector{};
};

/// Fill `out`, or report that this view has no differenceable previous
/// endpoint this frame.
///
/// False means the discontinuity policy applies: the producer records no
/// deforming draw and the surface keeps the clear sentinel, which both
/// consumers already read as "no exact motion here". It never means "write a
/// zero vector" — a zero delta is a claim that the surface did not move.
bool BuildDeformationMotionParams(const DeformationMotionEndpoint& endpoint,
                                  const DeformationMotionRaster& raster,
                                  DeformationMotionParamsGPU& out);

} // namespace GameEngine::Engine::Renderer
