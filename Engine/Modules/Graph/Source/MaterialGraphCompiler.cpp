#include "Graph/MaterialGraphCompiler.h"

#include "Graph/SgGraphModelBridge.h"

#include "Rendering/ShaderGraph/SgGraphCompiler.h"
#include "Rendering/ShaderGraph/SgGraphFileIO.h"
#include "Rendering/ShaderGraph/SgNodeReflector.h"
#include "Rendering/ShaderGraph/SgTagParser.h"

namespace GameEngine
{
namespace
{

const ShaderGraph::SgNodeLibraryIndex& BuildLibrary()
{
    return ShaderGraph::GetSharedNodeLibraryIndex();
}

} // namespace

MaterialGraphCompileResult MaterialGraphCompiler::Compile(const Graph::Model& model)
{
    MaterialGraphCompileResult result;
    if (model.KindId != Graph::kKindIdMaterial)
    {
        result.errors.push_back({"MaterialGraphCompiler: graph kind must be 'material'.", {}});
        return result;
    }

    const auto doc = GraphModelToSgDocument(model);
    const auto& library = BuildLibrary();
    const auto compiled = ShaderGraph::SgGraphCompiler::Compile(doc, library);
    result.success = compiled.Success;
    result.glslSource = compiled.Body;
    result.errors = compiled.Errors;

    const auto vertexPos = result.glslSource.find("\nvec3 ModifyVertex");
    if (vertexPos != std::string::npos)
    {
        result.vertexModifierSource = result.glslSource.substr(vertexPos + 1);
        result.glslSource = result.glslSource.substr(0, vertexPos + 1);
    }
    return result;
}

} // namespace GameEngine
