#pragma once

// The measures of a far form against its mesh (designs/rendering/far-representation.md, 2f): the 2 x 2
// resolve of a surface capture, which the bake's finish also calls, and the scores M1 to M4, the density and the thin
// parts of a reference image and a candidate image (designs/rendering/far-form-lit-point-threshold-match.md, Q3).

#include "FarFrameGrid.h"
#include "Mathematics/Vector3.h"
#include "Types/Types.h"

#include <cstdint>
#include <span>

namespace GameEngine::Engine::Renderer
{

/// Samples per output texel side: a capture renders each image at twice its resolved size.
inline constexpr uint32 kFarCaptureSupersample = 2u;

/// The far material's alpha cutoff. A texel of the reference with coverage above 0 and at most this is thin: the
/// thin-parts measure reads it.
inline constexpr float kFarCoverageCutoff = 0.5f;

/// A resolved texel with at least this coverage is in the outline that M1, M2 and M4 read. A capture of meshes has the
/// coverage steps 0, 0.25, 0.5, 0.75 and 1; the level is midway between two steps, so the quad's continuous coverage
/// near a step of the meshes is on the same side of it, and a capture of meshes has the outline of a level of 0.5.
inline constexpr float kFarOutlineLevel = 0.375f;

/// The diffuse share of a light, the mean of max(0, n . l), for three fixed directions l of an image's frame and for
/// the light from the image's eye.
struct FarNormalResponse
{
    float Above = 0.0f; ///< l = +Y
    float Side = 0.0f;  ///< l = +X
    float Below = 0.0f; ///< l = -Y
    float Front = 0.0f; ///< l = toward the image's eye, along its view axis
};

/// One resolved image of Size x Size texels, rows top to bottom; each field holds Size * Size values.
struct FarResolvedImage
{
    uint32 Size = 0;
    /// The mean alpha of the texel's samples. For a capture of meshes, the share of the samples that the material's
    /// alpha test kept (0, 0.25, 0.5, 0.75 or 1); for the far quad's capture, its expected coverage.
    Vector<float> Coverage;
    /// Linear RGB base color, the mean over the samples weighted by alpha; 0 where no sample is kept.
    Vector<Mathematics::Vector3> LinearColor;
    /// Unit, in the frame that the resolve maps to.
    Vector<Mathematics::Vector3> Normal;
    /// The mean of the kept samples' unit normals weighted by alpha, not normalized: its length Lm is 1 where the
    /// normals agree and falls toward 0 as they spread. The unit fallback normal where no sample is kept.
    Vector<Mathematics::Vector3> MeanNormal;
    /// The capture's depth, the mean over the kept samples weighted by alpha; 1 where no sample is kept.
    Vector<float> Depth;
    /// Roughness with the normal variance folded in; 1 where no sample is kept.
    Vector<float> Roughness;
    /// The material's ambient occlusion, the mean over the kept samples weighted by alpha; 1 where no sample is kept.
    Vector<float> Occlusion;
    /// The material's transmission share, the mean over the kept samples weighted by alpha; 0 where no sample is kept.
    Vector<float> Transmission;
    /// The diffuse share of the kept samples, the mean weighted by alpha: for a capture of meshes the clamped cosine of
    /// each sample's normal, for a capture of normals that spread FarNormalDistributionDiffuse of each sample's
    /// unnormalized mean normal (the far quad's lighting). 0 where no sample is kept.
    Vector<FarNormalResponse> DiffuseShare;

    explicit FarResolvedImage(uint32 size);
};

/// The three targets of a surface capture (adapter_forward.glsl, GE_SURFACE_CAPTURE), Width samples per row. With
/// NormalDepth and Surface both empty, a resolve reads color and coverage only.
struct FarCaptureSamples
{
    std::span<const uint8> Color;       ///< RGBA8 sRGB: base color, and the coverage as alpha (0 for a cleared sample)
    std::span<const uint8> NormalDepth; ///< RGBA16F: the normal in the capture's world axes, and the depth
    std::span<const uint8> Surface;     ///< RGBA8: roughness, metallic, occlusion, transmission share
    uint32 Width = 0;
    /// The capture is of a surface whose normals spread (the far quad): each sample's normal is their unnormalized
    /// mean, and its length is the length of that mean. A capture of meshes holds unit normals.
    bool NormalDistribution = false;
};

/// The roughness of a texel whose unit normals average to length `meanLength`: the normal variance
/// sigma^2 = (1 - L) / L (TextureCook.h, the variance companion) folded into `roughness`, at most 1.
float FoldFarNormalVariance(float roughness, float meanLength);

/// The mean of max(0, n . l) over unit normals n whose mean has length `meanLength`, where `meanDotLight` is the dot
/// product of that unnormalized mean with the unit l, both in one frame: GE_NormalDistributionDiffuse of
/// standard_pbr.glsl, compiled from the shader's own source.
float FarNormalDistributionDiffuse(float meanLength, float meanDotLight);

/// Resolves the `size` x `size` texels whose 2 x 2 samples start at sample (originX, originY). `axes` maps a
/// sample's normal into the image's frame: Right, Up and Forward are the images of the capture's x, y and z
/// axes. A texel that keeps no sample takes the normal -axes.Forward. A color-only capture resolves coverage and
/// color, and leaves the surface fields of every texel at their values for no sample.
FarResolvedImage ResolveFarCapture(const FarCaptureSamples& samples, uint32 originX, uint32 originY, uint32 size,
                                   const FarFrameAxes& axes);

/// The scores of a candidate image against a reference image of the same size. M1, M2 and M4 read the outline at
/// kFarOutlineLevel, M4 as a mean over the image's own outline texels; M3 and the density read every covered texel.
struct FarMatchScore
{
    /// M1: 1 - (|A \ dil(B)| + |B \ dil(A)|) / |A u B|, with dil a 3 x 3 dilation: an outline error under one
    /// texel counts as none. 1 when neither image covers a texel.
    float TolerantOverlap = 0.0f;
    /// M2: |A n B| / |A u B|. 1 when neither image covers a texel.
    float Overlap = 0.0f;
    /// M3's inputs: the mean of the linear Rec.709 luminance of the base color over every texel with coverage above 0,
    /// weighted by coverage: the brightness that a frame shows.
    float ReferenceLuminance = 0.0f;
    float CandidateLuminance = 0.0f;
    /// M4's inputs: each image's diffuse share (FarResolvedImage::DiffuseShare), the mean over its outline texels. M4
    /// measures the diffuse term only: no specular, ambient, transmission or shadow.
    FarNormalResponse ReferenceResponse;
    FarNormalResponse CandidateResponse;
    uint32 ReferenceCovered = 0;
    uint32 CandidateCovered = 0;
    /// The sum of each image's texel coverage: the density measure's inputs.
    float ReferenceCoverage = 0.0f;
    float CandidateCoverage = 0.0f;
    /// The share of the reference's coverage in its thin texels that the candidate keeps. A thin texel keeps at most
    /// the largest candidate coverage of its 3 x 3 neighborhood, the tolerance of M1. 1 when no texel is thin.
    float ThinPartsKept = 1.0f;

    /// M3: the candidate's luminance over the reference's, minus 1; 0 when the reference's is 0.
    float LuminanceDifference() const;
    /// M4: the candidate's diffuse share minus the reference's, of the largest magnitude over the four lights.
    float NormalResponseDifference() const;
    /// The candidate's coverage sum over the reference's, minus 1: positive when the candidate is denser; 0 when the
    /// reference covers nothing.
    float Density() const;
};

/// Scores `candidate` against `reference`; both have the same Size.
FarMatchScore ScoreFarMatch(const FarResolvedImage& reference, const FarResolvedImage& candidate);

} // namespace GameEngine::Engine::Renderer
