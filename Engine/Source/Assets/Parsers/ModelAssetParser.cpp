#include "Assets/Parsers/ModelAssetParser.h"
#include "Assets/Parsers/ParserExtractionHelpers.h"
#include "Assets/ModelAsset.h"
#include "../ModelAssetLoadFbx.h"
#include "../ModelAssetLoadGltf.h"

#include "AssetCore/DepEdge.h"
#include "AssetCore/GUID.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Types/JsonStringText.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace GameEngine
{

namespace
{

// The file the load reads for one image (ExternalGltfImageFile), as its absolute path; `uri` as cgltf keeps it. An
// image file that is not there, or a path that names no file, gets a warning: the model loads without the image.
void EmitTextureFromUri(DepEdgeSink& sink,
                        const GUID& referrer,
                        const AssetMetadata& metadata,
                        std::string fieldLocator,
                        uint32_t ordinal,
                        const std::string& uri)
{
    const std::optional<std::string> text = GltfUriText(uri);
    if (!text)
    {
        Logger::Log::Warning("Model '{}' names an image by a path that is not UTF-8 ('{}'): the engine reads no file by "
                             "that name, so the model loads without it, and an export cannot ship it. Rename the file, "
                             "and name it in the model by UTF-8 text.",
                             metadata.Path.Shown(), RemoveControlCharacters(DecodeJsonStringText(uri).Text));
        return;
    }
    const std::filesystem::path file = ExternalGltfImageFile(metadata.Path, *text).lexically_normal();
    if (file.empty())
    {
        if (!text->empty() && !IsDataUri(*text))
            Logger::Log::Warning("Model '{}' names the image '{}', which is a URL or an absolute path: the model loads "
                                 "without it, and an export cannot ship it. Put the file in the project and name it "
                                 "by its path relative to the model.",
                                 metadata.Path.Shown(), *text);
        return;
    }
    if (!FileSystem::ContentOrDiskHasFile(file))
        Logger::Log::Warning("Model '{}' names the image '{}', which is not there: the model loads without it, and "
                             "an export cannot ship it. Put the file at '{}'.",
                             metadata.Path.Shown(), *text, PathToUtf8(file));

    DepEdge edge;
    edge.Referrer = referrer;
    edge.Kind = DepEdgeKind::MaterialTexture;
    edge.FieldLocator = std::move(fieldLocator);
    edge.Ordinal = ordinal;
    edge.TargetPath = PathToUtf8(file);

    if (!IsValidDepEdge(edge))
        return;

    sink.Emit(std::move(edge));
}

// One MaterialTexture edge per image of `uris` (GltfFileReferences::ImageUris) that names a file. The locator is "images[N].uri".
void EmitImageEdges(DepEdgeSink& sink, const GUID& referrer, const AssetMetadata& metadata,
                    const Vector<std::string>& uris)
{
    for (size_t index = 0; index < uris.size(); ++index)
    {
        if (uris[index].empty() || IsDataUri(uris[index]))
            continue;
        EmitTextureFromUri(sink, referrer, metadata, "images[" + std::to_string(index) + "].uri",
                           static_cast<uint32_t>(index), uris[index]);
    }
}

// One edge per external buffer file the load opens (GltfFileReferences::BufferFiles), as its absolute path. A buffer
// file that is not there, or a buffer path that is not UTF-8, gets a warning: the model does not load without it.
void EmitBufferEdges(DepEdgeSink& sink, const GUID& referrer, const AssetMetadata& metadata,
                     const GltfFileReferences& references)
{
    for (const auto& [index, uri] : references.UnnamedBuffers)
        Logger::Log::Warning("Model '{}' names buffer {} by a path that is not UTF-8 ('{}'): the engine reads no file "
                             "by that name, so the model does not load. Rename the file, and name it in the model by "
                             "UTF-8 text.",
                             metadata.Path.Shown(), index, RemoveControlCharacters(DecodeJsonStringText(uri).Text));
    uint32_t ordinal = 0;
    for (const std::filesystem::path& file : references.BufferFiles)
    {
        if (!FileSystem::ContentOrDiskHasFile(file))
            Logger::Log::Warning("Model '{}' names a buffer file that is not there: the model does not load, and an "
                                 "export cannot ship the file. Put the file at '{}'.",
                                 metadata.Path.Shown(), PathToUtf8(file));
        DepEdge edge;
        edge.Referrer = referrer;
        edge.Kind = DepEdgeKind::Other;
        edge.FieldLocator = "buffers.uri";
        edge.Ordinal = ordinal++;
        edge.TargetPath = PathToUtf8(file);
        if (IsValidDepEdge(edge))
            sink.Emit(std::move(edge));
    }
}

// One edge per material map that names a texture file (FbxImport::ListTextureFileUses), as the file's absolute path.
// The locator names the material and the map, for example "materials[0].normalMap" or "materials[0].opacity". An edge
// to a file outside the project gets the registry's warning, which names the fix. The load warns about a missing file.
void EmitFbxTextureEdges(DepEdgeSink& sink, const GUID& referrer, const AssetMetadata& metadata)
{
    uint32_t ordinal = 0;
    for (const FbxImport::TextureFileUse& use : FbxImport::ListTextureFileUses(metadata.Path))
    {
        DepEdge edge;
        edge.Referrer = referrer;
        edge.Kind = DepEdgeKind::MaterialTexture;
        edge.FieldLocator = "materials[" + std::to_string(use.MaterialIndex) + "]." + use.Map;
        edge.Ordinal = ordinal++;
        edge.TargetPath = PathToUtf8(use.Path);
        if (IsValidDepEdge(edge))
            sink.Emit(std::move(edge));
    }
}

} // namespace

bool ModelAssetParser::ExtractDependencies(const GUID& referrer,
                                           const AssetMetadata& metadata,
                                           DepEdgeSink& sink) const
{
    const std::string ext = LowerCaseExtension(metadata.Path);

    // cgltf reads the file, as the load does: a name that is not UTF-8 does not hide the files the model reads.
    if (ext == ".gltf" || ext == ".glb")
    {
        const std::string body = ParserExtraction::ReadFileBody(metadata.Path);
        if (body.empty())
            return false;
        std::string parseFailure;
        const std::optional<GltfFileReferences> references = ReadGltfFileReferences(
            std::span(reinterpret_cast<const uint8*>(body.data()), body.size()), metadata.Path, parseFailure);
        if (!references)
        {
            Logger::Log::Debug("ModelAssetParser::ExtractDependencies: {} does not parse as glTF ({})",
                               PathToUtf8(metadata.Path), parseFailure);
            return false;
        }
        EmitImageEdges(sink, referrer, metadata, references->ImageUris);
        EmitBufferEdges(sink, referrer, metadata, *references);
        return true;
    }

    // A file that does not read or parse still returns true: the syntactic fallback misfires on binary content.
    if (ext == ".fbx")
    {
        EmitFbxTextureEdges(sink, referrer, metadata);
        return true;
    }

    // Other formats (.obj, .blend): binary or .mtl-sidecar based. Returning true means "parser handled it; no
    // edges to emit." Future workstream: parse .mtl for .obj, fbtBlend for .blend.
    return true;
}

AssetLoadStep ModelAssetParser::NextLoadStep(const AssetMetadata& metadata, AssetLoadState& state,
                                             const AssetRegistry& registry) const
{
    return ModelAsset::NextLoadStep(metadata, state, registry);
}

} // namespace GameEngine
