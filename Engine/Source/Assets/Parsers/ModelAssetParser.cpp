#include "Assets/Parsers/ModelAssetParser.h"
#include "Assets/Parsers/ParserExtractionHelpers.h"
#include "Assets/ModelAsset.h"
#include "../ModelAssetLoadFbx.h"
#include "../ModelAssetLoadGltf.h"

#include "AssetCore/DepEdge.h"
#include "AssetCore/GUID.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

namespace GameEngine
{

namespace
{

// Try to extract the JSON body from a .glb file. .glb structure:
//   12-byte header: magic "glTF" (LE u32) + version (u32) + total length (u32)
//   chunk 1:        length (u32) + type (u32) + data[length]      // type = "JSON"
//   chunk 2 (opt):  length (u32) + type (u32) + data[length]      // type = "BIN"
// Returns empty string on any header / chunk-type mismatch.
std::string ExtractGlbJson(const std::string& fileBytes)
{
    static constexpr uint32_t kGlbMagic = 0x46546C67u;     // "glTF" little-endian
    static constexpr uint32_t kJsonChunkType = 0x4E4F534Au; // "JSON" little-endian

    if (fileBytes.size() < 20)
        return {};

    uint32_t magic = 0;
    std::memcpy(&magic, fileBytes.data(), 4);
    if (magic != kGlbMagic)
        return {};

    uint32_t chunkLength = 0;
    uint32_t chunkType = 0;
    std::memcpy(&chunkLength, fileBytes.data() + 12, 4);
    std::memcpy(&chunkType, fileBytes.data() + 16, 4);
    if (chunkType != kJsonChunkType)
        return {};
    if (fileBytes.size() < static_cast<size_t>(20) + chunkLength)
        return {};

    return std::string(fileBytes.data() + 20, chunkLength);
}

// `path` in its spelling on disk, for messages: the registry folds a path's case on a case-insensitive file system.
std::string SpelledOnDisk(const std::filesystem::path& path)
{
    return PathToUtf8(FileSystem::PathAsOnDisk(path));
}

// The file the load reads for one image (ExternalGltfImageFile), as its absolute path. An image file that is
// not there gets a warning: the model loads without the image.
void EmitTextureFromUri(DepEdgeSink& sink,
                        const GUID& referrer,
                        const AssetMetadata& metadata,
                        std::string fieldLocator,
                        uint32_t ordinal,
                        const std::string& uri)
{
    const std::filesystem::path file = ExternalGltfImageFile(metadata.Path, uri).lexically_normal();
    if (file.empty())
    {
        if (!uri.empty() && !IsDataUri(uri))
            Logger::Log::Warning("Model '{}' names the image '{}', which is a URL or an absolute path: the model loads "
                                 "without it, and an export cannot ship it. Put the file in the project and name it "
                                 "by its path relative to the model.",
                                 SpelledOnDisk(metadata.Path), uri);
        return;
    }
    std::error_code error;
    if (!std::filesystem::exists(file, error))
        Logger::Log::Warning("Model '{}' names the image '{}', which is not there: the model loads without it, and "
                             "an export cannot ship it. Put the file at '{}'.",
                             SpelledOnDisk(metadata.Path), uri, SpelledOnDisk(file));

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

// Walk images[] in a glTF document, emitting one MaterialTexture edge per
// non-empty, non-data-URI entry. Locator is "images[N].uri".
void EmitImageEdgesFromGltfJson(DepEdgeSink& sink,
                                const GUID& referrer,
                                const AssetMetadata& metadata,
                                const nlohmann::json& doc)
{
    auto imagesIt = doc.find("images");
    if (imagesIt == doc.end() || !imagesIt->is_array())
        return;

    uint32_t ordinal = 0;
    for (size_t i = 0; i < imagesIt->size(); ++i)
    {
        const auto& image = (*imagesIt)[i];
        if (!image.is_object())
            continue;
        std::string uri = image.value("uri", std::string{});
        std::string locator = "images[" + std::to_string(i) + "].uri";
        EmitTextureFromUri(sink, referrer, metadata, std::move(locator), ordinal++, uri);
    }
}

// One edge per external buffer file the load opens (ExternalGltfBufferFiles), as its
// absolute path. A buffer file that is not there gets a warning: the model does not load without it.
void EmitBufferEdges(DepEdgeSink& sink, const GUID& referrer, const AssetMetadata& metadata, const std::string& body)
{
    const std::span<const uint8> bytes(reinterpret_cast<const uint8*>(body.data()), body.size());
    uint32_t ordinal = 0;
    for (const std::filesystem::path& file : ExternalGltfBufferFiles(bytes, metadata.Path))
    {
        std::error_code error;
        if (!std::filesystem::exists(file, error))
            Logger::Log::Warning("Model '{}' names a buffer file that is not there: the model does not load, and an "
                                 "export cannot ship the file. Put the file at '{}'.",
                                 SpelledOnDisk(metadata.Path), SpelledOnDisk(file));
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

    if (ext == ".gltf")
    {
        const std::string body = ParserExtraction::ReadFileBody(metadata.Path);
        if (body.empty())
            return false;

        nlohmann::json doc;
        try
        {
            doc = nlohmann::json::parse(body);
        }
        catch (const std::exception& e)
        {
            Logger::Log::Debug("ModelAssetParser::ExtractDependencies: glTF parse error in {}: {}",
                               PathToUtf8(metadata.Path), e.what());
            return false;
        }
        if (!doc.is_object())
            return false;

        EmitImageEdgesFromGltfJson(sink, referrer, metadata, doc);
        EmitBufferEdges(sink, referrer, metadata, body);
        return true;
    }

    if (ext == ".glb")
    {
        const std::string body = ParserExtraction::ReadFileBody(metadata.Path);
        if (body.empty())
            return false;

        const std::string json = ExtractGlbJson(body);
        if (json.empty())
            return false;

        nlohmann::json doc;
        try
        {
            doc = nlohmann::json::parse(json);
        }
        catch (const std::exception& e)
        {
            Logger::Log::Debug("ModelAssetParser::ExtractDependencies: glb JSON-chunk parse error in {}: {}",
                               PathToUtf8(metadata.Path), e.what());
            return false;
        }
        if (!doc.is_object())
            return false;

        EmitImageEdgesFromGltfJson(sink, referrer, metadata, doc);
        EmitBufferEdges(sink, referrer, metadata, body);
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
