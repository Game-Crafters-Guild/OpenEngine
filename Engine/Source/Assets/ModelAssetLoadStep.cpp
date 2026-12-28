#include "ModelAssetLoadGltf.h"
#include "AssetSourceScope.h"
#include "Assets/AssetLoadStep.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#if defined(GE_HAVE_CGLTF)
  #include <cgltf.h>
#endif

namespace GameEngine {

#if defined(GE_HAVE_CGLTF)
namespace {
// Names in `files` what a decode of the glTF `bytes` at `path` reads besides them, from what the registry holds:
// false when only the disk can tell whether one of them is in the project.
bool NameGltfDecodeFiles(std::span<const uint8> bytes, const std::filesystem::path& path,
                         const AssetRegistry& registry, Vector<AssetLoadFile>& files)
{
    const ModelFormat format = ModelAsset::FormatFromPath(path);
    if (format != ModelFormat::GLTF && format != ModelFormat::GLB)
        return true;
    // Only a document that names a URI reads a file besides its own; a .glb rarely names one.
    const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (text.find("\"uri\"") == std::string_view::npos)
        return true;
    cgltf_options options{};
    cgltf_data* parsed = nullptr;
    // A document that does not parse reads nothing; OpenGltfDocument refuses it in the decode.
    if (cgltf_parse(&options, bytes.data(), bytes.size(), &parsed) != cgltf_result_success || !parsed)
        return true;
    const std::unique_ptr<cgltf_data, decltype(&cgltf_free)> document(parsed, &cgltf_free);

    // The index in `files` of each path named, by its generic UTF-8 path.
    FastHashMap<String, size_t> named;
    const AssetSourceScope scope(registry);
    const std::string fullPath = PathToUtf8(path);
    for (cgltf_size index = 0; index < document->buffers_count; ++index) {
        const cgltf_buffer& buffer = document->buffers[index];
        // A path that is not UTF-8 names no file; the decode refuses the model.
        const std::optional<std::string> file = ExternalGltfBufferPath(buffer, fullPath);
        if (!file || file->empty())
            continue;
        std::filesystem::path bufferPath = NamedBufferPath(*file);
        const std::optional<bool> inside = scope.ContainsWithoutDisk(bufferPath);
        if (!inside)
            return false;
        if (!*inside)
            continue;
        const auto [entry, added] = named.try_emplace(PathToUtf8(bufferPath), files.size());
        if (added)
            files.push_back({.Path = std::move(bufferPath), .Read = {.Bytes = buffer.size}});
        else
            files[entry->second].Read.Bytes = std::max<uint64>(files[entry->second].Read.Bytes, buffer.size);
    }
    for (cgltf_size index = 0; index < document->images_count; ++index) {
        const cgltf_image& image = document->images[index];
        if (image.buffer_view || !image.uri || image.uri[0] == '\0' || IsDataUri(image.uri))
            continue;
        // A path that is not UTF-8 names no file; the decode refuses it.
        const std::optional<std::string> uriText = GltfUriText(image.uri);
        if (!uriText)
            continue;
        std::filesystem::path imagePath = ExternalGltfImageFile(path, *uriText);
        if (imagePath.empty())
            continue;
        // The load does not read an image outside the project, so the step does not read it either.
        const std::optional<bool> inside = scope.ContainsWithoutDisk(imagePath);
        if (!inside)
            return false;
        if (*inside && FindTrackedGltfImageWithoutDisk(imagePath).IsNull() &&
            named.try_emplace(PathToUtf8(imagePath), files.size()).second)
            files.push_back({.Path = std::move(imagePath)});
    }
    return true;
}

// Gives the decode the files the last batch read. A prefix past a file's end fails: such a file is read again to
// its end, so the decode tells a short file from an absent one.
AssetLoadStep AfterTheGltfFiles(AssetLoadState& state, GltfLoadSteps& steps)
{
    Vector<AssetLoadFile> again;
    for (size_t i = 0; i < steps.Named.size(); ++i)
    {
        FileSystem::FileReadResult& read = state.Files[i];
        if (read.Status == FileSystem::FileReadStatus::Failed && !steps.ReadsToTheEnd)
            again.push_back({.Path = steps.Named[i]});
        else
            state.GiveToDecode(steps.Named[i], read);
    }
    if (again.empty())
    {
        state.Plan.reset();
        return {};
    }
    steps.ReadsToTheEnd = true;
    steps.Named.clear();
    for (const AssetLoadFile& file : again)
        steps.Named.push_back(file.Path);
    return {.Files = std::move(again)};
}
} // namespace

AssetLoadStep ModelAsset::NextLoadStep(const AssetMetadata& metadata, AssetLoadState& state,
                                       const AssetRegistry& registry)
{
    if (!state.AssetBytes)
        return {.ReadAsset = true};
    if (auto* steps = std::any_cast<GltfLoadSteps>(&state.Plan))
        return AfterTheGltfFiles(state, *steps);
    Vector<AssetLoadFile> files;
    if (!NameGltfDecodeFiles(*state.AssetBytes, metadata.Path, registry, files))
    {
        state.Plan = GltfDecodeReadsTheDisk{};
        return {};
    }
    if (files.empty())
        return {};
    GltfLoadSteps steps;
    for (const AssetLoadFile& file : files)
        steps.Named.push_back(file.Path);
    state.Plan = std::move(steps);
    return {.Files = std::move(files)};
}
#else
AssetLoadStep ModelAsset::NextLoadStep(const AssetMetadata&, AssetLoadState& state, const AssetRegistry&)
{
    return ReadTheAssetThenDecode(state);
}
#endif // GE_HAVE_CGLTF

} // namespace GameEngine
