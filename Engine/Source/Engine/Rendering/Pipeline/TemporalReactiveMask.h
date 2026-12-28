// The reactive mask of a view that resolves with TAA: the light late transparents (particles) add to each
// pixel this frame. They draw no motion vectors, so the resolve takes their share of a pixel's light from the
// current frame instead of the history (reactive_mask.glsl, taa_resolve.comp, taa_resolve_upscale.comp).

#pragma once

#include "Engine/Rendering/RenderServices.h"             // WorldPassTargetsRG
#include "Rendering/Materials/Shader/ShaderVariantKey.h" // MaterialKeyword

namespace GameEngine::Rendering
{
struct ColorBlendState;
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer::Pipeline
{
struct ViewDeclare;

/// Attach a cleared R16F mask at the colour's extent to the late transparent pass (location 1) and publish it as
/// Names::View::ReactiveMask. Returns MaterialKeyword::ReactiveMask, or None when the view does not resolve
/// with TAA (another mode, letterboxed) or its colour target is missing or multisampled.
Rendering::MaterialKeyword ContributeReactiveMaskTarget(ViewDeclare& d, RenderServices::WorldPassTargetsRG& targets);

/// The blend of the reactive mask attachment of a forward variant drawn with `passKeywords`: the colour
/// attachment's blend, so a fragment adds and hides the mask's light as it adds and hides its colour.
/// Identical states also need no independent blend. Other variants are left as built.
void ApplyReactiveMaskBlend(Rendering::MaterialKeyword passKeywords, Rendering::ColorBlendState& blend);

} // namespace GameEngine::Engine::Renderer::Pipeline
