/**
 * @file MaterialVertexAnimation.h
 * @brief The single predicate for "this material moves its own vertices".
 *
 * Either vertex-modifier form displaces the vertex in the vertex stage, from
 * inputs the CPU never sees: a modifier reads the shared animation clock
 * (`inst.deformationTimeSeconds`), so its depth can differ from last frame's
 * while every instance record is byte-identical.
 *
 * Every reader uses MaterialDeformsVertices: the depth class, the census and
 * its content signals, and the deformer lane. It treats any modifier as
 * animated, except a position-only modifier whose declared envelope resolved to
 * exactly 0 m at the frame's snapshot (Material::HasZeroDeformationEnvelope),
 * and the modifier of a surface shaded along the view ray (SurfaceShadesAlongRay,
 * the far form's quad), which reads its view and its instance and no clock.
 */
#pragma once

#include "Engine/Rendering/Material.h"

#include "Rendering/Materials/Shader/ShaderVariantKey.h"

namespace GameEngine::Engine::Renderer
{

/// True when the material has a vertex modifier of either form. The depth
/// vertex streams and the culling margin read this; it ignores the envelope.
inline bool MaterialHasVertexModifier(const Material& mat)
{
    namespace R = ::GameEngine::Rendering;
    const R::MaterialKeyword keywords = mat.GetVariantKey().materialKeywords;
    return R::HasKeyword(keywords, R::MaterialKeyword::HasVertexMod)
        || R::HasKeyword(keywords, R::MaterialKeyword::HasVertexOutputMod);
}

/// True when the material's modifier is its shader graph's Vertex Output node: it has the simple form
/// and names no vertex modifier file (Rendering::ApplyVertexModifierKeyword).
inline bool MaterialModifierIsShaderGraph(const Material& mat)
{
    namespace R = ::GameEngine::Rendering;
    return R::HasKeyword(mat.GetVariantKey().materialKeywords, R::MaterialKeyword::HasVertexMod)
        && mat.GetCompileSpec().vertexModifierPath.empty();
}

/// True when the material moves its vertices while the view holds still: it has a modifier, its snapshot does not
/// hold a zero envelope, and it does not shade along the view ray (that quad turns to the camera of a camera view and
/// to the light in a directional cascade, and reads no clock, so it holds still while its view does).
inline bool MaterialDeformsVertices(const Material& mat)
{
    namespace R = ::GameEngine::Rendering;
    return MaterialHasVertexModifier(mat) && !mat.HasZeroDeformationEnvelope() &&
           !R::HasKeyword(mat.GetVariantKey().materialKeywords, R::MaterialKeyword::SurfaceShadesAlongRay);
}

} // namespace GameEngine::Engine::Renderer
