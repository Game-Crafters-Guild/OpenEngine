#include "Graph/GraphAsset.h"

#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/PathUtils.h"

#include "Graph/GraphGlslAuthoring.h"
#include "Graph/SgGraphModelBridge.h"

#include "Rendering/ShaderGraph/SgGraphCompiler.h"
#include "Rendering/ShaderGraph/SgGraphFileIO.h"
#include "Rendering/ShaderGraph/SgNodeReflector.h"
#include "Rendering/ShaderGraph/SgTagParser.h"

#include <optional>
#include <string>
#include <utility>

namespace GameEngine
{

GraphAsset::GraphAsset(const GUID& guid, const std::filesystem::path& path)
    : Asset(guid, AssetType::Graph, path)
{
}

bool GraphAsset::Load()
{
    const std::filesystem::path path = GetPath();
    if (LowerCaseExtension(path) == ".glsl")
    {
        const auto parsed = ShaderGraph::ParseShaderGraphFile(path);
        if (ShaderGraph::IsShaderGraphSource(parsed.TagBlock))
        {
            if (!Graph::LoadModelFromShaderGraphComments(parsed.TagBlock, m_Model))
            {
                SetState(AssetState::Failed);
                return false;
            }
            SetState(AssetState::Loaded);
            return true;
        }
    }

    String text;
    if (!ReadFileTextShared(path, text))
    {
        SetState(AssetState::Failed);
        return false;
    }
    const bool ok = Graph::FromJson(text, m_Model);
    SetState(ok ? AssetState::Loaded : AssetState::Failed);
    return ok;
}

bool GraphAsset::LoadFromData(std::span<const uint8> data)
{
    std::string text(reinterpret_cast<const char*>(data.data()), data.size());
    if (ShaderGraph::IsShaderGraphSource(text))
    {
        const auto parsed = ShaderGraph::ParseShaderGraphSource(text);
        if (!Graph::LoadModelFromShaderGraphComments(parsed.TagBlock, m_Model))
        {
            SetState(AssetState::Failed);
            return false;
        }
        SetState(AssetState::Loaded);
        return true;
    }
    const bool ok = Graph::FromJson(text, m_Model);
    SetState(ok ? AssetState::Loaded : AssetState::Failed);
    return ok;
}

void GraphAsset::Unload()
{
    m_Model.Nodes.clear();
    m_Model.Links.clear();
    SetState(AssetState::Unloaded);
}

std::string SerializeMaterialGraphGlsl(const Graph::Model& model, const std::string& graphName)
{
    const auto doc = GraphModelToSgDocument(model, graphName);
    const std::filesystem::path projectNodesRoot;
    const auto& library = ShaderGraph::GetSharedNodeLibraryIndex(projectNodesRoot);
    const ShaderGraph::SgCompileResult compiled = ShaderGraph::SgGraphCompiler::Compile(doc, library);

    std::string serialized = Graph::AppendAuthoringJsonFence(
        ShaderGraph::SerializeGraphDocumentTags(doc), Graph::ToJson(model));
    if (!compiled.Success || compiled.Body.empty())
        return serialized;

    if (serialized.empty() || serialized.back() != '\n')
        serialized += '\n';
    serialized += compiled.Body;
    return serialized;
}

std::optional<std::string> SaveGraphToPath(const Graph::Model& model, const std::filesystem::path& path,
                                           std::string* reason)
{
    if (model.KindId == Graph::kKindIdMaterial && LowerCaseExtension(path) == ".glsl")
    {
        const std::string graphName = PathToNativeUtf8(path.stem());
        // `<stem>_built.glsl` is the derived surface the material pipeline consumes:
        // tags plus body only, no authoring fence to re-parse.
        if (graphName.ends_with("_built"))
        {
            const auto doc = GraphModelToSgDocument(model, graphName);
            const std::filesystem::path projectNodesRoot;
            const auto& library = ShaderGraph::GetSharedNodeLibraryIndex(projectNodesRoot);
            const ShaderGraph::SgCompileResult compiled =
                ShaderGraph::SgGraphCompiler::Compile(doc, library);
            std::string surface =
                ShaderGraph::SerializeGraphFileText(doc, compiled.Success ? compiled.Body : std::string{});
            if (!ShaderGraph::WriteGraphFileTextIfChanged(path, surface, reason))
                return std::nullopt;
            return surface;
        }

        std::string serialized = SerializeMaterialGraphGlsl(model, graphName);
        String existing;
        if (!(ReadFileTextShared(path, existing) && existing == serialized) &&
            !FileSystem::ReplaceFileContents(path, serialized, reason))
            return std::nullopt;
        return serialized;
    }

    // A new file takes the place of the old one, so a write that fails keeps the old graph whole.
    std::string text = Graph::ToJson(model);
    if (!FileSystem::ReplaceFileContents(path, text, reason))
        return std::nullopt;
    return text;
}

} // namespace GameEngine
