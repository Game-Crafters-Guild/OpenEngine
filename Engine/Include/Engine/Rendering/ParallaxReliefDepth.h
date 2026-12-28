#pragma once

// Which draws write the depth of a parallax relief or of a surface shaded along the view ray, which read it,
// and how (parallax design, D7 to D9). The depth recorder, the world pass, the colour variant cache and the
// warm-up all decide through these, so the variants warmed are the ones drawn.
//
// The camera prepass owns the relief's depth: it writes the hit. A marching colour pass that can read that
// depth rebuilds the hit from it; a surface shaded along the view ray tests at its own point with a tolerance.
//
// ColorDepthTest: how a color variant tests the prepass's depth, nearer-or-equal or Equal.

#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"

#include <cstdint>

namespace GameEngine::Engine::Renderer
{
// Whether materials write their relief's depth (WritesReliefDepth). GE_PARALLAX_DEPTH_OFFSET=0 turns it off for
// parallax materials and for surfaces shaded along the view ray, which then shade and write depth at the polygon.
bool ParallaxDepthOffsetEnabled();

// Whether a material whose own keywords are `materialKeywords` writes its relief's depth: a parallax material, or a
// surface shaded along the view ray (SurfaceShadesAlongRay, the far form's quad).
inline bool WritesReliefDepth(Rendering::MaterialKeyword materialKeywords)
{
    return ParallaxDepthOffsetEnabled() &&
           (Rendering::HasKeyword(materialKeywords, Rendering::MaterialKeyword::Parallax) ||
            Rendering::HasKeyword(materialKeywords, Rendering::MaterialKeyword::SurfaceShadesAlongRay));
}

// Where a world pass's colour draws find the relief depth.
enum class ReliefDepthSource : uint8_t
{
    NoPrepass,                  // no prepass wrote this view's depth: the colour pass writes it
    PrepassUnreadable,          // a prepass wrote it, but a forward draw that writes its own depth keeps the pass's
                                // depth writable, so a relief colour draw marches and tests with a tolerance; a Mask
                                // head still tests Equal (ColorTestsPrepassCoverage)
    PrepassReadable,            // a prepass wrote it and the pass attaches it read-only, single-sampled
    PrepassReadableMultisample, // the same, multisampled
};

// The source for a world pass: whether the prepass wrote this depth, whether the pass attaches it
// read-only, and its sample count.
inline ReliefDepthSource WorldPassReliefDepthSource(bool depthPrepassWroteThisDepth, bool depthAttachedReadOnly,
                                                    uint32_t depthSampleCount)
{
    if (!depthPrepassWroteThisDepth)
        return ReliefDepthSource::NoPrepass;
    if (!depthAttachedReadOnly)
        return ReliefDepthSource::PrepassUnreadable;
    return depthSampleCount > 1u ? ReliefDepthSource::PrepassReadableMultisample : ReliefDepthSource::PrepassReadable;
}

// The world pass attaches its depth read-only when the prepass wrote that depth and no forward draw of the
// view writes its own depth there (ViewRegistry::PerViewResources::ForwardDrawsWritingDepth).
inline bool WorldPassDepthReadOnly(bool depthPrepassWroteThisDepth, uint32_t forwardDrawsWritingDepth)
{
    return depthPrepassWroteThisDepth && forwardDrawsWritingDepth == 0u;
}

// The relief-depth pass keywords the world pass adds to one Opaque or Mask material's colour draw (a Blend or a
// transmissive one writes no depth). Only the relief march rebuilds its hit from the prepass's depth; a surface
// shaded along the view ray computes its point again and tests at it with the tolerance.
inline Rendering::MaterialKeyword WorldPassReliefDepthKeywords(Rendering::MaterialKeyword materialKeywords,
                                                               MaterialAlphaMode alphaMode, ReliefDepthSource source)
{
    using Rendering::MaterialKeyword;
    if (!WritesReliefDepth(materialKeywords) || alphaMode == MaterialAlphaMode::Blend ||
        Rendering::HasKeyword(materialKeywords, MaterialKeyword::Transmission))
        return MaterialKeyword::None;
    if (!Rendering::HasKeyword(materialKeywords, MaterialKeyword::Parallax) && source != ReliefDepthSource::NoPrepass)
        return MaterialKeyword::ParallaxDepthOffset | MaterialKeyword::ParallaxDepthTolerance;
    switch (source)
    {
    case ReliefDepthSource::PrepassReadable:
        return MaterialKeyword::ParallaxDepthFromPrepass;
    case ReliefDepthSource::PrepassReadableMultisample:
        return MaterialKeyword::ParallaxDepthFromPrepass | MaterialKeyword::ParallaxPrepassDepthMultisample;
    case ReliefDepthSource::PrepassUnreadable:
        return MaterialKeyword::ParallaxDepthOffset | MaterialKeyword::ParallaxDepthTolerance;
    case ReliefDepthSource::NoPrepass:
        break;
    }
    return MaterialKeyword::ParallaxDepthOffset;
}

// The keywords a world pass draws a scene entity's colour with: the pass's keywords, GE_INSTANCED
// (entity batches fetch their instances indirectly, even for a caller that passes no keywords) and
// the relief depth a parallax material writes or reads (WorldPassReliefDepthKeywords). The world
// pass's entity draws and the scene warm (SceneDrawWarm) both take their keys from here.
inline Rendering::MaterialKeyword WorldEntityColorKeywords(Rendering::MaterialKeyword passKeywords,
                                                           Rendering::MaterialKeyword materialKeywords,
                                                           MaterialAlphaMode alphaMode, ReliefDepthSource source)
{
    return passKeywords | Rendering::MaterialKeyword::Instanced |
           WorldPassReliefDepthKeywords(materialKeywords, alphaMode, source);
}

// Whether a colour variant's pipeline writes depth: the material's own setting, off for a variant that
// reads the prepass's relief depth or tests against it with a tolerance, either of which must leave it in
// the buffer exactly as the prepass wrote it.
inline bool ColorVariantWritesDepth(bool materialWritesDepth, Rendering::MaterialKeyword passKeywords)
{
    return materialWritesDepth &&
           !Rendering::HasKeyword(passKeywords, Rendering::MaterialKeyword::ParallaxDepthFromPrepass) &&
           !Rendering::HasKeyword(passKeywords, Rendering::MaterialKeyword::ParallaxDepthTolerance);
}

// How a color variant's pipeline tests depth. Pipeline state only: both use the same shader.
enum class ColorDepthTest : uint8_t
{
    Material,       // the material pipeline's own test and depth write
    EqualToPrepass, // Equal, no depth write: a Mask head the camera prepass drew (PrepassDrawsMaskHead)
};
} // namespace GameEngine::Engine::Renderer
