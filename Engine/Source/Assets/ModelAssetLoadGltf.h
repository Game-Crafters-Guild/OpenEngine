#pragma once

// How the glTF loader opens a file and charges its animations' keys: a document passes every check below or is
// refused before any of its accessors is read. ModelAsset::LoadGLTF, the glTF clip path in AnimationClip, the
// model parser and the glTF allocation budget share these rules.

#include "AssetCore/GUID.h"
#include "Types/ByteBuffer.h"
#include "Types/Types.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

struct cgltf_buffer;
struct cgltf_data;

namespace GameEngine {

/// The UTF-8 path of the file cgltf_load_buffers opens for `buffer` of the glTF file at the UTF-8 path
/// `fullPath`: the text of `fullPath` up to its last '/' or '\', then the percent-decoded URI. Empty for a
/// data URI, a URL or no URI (the binary chunk of a .glb).
std::string ExternalGltfBufferPath(const cgltf_buffer& buffer, const std::string& fullPath);

/// True when `uri` is a data URI: the document's JSON holds its bytes, and no file is read for it.
inline bool IsDataUri(std::string_view uri)
{
    return uri.starts_with("data:");
}

/// The external buffer files a load of `bytes`, the glTF or glb at `model`, opens, by the load's own rule
/// (ExternalGltfBufferPath). Sorted, without duplicates. Empty for another format.
Vector<std::filesystem::path> ExternalGltfBufferFiles(std::span<const uint8> bytes, const std::filesystem::path& model);

/// The file a load reads for the glTF image `uri` of the model at `model`: the URI as written (UTF-8, no
/// percent-decode) relative to the model's folder. Empty for an empty URI, a data URI, a URL or a path with a root: the load
/// and an export refuse it.
std::filesystem::path ExternalGltfImageFile(const std::filesystem::path& model, std::string_view uri);

// The path by which a load's step names the buffer file at the UTF-8 path `utf8` (ModelAsset::NextLoadStep), and
// by which its decode finds the bytes: the spelling, made lexically normal, so the step reads no file.
std::filesystem::path NamedBufferPath(std::string_view utf8);

// ModelImport::FindTrackedImage for a load step: the GUID that the engine's registry holds at the path as spelled. An image
// the decode registers was read for it too, and the decode does not use those bytes.
GUID FindTrackedGltfImageWithoutDisk(const std::filesystem::path& imagePath);

// The plan of a model load whose step could not tell without the disk whether a file it reads is in the
// project: it named no file, and the decode reads its files from the disk.
struct GltfDecodeReadsTheDisk
{
};

// The files the last batch of a model load's step named, in their order.
struct GltfLoadSteps
{
    Vector<std::filesystem::path> Named;
    // The batch reads files whose prefix read failed, to their end.
    bool ReadsToTheEnd = false;
};

using GltfExternalBufferStorage = std::unordered_map<std::filesystem::path, ByteBuffer>;

/// Frees the parsed document, then the external file bytes it read from the disk for its buffers.
struct GltfDocumentRelease
{
    std::unique_ptr<GltfExternalBufferStorage> ExternalBuffers;
    void operator()(cgltf_data* document);
};

/// The deepest node hierarchy a glTF file may hold, in levels from a scene root (the root is level 1).
inline constexpr size_t kMaxGltfNodeDepth = 4096;

/// The most vertices MergeStaticPrimitivesByMaterial merges into one mesh: its indices are uint32. On a
/// 32-bit target (wasm32) the cap is size_t's maximum, which no mesh there can reach.
inline constexpr size_t kMaxMergedGltfVertices =
    static_cast<size_t>(std::min<uint64_t>(uint64_t{1} << 32, std::numeric_limits<size_t>::max()));

/// A parsed glTF document whose buffers are loaded; empty when the file was refused.
using GltfDocument = std::unique_ptr<cgltf_data, GltfDocumentRelease>;

/// Parses a .gltf or .glb file and loads its buffers (external ones beside `path`); empty when it does not parse, needs
/// an extension the engine lacks, a buffer does not load, or validation or an engine limit refuses it. One logged error
/// names `path` and the reason (kept in `refusal` when set). A document opened in an asset decode must not outlive it.
GltfDocument OpenGltfDocument(std::span<const uint8> bytes, const std::filesystem::path& path,
                              std::string* refusal);

struct Mesh;

/**
 * @brief Merges the static triangle meshes of a glTF model that share a material into one mesh per
 *        material, baking each source node's transform into the vertices, when the model has at
 *        least 32 such meshes and more than twice as many of them as materials.
 *
 * Skinned, morphed, non-triangle, multiply placed and LOD-chained meshes stay as they are. A
 * material's group whose merged vertex count would pass `maxMergedVertices` (the loader passes
 * kMaxMergedGltfVertices) stays unmerged, with a warning that names `modelName` and the material.
 */
void MergeStaticPrimitivesByMaterial(Vector<Mesh>& meshes, std::string_view modelName, size_t maxMergedVertices);

class GltfAllocationBudget;

/**
 * @brief Charges `budget` with the keys the glTF clip path sizes for animation `animationIndex` of
 *        `document`: one Animation::AnimKeyframe per element of the input of each channel with a
 *        sampler, an input, an output and a target node (a channel the clip path skips for its path
 *        is charged too).
 *
 * @return Empty when every channel fits; otherwise the first channel that does not, described for a
 *         refusal: "channel 3 of animation 0 ('Walk') has a key time accessor " and the budget's reason.
 */
std::string ChargeAnimationKeys(const cgltf_data& document, size_t animationIndex, GltfAllocationBudget& budget);

} // namespace GameEngine
