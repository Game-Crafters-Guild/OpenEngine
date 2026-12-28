#include "Engine/Rendering/ShaderGraphMaterial.h"

#include "Graph/SgGraphModelBridge.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Materials/Shader/ShaderComposer.h"
#include "Rendering/Materials/UserKeyword.h"
#include "Rendering/ShaderGraph/SgGraphCompiler.h"
#include "Rendering/ShaderGraph/SgGraphFileIO.h"
#include "Rendering/ShaderGraph/SgPropertyBinding.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Rendering/ShaderGraph/SgPseudoNodes.h"
#include "Rendering/ShaderGraph/SgTagParser.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <system_error>

namespace GameEngine::Engine::Renderer
{
namespace
{

bool ParseFloat(const std::string& text, float& out)
{
    try
    {
        out = std::stof(text);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

std::vector<float> ParseVec(const std::string& text)
{
    std::vector<float> values;
    std::string cleaned = text;
    if (!cleaned.empty() && cleaned.front() == '(')
        cleaned.erase(cleaned.begin());
    if (!cleaned.empty() && cleaned.back() == ')')
        cleaned.pop_back();
    std::istringstream iss(cleaned);
    std::string token;
    while (std::getline(iss, token, ','))
    {
        float v = 0.f;
        if (ParseFloat(token, v))
            values.push_back(v);
    }
    return values;
}

std::filesystem::path FindProjectNodesRoot(const std::filesystem::path& graphGlslPath)
{
    std::filesystem::path dir = graphGlslPath.parent_path();
    for (int depth = 0; depth < 8 && !dir.empty(); ++depth)
    {
        if (dir.filename() == "Assets")
            return dir;
        dir = dir.parent_path();
    }
    return {};
}

constexpr uint8_t kIncludeVertexStage = 1u << 0;
constexpr uint8_t kIncludeFragmentStage = 1u << 1;
constexpr uint8_t kIncludeBothStages = kIncludeVertexStage | kIncludeFragmentStage;

uint8_t NodeStageMask(const ShaderGraph::SgNodeDefinition& definition)
{
    if (definition.Overloads.empty())
        return kIncludeBothStages;

    uint8_t stageMask = 0;
    for (const ShaderGraph::SgNodeOverload& overload : definition.Overloads)
    {
        switch (overload.Stage)
        {
        case ShaderGraph::SgShaderStage::Vertex:
            stageMask |= kIncludeVertexStage;
            break;
        case ShaderGraph::SgShaderStage::Fragment:
            stageMask |= kIncludeFragmentStage;
            break;
        case ShaderGraph::SgShaderStage::Any:
            stageMask |= kIncludeBothStages;
            break;
        }
    }
    return stageMask;
}

FlatMap<std::string, uint8_t> CollectNodeIncludeFiles(const ShaderGraph::SgGraphDocument& doc,
                                                      const ShaderGraph::SgNodeLibraryIndex& library)
{
    FlatMap<std::string, uint8_t> includesByFile;
    for (const ShaderGraph::SgGraphNode& node : doc.Nodes)
    {
        const std::string typeId = ShaderGraph::ResolveNodeTypeAlias(node.TypeId);
        const auto found = library.NodesByType.find(typeId);
        if (found == library.NodesByType.end())
            continue;
        const std::string& sourceFile = found->second.SourceFile;
        if (sourceFile.empty())
            continue;
        includesByFile.GetOrInsert(sourceFile) |= NodeStageMask(found->second);
    }
    return includesByFile;
}

std::string IncludeLineForSourceFile(const std::string& sourceFile)
{
    const std::filesystem::path nodesRoot = ShaderGraph::GetEngineGraphNodesRoot();
    const std::filesystem::path sourcePath = PathFromUtf8(sourceFile);
    std::error_code errorCode;
    const std::filesystem::path relativePath = std::filesystem::relative(sourcePath, nodesRoot, errorCode);
    if (!errorCode && !relativePath.empty())
        return "#include \"" + PathToUtf8(relativePath) + "\"\n";
    return "#include \"" + PathToUtf8(sourcePath) + "\"\n";
}

// Wrap a helper file when every referenced node from that file restricts itself to one stage.
std::string StageGuardedIncludeLine(const std::string& sourceFile, uint8_t stageMask)
{
    const std::string includeLine = IncludeLineForSourceFile(sourceFile);
    const std::string stageDefine(Rendering::kStageVertexDefine);
    if (stageMask == kIncludeVertexStage)
        return "#ifdef " + stageDefine + "\n" + includeLine + "#endif // " + stageDefine + "\n";
    if (stageMask == kIncludeFragmentStage)
        return "#ifndef " + stageDefine + "\n" + includeLine + "#endif // !" + stageDefine + "\n";
    return includeLine;
}

std::string BuildMaterializedBody(const ShaderGraph::SgGraphDocument& doc,
                                  const ShaderGraph::SgNodeLibraryIndex& library,
                                  const std::string& compiledBody,
                                  [[maybe_unused]] std::vector<std::string>& outErrors)
{
    const FlatMap<std::string, uint8_t> includes = CollectNodeIncludeFiles(doc, library);

    std::ostringstream body;
    for (const auto& [includePath, stageMask] : includes)
        body << StageGuardedIncludeLine(includePath, stageMask);
    if (!includes.Empty())
        body << '\n';
    body << compiledBody;
    return body.str();
}

// Subdirectory of the shader cache root that holds every materialized graph
// surface. Derived data, never project content.
constexpr const char* kGeneratedSurfaceDirName = "Generated";

// A generated surface's name comes from the material's identity key
// (MaterialSourceIdentityKey). Every spelling of the path gives one name, and the
// name does not change when the project or its cache moves.
std::filesystem::path MaterializedSurfacePath(
    const std::filesystem::path& materialPath,
    const ::GameEngine::Rendering::MaterialBuildContext& context)
{
    const std::string identityKey = ::GameEngine::Rendering::MaterialSourceIdentityKey(materialPath, context);
    if (identityKey.empty())
        return {};

    std::ostringstream name;
    name << PathToUtf8(PathFromUtf8(identityKey).stem()) << '_' << std::hex << std::setw(16) << std::setfill('0')
         << Hashing::Fnv1a64(identityKey) << "_built.glsl";
    return context.CacheRoot / kGeneratedSurfaceDirName / PathFromUtf8(name.str());
}

bool MaterializeShaderGraphSurface(const ShaderGraph::SgGraphDocument& doc,
                                   const std::string& graphName,
                                   const ShaderGraph::SgNodeLibraryIndex& library,
                                   std::string& outSource,
                                   std::vector<std::string>& outErrors)
{
    const auto compiled = ShaderGraph::SgGraphCompiler::Compile(doc, library);
    if (!compiled.Success)
    {
        outErrors.reserve(outErrors.size() + compiled.Errors.size());
        for (const ShaderGraph::SgDiagnostic& diagnostic : compiled.Errors)
            outErrors.push_back(diagnostic.Message);
        return false;
    }

    ShaderGraph::SgGraphDocument tagsDoc = doc;
    if (tagsDoc.GraphName.empty())
        tagsDoc.GraphName = graphName;
    tagsDoc.VariantDefines = compiled.VariantDefines;
    /* A materialized surface is a build artifact, and only its semantic tags are
       ever read back (@sg-variant by ShaderComposer and the vertex-attribute
       inference, @sg-property/@sg-texture/@sg-lighting from the authoring graph
       that produced it). Node layout, wiring and viewport are authoring state:
       carrying them here means dragging a node or panning the canvas rewrites
       every generated surface, misses the shader cache on content that did not
       change, and recompiles the material. */
    tagsDoc.Materialized = true;
    tagsDoc.Nodes.clear();
    tagsDoc.Edges.clear();
    tagsDoc.ViewportPanX = 0.f;
    tagsDoc.ViewportPanY = 0.f;
    tagsDoc.ViewportZoom = 1.f;
    /* A property's name and type are what the body compiled against; its
       default, range and hint are authoring metadata, and they are read from the
       authoring graph (ResolveSurfaceShaderFromGraph merges tags from the source
       and never from an already-materialized surface). Emitting them here would
       put a value in a file nothing reads, moving on every scrub. */
    for (ShaderGraph::SgGraphProperty& property : tagsDoc.Properties)
    {
        property.DefaultValue.clear();
        property.RangeMin.clear();
        property.RangeMax.clear();
        property.Hint.clear();
        property.IsPublic = false;
    }

    const std::string body = BuildMaterializedBody(doc, library, compiled.Body, outErrors);
    outSource = ShaderGraph::SerializeGraphFileText(tagsDoc, body);
    return true;
}

bool WriteMaterializedShaderGraphSurface(const ShaderGraph::SgGraphDocument& doc,
                                         const std::string& graphName,
                                         const std::filesystem::path& outputGlslPath,
                                         const ShaderGraph::SgNodeLibraryIndex& library,
                                         std::vector<std::string>& outErrors)
{
    std::string source;
    if (!MaterializeShaderGraphSurface(doc, graphName, library, source, outErrors))
        return false;

    if (!ShaderGraph::WriteGraphFileTextIfChanged(outputGlslPath, source))
    {
        outErrors.push_back("ShaderGraphMaterial: failed to write materialized surface to '" +
                            PathToUtf8(outputGlslPath) + "'.");
        return false;
    }
    return true;
}

} // namespace

bool IsGraphLivePreviewMaterialPath(const std::filesystem::path& materialAssetPath)
{
    if (materialAssetPath.empty())
        return false;

    bool sawGenerated = false;
    for (const auto& part : materialAssetPath)
    {
        const std::string lower = ToLowerAscii(PathToNativeUtf8(part));
        if (lower == "generated")
        {
            sawGenerated = true;
            continue;
        }
        if (sawGenerated && lower == "graphpreview")
            return true;
        sawGenerated = false;
    }

    const std::string stem = ToLowerAscii(PathToNativeUtf8(materialAssetPath.stem()));
    return stem.rfind("live_preview", 0) == 0;
}

GameEngine::Rendering::VertexAttributeFlags InferVertexAttributeFlagsFromDocument(
    const MaterialDocument& doc,
    const std::filesystem::path& materialAssetPath,
    const std::filesystem::path& resolvedSurfacePath)
{
    using GameEngine::Rendering::VertexAttributeFlags;
    if (materialAssetPath.empty())
        return VertexAttributeFlags::StandardMesh;

    if (IsGraphLivePreviewMaterialPath(materialAssetPath))
        return VertexAttributeFlags::StandardMeshWithTangent;

    if (doc.surfaceShader.empty())
        return VertexAttributeFlags::StandardMesh;

    // The chain searches the material's directory first, so a surface beside the material is the one it
    // resolved. A surface it found under another root is not a graph surface of this material.
    const std::filesystem::path surfacePath =
        (materialAssetPath.parent_path() / PathFromUtf8(doc.surfaceShader)).lexically_normal();
    std::error_code ec;
    if (std::filesystem::absolute(surfacePath, ec).lexically_normal() != resolvedSurfacePath.lexically_normal())
        return VertexAttributeFlags::StandardMesh;

    std::string content;
    if (!Rendering::ShaderComposer::ReadSourceFileText(surfacePath, content))
        return VertexAttributeFlags::StandardMesh;

    if (!ShaderGraph::IsShaderGraphSource(content))
        return VertexAttributeFlags::StandardMesh;

    const auto parsed = ShaderGraph::ParseShaderGraphSource(content);
    const auto graphDoc = ShaderGraph::ParseGraphDocumentFromTags(parsed.TagBlock);
    for (const std::string& def : graphDoc.VariantDefines)
    {
        if (def == "HAS_TANGENT")
            return VertexAttributeFlags::StandardMeshWithTangent;
    }
    return VertexAttributeFlags::StandardMesh;
}

bool IsShaderGraphSurfacePath(const std::filesystem::path& surfaceShaderPath)
{
    if (surfaceShaderPath.empty())
        return false;
    std::string source;
    if (!ReadFileTextShared(surfaceShaderPath, source))
        return false;
    return ShaderGraph::IsShaderGraphSource(source);
}

bool IsAlreadyMaterializedGraphSurface(const std::filesystem::path& surfaceShaderPath)
{
    if (surfaceShaderPath.empty())
        return false;
    std::string source;
    if (!ReadFileTextShared(surfaceShaderPath, source))
        return false;
    if (ShaderGraph::IsShaderGraphSource(source)
        && ShaderGraph::ParseGraphDocumentFromTags(ShaderGraph::ParseShaderGraphSource(source).TagBlock).Materialized)
        return true;
    // Surfaces materialized before the tag existed: a built body with the node
    // helper includes the compiler emitted for it.
    return source.find("SurfaceOutput EvaluateSurface") != std::string::npos
        && source.find("#include \"") != std::string::npos;
}

bool ResolveSurfaceShaderFromGraph(MaterialDocument& doc,
                                   const std::filesystem::path& materialPath,
                                   std::filesystem::path& outGraphPath,
                                   std::vector<std::string>& outErrors)
{
    outGraphPath.clear();

    if (!doc.surfaceGraphGuid.empty() || !doc.surfaceGraph.empty())
    {
        std::filesystem::path graphPath = PathFromUtf8(doc.surfaceGraph);
        if (graphPath.empty())
        {
            outErrors.push_back("ShaderGraphMaterial: surfaceGraphGuid set but path could not be resolved.");
            return false;
        }
        if (!graphPath.is_absolute())
            graphPath = (materialPath.parent_path() / graphPath).lexically_normal();

        outGraphPath = graphPath;

        doc.surfaceShader = PathToUtf8(std::filesystem::relative(graphPath, materialPath.parent_path()));
        doc.surfaceGraph.clear();
        doc.surfaceGraphGuid.clear();
    }

    if (doc.surfaceShader.empty())
        return true;

    std::filesystem::path surfacePath = PathFromUtf8(doc.surfaceShader);
    if (!surfacePath.is_absolute())
        surfacePath = (materialPath.parent_path() / surfacePath).lexically_normal();

    if (!IsShaderGraphSurfacePath(surfacePath))
        return true;

    if (IsAlreadyMaterializedGraphSurface(surfacePath))
        return true;

    outGraphPath = surfacePath;
    MergeShaderGraphTagsIntoDocument(surfacePath, doc);
    return true;
}

bool PrepareMaterialDocumentForShaderPackage(
    MaterialDocument& doc,
    const std::filesystem::path& materialPath,
    ::GameEngine::Rendering::MaterialBuildContext& context,
    std::vector<std::string>& outErrors,
    std::filesystem::path* outGraphSourcePath)
{
    outErrors.clear();
    if (outGraphSourcePath)
        outGraphSourcePath->clear();
    if (materialPath.empty())
    {
        outErrors.push_back("ShaderGraphMaterial: empty material path.");
        return false;
    }

    std::filesystem::path graphPath;
    if (!ResolveSurfaceShaderFromGraph(doc, materialPath, graphPath, outErrors))
        return false;

    const auto nodesRoot = ShaderGraph::GetEngineGraphNodesRoot();
    if (nodesRoot.empty())
    {
        // Without this include dir every node helper include fails, so the
        // compile error that follows would name a missing .glsl rather than the
        // missing staging that caused it.
        Logger::Log::Warning(
            "ShaderGraphMaterial: no shader graph nodes root beside this executable "
            "(expected '<exe dir>/Assets/Shaders/Graph/Nodes') — graph material '{}' will fail to "
            "resolve its node helper includes. The tree is staged next to the runtime by the "
            "build (ge_stage_shader_graph_nodes).",
            PathToNativeUtf8(materialPath));
    }
    else
    {
        const auto it = std::find(context.IncludeDirs.begin(), context.IncludeDirs.end(), nodesRoot);
        if (it == context.IncludeDirs.end())
            context.IncludeDirs.push_back(nodesRoot);
    }

    if (graphPath.empty())
        return true;

    if (outGraphSourcePath)
        *outGraphSourcePath = graphPath;

    if (context.CacheRoot.empty())
    {
        outErrors.push_back(
            "ShaderGraphMaterial: no shader cache root — the generated surface for '" +
            PathToUtf8(materialPath) + "' has nowhere to go.");
        return false;
    }

    const std::filesystem::path materializedPath =
        MaterializedSurfacePath(materialPath, context);
    if (materializedPath.empty())
    {
        outErrors.push_back("ShaderGraphMaterial: graph material '" + PathToUtf8(materialPath) +
                            "' is outside every mounted asset source, so its generated surface "
                            "has no stable name. Move it into the project's assets or a package; "
                            "an offline cook names extra roots with --scan.");
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(materializedPath.parent_path(), ec);
    if (ec)
    {
        outErrors.push_back("ShaderGraphMaterial: could not create generated-surface directory '" +
                            PathToUtf8(materializedPath.parent_path()) + "': " + ec.message());
        return false;
    }

    if (!WriteMaterializedShaderGraphSurfaceFromFile(graphPath, materializedPath, outErrors))
        return false;

    // The document identifies the physical file; composition spells its include
    // relative to the cache root, keeping host paths out of package keys and WGSL.
    if (std::find(context.IncludeDirs.begin(), context.IncludeDirs.end(), context.CacheRoot)
        == context.IncludeDirs.end())
        context.IncludeDirs.push_back(context.CacheRoot);
    doc.surfaceShader = PathToUtf8(materializedPath);
    return true;
}

bool MergeShaderGraphTagsIntoDocument(const std::filesystem::path& graphGlslPath, MaterialDocument& doc)
{
    const auto file = ShaderGraph::ParseShaderGraphFile(graphGlslPath);
    const auto graphDoc = ShaderGraph::ParseGraphDocumentFromTags(file.TagBlock);

    if (!graphDoc.LightingModel.empty())
        doc.lightingModel = graphDoc.LightingModel;

    ShaderGraph::ApplyShaderGraphPropertiesToMaterialDocument(graphDoc.Properties, doc);

    for (const auto& tex : graphDoc.Textures)
    {
        if (doc.textures.count(tex.Name))
            continue;
        doc.textures[tex.Name] = tex.Guid;
    }

    return true;
}

bool MaterializeShaderGraphSurfaceFromModel(const Graph::Model& model,
                                            const std::string& graphName,
                                            const std::filesystem::path& outputGlslPath,
                                            std::string& outSource,
                                            std::vector<std::string>& outErrors)
{
    outErrors.clear();
    outSource.clear();
    const auto doc = GraphModelToSgDocument(model, graphName);
    const auto nodesRoot = FindProjectNodesRoot(outputGlslPath);
    const auto& library = ShaderGraph::GetSharedNodeLibraryIndex(nodesRoot);
    return MaterializeShaderGraphSurface(doc, graphName, library, outSource, outErrors);
}

bool WriteMaterializedShaderGraphSurfaceFromModel(const Graph::Model& model,
                                                  const std::string& graphName,
                                                  const std::filesystem::path& outputGlslPath,
                                                  std::vector<std::string>& outErrors)
{
    std::string source;
    if (!MaterializeShaderGraphSurfaceFromModel(model, graphName, outputGlslPath, source, outErrors))
        return false;

    if (!ShaderGraph::WriteGraphFileTextIfChanged(outputGlslPath, source))
    {
        outErrors.push_back("ShaderGraphMaterial: failed to write materialized surface to '" +
                            PathToUtf8(outputGlslPath) + "'.");
        return false;
    }
    return true;
}

bool WriteMaterializedShaderGraphSurfaceFromFile(const std::filesystem::path& graphGlslPath,
                                                 const std::filesystem::path& outputGlslPath,
                                                 std::vector<std::string>& outErrors)
{
    outErrors.clear();
    if (graphGlslPath.empty() || outputGlslPath.empty())
    {
        outErrors.push_back("ShaderGraphMaterial: empty graph or output path.");
        return false;
    }

    const auto file = ShaderGraph::LoadGraphFile(graphGlslPath);
    const auto nodesRoot = FindProjectNodesRoot(graphGlslPath);
    const auto& library = ShaderGraph::GetSharedNodeLibraryIndex(nodesRoot);
    const std::string graphName = file.Document.GraphName.empty()
                                      ? PathToNativeUtf8(graphGlslPath.stem())
                                      : file.Document.GraphName;
    return WriteMaterializedShaderGraphSurface(file.Document, graphName, outputGlslPath, library,
                                               outErrors);
}

} // namespace GameEngine::Engine::Renderer
