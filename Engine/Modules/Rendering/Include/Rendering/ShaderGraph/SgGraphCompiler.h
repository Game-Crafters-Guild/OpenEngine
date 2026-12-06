#pragma once

#include "Rendering/ShaderGraph/SgTypes.h"

namespace GameEngine::ShaderGraph
{

class SgGraphCompiler
{
  public:
    static SgCompileResult Compile(const SgGraphDocument& doc, const SgNodeLibraryIndex& library);

    /// True when the surface of `doc` is also a simple vertex modifier, `vec3 ModifyVertex(vec3, InstanceData)`:
    /// an authoring graph whose VertexOutput node has a wired Position Offset, from which Compile emits it, or a materialized
    /// surface whose `@sg-variant` tags carry the HAS_VERTEX_MODIFIER that Compile added.
    static bool EmitsVertexModifier(const SgGraphDocument& doc);
};

} // namespace GameEngine::ShaderGraph
