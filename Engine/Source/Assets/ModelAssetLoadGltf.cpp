#include "ModelAssetLoadGltf.h"
#include "AssetSourceScope.h"
#include "Assets/ModelAsset.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetDecodeInputFiles.h"
#include "Assets/AssetLoadStep.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AuthoredLodImport.h"
#include "Assets/FbxLoaderOptions.h"
#include "Assets/ModelExtras.h"
#include "Assets/Textures/TextureMimeType.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Core/Engine.h"
#include "GltfAccessorUnpack.h"
#include "GltfAllocationBudget.h"
#include "GltfAxisConversion.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "ModelAxisConversion.h"
#include "ModelImageReference.h"
#include "SkinBindRebase.h"
#include "SparseMorphTarget.h"
#include "SubmeshElementLimits.h"
#include "UndrivenMorphDefaults.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"
#include "Types/JsonStringText.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "Types/Utf16Text.h"

#include "ECSModules/Rendering/SkeletonStore.h"

#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <any>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#if defined(GE_HAVE_CGLTF)
  #include <cgltf.h>
#endif

namespace GameEngine {

using ModelImport::ImageTextureRef;

static void AssignEmbeddedTextureRefs(ImportedMaterialData& mat, const Vector<EmbeddedImage>& images,
                                       int albedoIdx, int normalIdx, int metalRoughIdx, int emissiveIdx,
                                       int occlusionIdx)
{
    if (albedoIdx >= 0)
        mat.DiffuseTexture = ImageTextureRef(images, albedoIdx);
    if (normalIdx >= 0)
        mat.NormalTexture = ImageTextureRef(images, normalIdx);
    if (metalRoughIdx >= 0)
        mat.SpecularTexture = ImageTextureRef(images, metalRoughIdx);
    if (emissiveIdx >= 0)
        mat.EmissiveTexture = ImageTextureRef(images, emissiveIdx);
    // Occlusion reads the image's R channel, so a file that packs occlusion, roughness and
    // metalness into one image (ORM) names that image here and for metal-roughness.
    if (occlusionIdx >= 0)
        mat.OcclusionTexture = ImageTextureRef(images, occlusionIdx);
}

// Merge static (non-skinned) primitives that share the same MaterialIndex into
// a single Mesh, transforming each source primitive's vertices by its
// SourceNodeTransform so the result is in model-local space. This replaces
// many tiny draws with one larger draw per material — critical for assets
// like architectural / city dumps with thousands of primitives sharing a
// small material set.
//
// Skinned meshes are kept untouched (they animate via the bone hierarchy).
// Caller must gate this on "model has no animations" — otherwise non-skinned
// meshes with SourceNodeIndex >= 0 follow their nodes through node carriers and
// merging would freeze them in place.
//
// Below kMergeMinPrimitives we don't attempt merging (small models gain
// nothing and lose per-primitive picking granularity). Above that, we still
// require the merge to halve the draw count (kMergeMinReductionFactor) —
// otherwise the per-primitive material variation is too high for merging
// to pay off.
static constexpr size_t kMergeMinPrimitives = 32;
static constexpr size_t kMergeMinReductionFactor = 2;

void MergeStaticPrimitivesByMaterial(Vector<Mesh>& meshes, std::string_view modelName, size_t maxMergedVertices)
{
    if (meshes.size() < kMergeMinPrimitives)
        return;

    // Partition: skinned stays untouched; non-skinned is candidate for merging.
    Vector<Mesh> skinned;
    Vector<Mesh> staticMeshes;
    skinned.reserve(meshes.size());
    staticMeshes.reserve(meshes.size());
    for (auto& m : meshes)
    {
        // Authored / own-vertex LOD chains stay untouched alongside skinned/
        // morph/non-triangle meshes: the merge concatenates only LOD0 geometry,
        // so merging such a submesh would silently drop its
        // ExtraLODVertices/ExtraLODs chain. A mesh drawn by several nodes stays
        // too: merging bakes one placement into the vertices.
        if (m.IsSkinned() || m.HasMorphTargets() || !m.ExtraPlacements.empty()
            || m.PrimitiveTopology != MeshPrimitiveTopology::Triangles
            || m.HasAuthoredLODs() || m.HasOwnVertexLODs())
            skinned.push_back(std::move(m));
        else
            staticMeshes.push_back(std::move(m));
    }
    meshes.clear();

    if (staticMeshes.size() < kMergeMinPrimitives)
    {
        // Below threshold; restore originals and bail.
        for (auto& m : skinned)       meshes.push_back(std::move(m));
        for (auto& m : staticMeshes)  meshes.push_back(std::move(m));
        return;
    }

    // Group by MaterialIndex. Bail if the win is small (>2x reduction required).
    FlatMap<uint32, Vector<size_t>> byMat;
    for (size_t i = 0; i < staticMeshes.size(); ++i)
        byMat.GetOrInsert(staticMeshes[i].MaterialIndex).push_back(i);

    if (staticMeshes.size() <= kMergeMinReductionFactor * byMat.Size())
    {
        for (auto& m : skinned)       meshes.push_back(std::move(m));
        for (auto& m : staticMeshes)  meshes.push_back(std::move(m));
        return;
    }

    Vector<Mesh> merged;
    merged.reserve(byMat.Size() + skinned.size());

    size_t totalSrcVerts = 0;
    size_t totalSrcIndices = 0;
    for (const auto& m : staticMeshes)
    {
        totalSrcVerts += m.Vertices.size();
        totalSrcIndices += m.Indices.size();
    }

    // FlatMap iterates by ascending MaterialIndex: a stable output order.
    for (const auto& [matIdx, group] : byMat)
    {
        if (group.empty())
            continue;

        // Single-primitive group: pass through unchanged.
        if (group.size() == 1)
        {
            merged.push_back(std::move(staticMeshes[group[0]]));
            continue;
        }

        Mesh out;
        out.Name = "merged_mat_" + std::to_string(matIdx);
        out.MaterialIndex = matIdx;
        out.SourceNodeIndex = -1;
        // Identity SourceNodeTransform (default).
        out.MinBounds[0] = out.MinBounds[1] = out.MinBounds[2] = std::numeric_limits<float>::max();
        out.MaxBounds[0] = out.MaxBounds[1] = out.MaxBounds[2] = std::numeric_limits<float>::lowest();

        size_t outVertCount = 0;
        size_t outIndexCount = 0;
        bool outHasColor0 = false;
        bool outHasTexCoords1 = false;
        size_t outExtraUvCount = 0;
        for (size_t gi : group)
        {
            outVertCount += staticMeshes[gi].Vertices.size();
            outIndexCount += staticMeshes[gi].Indices.size();
            outHasColor0 = outHasColor0 || staticMeshes[gi].HasColor0();
            outHasTexCoords1 = outHasTexCoords1 || staticMeshes[gi].HasTexCoords1();
            outExtraUvCount = std::max(outExtraUvCount, staticMeshes[gi].ExtraTexCoords.size());
        }

        // The merged indices are each source index plus the vertices merged before it: past
        // maxMergedVertices they would not fit, so the group's primitives stay separate.
        if (outVertCount > maxMergedVertices)
        {
            Logger::Log::Warning("glTF '{}': the {} static primitives of material {} are not merged: they hold {} "
                                 "vertices, past the {} one merged mesh can index; they import as separate meshes.",
                                 modelName, group.size(), matIdx, outVertCount, maxMergedVertices);
            for (size_t gi : group)
                merged.push_back(std::move(staticMeshes[gi]));
            continue;
        }
        out.Vertices.reserve(outVertCount);
        out.Indices.reserve(outIndexCount);
        if (outHasColor0)
            out.Color0.reserve(outVertCount * 4u);
        if (outHasTexCoords1)
            out.TexCoords1.reserve(outVertCount * 2u);
        if (outExtraUvCount > 0)
        {
            out.ExtraTexCoords.resize(outExtraUvCount);
            for (auto& uvSet : out.ExtraTexCoords)
                uvSet.reserve(outVertCount * 2u);
        }

        for (size_t gi : group)
        {
            Mesh& src = staticMeshes[gi];
            const uint32 vertexBase = static_cast<uint32>(out.Vertices.size());
            const bool srcHasColor0 = src.HasColor0();
            const bool srcHasTexCoords1 = src.HasTexCoords1();

            // Build transforms. SourceNodeTransform is column-major.
            const glm::mat4 M = glm::make_mat4(src.SourceNodeTransform);
            const glm::mat3 R(M);
            const glm::mat3 Rit = glm::transpose(glm::inverse(R));
            const float det = glm::determinant(R);
            const bool flipWinding = (det < 0.0f);

            const bool isIdentity =
                src.SourceNodeTransform[0]  == 1.0f && src.SourceNodeTransform[1]  == 0.0f &&
                src.SourceNodeTransform[2]  == 0.0f && src.SourceNodeTransform[3]  == 0.0f &&
                src.SourceNodeTransform[4]  == 0.0f && src.SourceNodeTransform[5]  == 1.0f &&
                src.SourceNodeTransform[6]  == 0.0f && src.SourceNodeTransform[7]  == 0.0f &&
                src.SourceNodeTransform[8]  == 0.0f && src.SourceNodeTransform[9]  == 0.0f &&
                src.SourceNodeTransform[10] == 1.0f && src.SourceNodeTransform[11] == 0.0f &&
                src.SourceNodeTransform[12] == 0.0f && src.SourceNodeTransform[13] == 0.0f &&
                src.SourceNodeTransform[14] == 0.0f && src.SourceNodeTransform[15] == 1.0f;

            for (size_t svi = 0; svi < src.Vertices.size(); ++svi)
            {
                const Vertex& sv = src.Vertices[svi];
                Vertex dv = sv;
                if (!isIdentity)
                {
                    const glm::vec4 p(sv.Position[0], sv.Position[1], sv.Position[2], 1.0f);
                    const glm::vec4 pT = M * p;
                    dv.Position[0] = pT.x;
                    dv.Position[1] = pT.y;
                    dv.Position[2] = pT.z;

                    const glm::vec3 n(sv.Normal[0], sv.Normal[1], sv.Normal[2]);
                    const glm::vec3 nT = Rit * n;
                    const float nLen = std::sqrt(nT.x * nT.x + nT.y * nT.y + nT.z * nT.z);
                    if (nLen > 1e-8f)
                    {
                        const float inv = 1.0f / nLen;
                        dv.Normal[0] = nT.x * inv;
                        dv.Normal[1] = nT.y * inv;
                        dv.Normal[2] = nT.z * inv;
                    }

                    const glm::vec3 t(sv.Tangent[0], sv.Tangent[1], sv.Tangent[2]);
                    const float tLen2 = t.x * t.x + t.y * t.y + t.z * t.z;
                    if (tLen2 > 1e-12f)
                    {
                        const glm::vec3 tT = R * t;
                        const float tLen = std::sqrt(tT.x * tT.x + tT.y * tT.y + tT.z * tT.z);
                        if (tLen > 1e-8f)
                        {
                            const float inv = 1.0f / tLen;
                            dv.Tangent[0] = tT.x * inv;
                            dv.Tangent[1] = tT.y * inv;
                            dv.Tangent[2] = tT.z * inv;
                        }
                    }

                    // Tangent.w is bitangent handedness. A mirrored transform
                    // (det(R) < 0) flips the cross-product orientation, so flip
                    // the stored handedness too to keep `cross(N, T) * w`
                    // pointing in the same physical direction.
                    dv.Tangent[3] = flipWinding ? -sv.Tangent[3] : sv.Tangent[3];
                }

                for (int c = 0; c < 3; ++c)
                {
                    out.MinBounds[c] = std::min(out.MinBounds[c], dv.Position[c]);
                    out.MaxBounds[c] = std::max(out.MaxBounds[c], dv.Position[c]);
                }
                out.Vertices.push_back(dv);
                if (outHasColor0)
                {
                    if (srcHasColor0)
                    {
                        const float* rgba = src.Color0.data() + svi * 4u;
                        out.Color0.insert(out.Color0.end(), rgba, rgba + 4u);
                    }
                    else
                    {
                        out.Color0.insert(out.Color0.end(), {1.0f, 1.0f, 1.0f, 1.0f});
                    }
                }
                if (outHasTexCoords1)
                {
                    if (srcHasTexCoords1)
                    {
                        const float* uv = src.TexCoords1.data() + svi * 2u;
                        out.TexCoords1.insert(out.TexCoords1.end(), uv, uv + 2u);
                    }
                    else
                    {
                        out.TexCoords1.insert(out.TexCoords1.end(), {0.0f, 0.0f});
                    }
                }
                for (size_t uvi = 0; uvi < outExtraUvCount; ++uvi)
                {
                    if (uvi < src.ExtraTexCoords.size()
                        && src.ExtraTexCoords[uvi].size() == src.Vertices.size() * 2u)
                    {
                        const float* uv = src.ExtraTexCoords[uvi].data() + svi * 2u;
                        out.ExtraTexCoords[uvi].insert(out.ExtraTexCoords[uvi].end(), uv, uv + 2u);
                    }
                    else
                    {
                        out.ExtraTexCoords[uvi].insert(out.ExtraTexCoords[uvi].end(), {0.0f, 0.0f});
                    }
                }
            }

            // Indices: rebase + optional winding flip.
            const size_t triCount = src.Indices.size() / 3;
            for (size_t ti = 0; ti < triCount; ++ti)
            {
                const uint32 i0 = src.Indices[ti * 3 + 0] + vertexBase;
                const uint32 i1 = src.Indices[ti * 3 + 1] + vertexBase;
                const uint32 i2 = src.Indices[ti * 3 + 2] + vertexBase;
                if (flipWinding)
                {
                    out.Indices.push_back(i0);
                    out.Indices.push_back(i2);
                    out.Indices.push_back(i1);
                }
                else
                {
                    out.Indices.push_back(i0);
                    out.Indices.push_back(i1);
                    out.Indices.push_back(i2);
                }
            }

            // Free the source primitive's geometry now that it's been copied
            // into `out`. Keeps peak RAM at ~1x rather than ~2x the merged
            // output during the merge pass.
            Vector<Vertex>().swap(src.Vertices);
            Vector<uint32>().swap(src.Indices);
            Vector<float>().swap(src.Color0);
            Vector<float>().swap(src.TexCoords1);
            Vector<Vector<float>>().swap(src.ExtraTexCoords);
            Vector<uint16>().swap(src.Joints0);
            Vector<float>().swap(src.Weights0);
            Vector<uint16>().swap(src.Joints1);
            Vector<float>().swap(src.Weights1);
        }

        merged.push_back(std::move(out));
    }

    Logger::Log::Info(
        "[ModelLoad] Merged {} static primitives into {} per-material draws ({} verts, {} indices)",
        staticMeshes.size(),
        merged.size(),
        totalSrcVerts,
        totalSrcIndices);

    // Reassemble: skinned first (so any skeleton-bound rendering stays adjacent
    // for cache locality), then merged static groups.
    meshes.reserve(skinned.size() + merged.size());
    for (auto& m : skinned) meshes.push_back(std::move(m));
    for (auto& m : merged)  meshes.push_back(std::move(m));
}

std::string DecodeUriPercentEscapes(std::string_view uri)
{
    std::string decoded;
    decoded.reserve(uri.size());
    for (size_t at = 0; at < uri.size(); ++at) {
        const std::optional<uint64_t> byte =
            uri[at] == '%' && at + 2 < uri.size() ? ParseUnsigned(uri.substr(at + 1, 2), 16) : std::nullopt;
        if (byte) {
            decoded += static_cast<char>(*byte);
            at += 2;
            continue;
        }
        decoded += uri[at];
    }
    return decoded;
}

#if defined(GE_HAVE_CGLTF)
namespace {
// The text of `fullPath` up to its last '/' or '\', then `uri` with its percent escapes decoded. cgltf_load_buffers
// makes the path of a buffer file so from the URI as the JSON spells it, also for a URI with a leading slash.
std::string BufferPathBeside(std::string_view uri, const std::string& fullPath)
{
    const size_t lastSeparator = fullPath.find_last_of("/\\");
    const std::string directory = lastSeparator == std::string::npos ? "" : fullPath.substr(0, lastSeparator + 1);
    return directory + DecodeUriPercentEscapes(uri);
}
} // namespace

std::optional<std::string> ExternalGltfBufferPath(const cgltf_buffer& buffer, const std::string& fullPath)
{
    if (fullPath.empty() || !buffer.uri || IsDataUri(buffer.uri) || std::strstr(buffer.uri, "://"))
        return std::string();
    // cgltf keeps the URI as the JSON spells it: its JSON escapes are decoded first, then its percent escapes.
    const std::optional<std::string> uri = GltfUriText(buffer.uri);
    if (!uri)
        return std::nullopt;
    if (IsDataUri(*uri) || uri->find("://") != std::string::npos)
        return std::string();
    return BufferPathBeside(*uri, fullPath);
}

namespace {
// The key of the buffer file at the UTF-8 path `utf8`, as the file system spells it.
std::filesystem::path ExternalBufferKey(std::string_view utf8)
{
    return FileSystem::PathAsOnDisk(PathFromUtf8(utf8)).lexically_normal();
}
} // namespace

// The path by which a load's step names the buffer file at the UTF-8 path `utf8` (ModelAsset::NextLoadStep), and
// by which its decode finds the bytes: the spelling, made lexically normal, so the step reads no file.
std::filesystem::path NamedBufferPath(std::string_view utf8)
{
    return PathFromUtf8(utf8).lexically_normal();
}

namespace {

using ExternalBufferSizes = FlatMap<std::filesystem::path, cgltf_size>;

ExternalBufferSizes DeclaredExternalBufferSizes(const cgltf_data& document, const std::string& fullPath)
{
    ExternalBufferSizes sizes;
    for (cgltf_size index = 0; index < document.buffers_count; ++index) {
        const auto& buffer = document.buffers[index];
        const std::optional<std::string> file = ExternalGltfBufferPath(buffer, fullPath);
        if (!file || file->empty())
            continue;
        auto& size = sizes.GetOrInsert(ExternalBufferKey(*file));
        size = std::max(size, buffer.size);
    }
    return sizes;
}

// The file each external buffer names (ExternalGltfBufferPath), by the key of the path that cgltf_load_buffers asks
// for: cgltf decodes the URI's percent escapes but not its JSON escapes.
FlatMap<std::filesystem::path, std::string> BufferFilesByCgltfPath(const cgltf_data& document,
                                                                   const std::string& fullPath)
{
    FlatMap<std::filesystem::path, std::string> files;
    for (cgltf_size index = 0; index < document.buffers_count; ++index) {
        const auto& buffer = document.buffers[index];
        std::optional<std::string> file = ExternalGltfBufferPath(buffer, fullPath);
        if (file && !file->empty())
            files.GetOrInsert(ExternalBufferKey(BufferPathBeside(buffer.uri, fullPath))) = std::move(*file);
    }
    return files;
}

struct GltfBufferReadContext
{
    GltfExternalBufferStorage& Backing;
    ExternalBufferSizes Sizes;
    FlatMap<std::filesystem::path, std::string> FileOfCgltfPath;
};

// Gives cgltf each external buffer at its declared byteLength, from the largest declared prefix of its file, the only
// part read. Inside an asset decode the document views the bytes its load's steps read in place: every document the
// decode opens closes before it returns. Elsewhere the prefix is read through the shared-open path (FileSystem/SharedFileRead.h).
cgltf_result CgltfReadFileShared(const cgltf_memory_options* /*memoryOptions*/,
                                 const cgltf_file_options* fileOptions,
                                 const char* path, cgltf_size* size, void** data)
{
    if (!fileOptions || !fileOptions->user_data || !path || !size || !data)
        return cgltf_result_invalid_options;

    try {
        auto& context = *static_cast<GltfBufferReadContext*>(fileOptions->user_data);
        const std::string* named = context.FileOfCgltfPath.Find(ExternalBufferKey(path));
        if (!named)
            return cgltf_result_file_not_found;
        const auto key = ExternalBufferKey(*named);
        const ByteBuffer* file = nullptr;
        if (const auto owned = context.Backing.find(key); owned != context.Backing.end()) {
            file = &owned->second;
        } else {
            const cgltf_size* declared = context.Sizes.Find(key);
            if (!declared)
                return cgltf_result_file_not_found;
            ByteBuffer storage;
            file = ReadAssetDecodeInputFile({NamedBufferPath(*named), *declared}, storage);
            if (!file)
                return cgltf_result_file_not_found;
            if (file->Size() < *declared)
                return cgltf_result_data_too_short;
            if (file == &storage)
                file = &context.Backing.emplace(key, std::move(storage)).first->second;
        }
        if (file->Size() < *size)
            return cgltf_result_data_too_short;
        // The cgltf boundary: a buffer's data is a void*, but neither cgltf nor the loader writes
        // through it.
        *data = const_cast<uint8*>(file->Data());
        return cgltf_result_success;
    } catch (const std::bad_alloc&) {
        return cgltf_result_out_of_memory;
    }
}

} // namespace

// ModelImport::FindTrackedImage for a load step: the GUID that the engine's registry holds at the path as spelled. An image
// the decode registers was read for it too, and the decode does not use those bytes.
GUID FindTrackedGltfImageWithoutDisk(const std::filesystem::path& imagePath)
{
    AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();
    return assetManager ? assetManager->GetRegistry().FindRegisteredGuid(imagePath) : GUID::Null();
}

namespace {

// The bytes of the external image file at `imagePath` for the next image LoadGLTF adds to
// `images`. The first image that names a file takes its bytes (TakeAssetDecodeInputFile), so a
// decode holds one copy of them; a later image that names the same file copies that image's.
// `firstImageOfFile` maps each file taken, by its generic path, to the image that took it.
bool TakeExternalGltfImage(const std::filesystem::path& imagePath, const Vector<EmbeddedImage>& images,
                           FastHashMap<String, size_t>& firstImageOfFile, ByteBuffer& bytes)
{
    String file = PathToUtf8(imagePath);
    if (const auto first = firstImageOfFile.find(file); first != firstImageOfFile.end()) {
        bytes = ByteBuffer::CopyOf(images[first->second].Data);
        return true;
    }
    if (!TakeAssetDecodeInputFile({imagePath, std::nullopt}, bytes))
        return false;
    firstImageOfFile.emplace(std::move(file), images.size());
    return true;
}

void CgltfReleaseSharedFile(const cgltf_memory_options*, const cgltf_file_options*, void*)
{
    // cgltf releases each buffer separately; their shared backing belongs to GltfDocumentRelease.
}

// Extensions the engine implements: a file may list them in extensionsRequired
// and still load as authored, and an import does not report them as ignored.
// KHR_materials_emissive_strength: LoadGLTF multiplies the emission by it.
// KHR_mesh_quantization: every accessor is read through cgltf's typed readers,
// which convert each component type the extension allows. MSFT_lod: LoadGLTF
// assembles the authored LOD chains. The material extensions below: ReadMaterialExtensions reads
// their factors, and a texture without a slot in the engine's material is reported in one line for the model.
// KHR_texture_transform: TextureViewTransform reads each slot's tiling, offset and rotation.
constexpr std::array<std::string_view, 12> kImplementedGltfExtensions = {
    "KHR_materials_anisotropy",
    "KHR_materials_clearcoat",
    "KHR_materials_emissive_strength",
    "KHR_materials_ior",
    "KHR_materials_iridescence",
    "KHR_materials_sheen",
    "KHR_materials_specular",
    "KHR_materials_transmission",
    "KHR_materials_volume",
    "KHR_mesh_quantization",
    "KHR_texture_transform",
    "MSFT_lod",
};

std::string_view CgltfResultName(cgltf_result result)
{
    switch (result) {
        case cgltf_result_success: return "success";
        case cgltf_result_data_too_short: return "data_too_short";
        case cgltf_result_unknown_format: return "unknown_format";
        case cgltf_result_invalid_json: return "invalid_json";
        case cgltf_result_invalid_gltf: return "invalid_gltf";
        case cgltf_result_invalid_options: return "invalid_options";
        case cgltf_result_file_not_found: return "file_not_found";
        case cgltf_result_io_error: return "io_error";
        case cgltf_result_out_of_memory: return "out_of_memory";
        case cgltf_result_legacy_gltf: return "legacy_gltf";
        case cgltf_result_max_enum: break;
    }
    return "an unknown result";
}

// The names among the `count` extension names at `extensions` that
// kImplementedGltfExtensions lacks, comma separated; empty when the engine
// implements every one.
std::string UnimplementedExtensions(char* const* extensions, cgltf_size count)
{
    std::string names;
    for (cgltf_size i = 0; i < count; ++i) {
        const std::string_view name = extensions[i];
        if (std::find(kImplementedGltfExtensions.begin(), kImplementedGltfExtensions.end(), name) !=
            kImplementedGltfExtensions.end())
            continue;
        if (!names.empty())
            names += ", ";
        names += name;
    }
    return names;
}

// Lists, once per model import, the extensions a file uses without requiring
// that the engine ignores; the file loads without what they add.
void ReportIgnoredGltfExtensions(const cgltf_data& document, const std::filesystem::path& path)
{
    const std::string ignored = UnimplementedExtensions(document.extensions_used, document.extensions_used_count);
    if (!ignored.empty())
        Logger::Log::Info("glTF '{}' uses extensions this engine ignores: {}; it loads without what they add.",
                          PathToUtf8(path), ignored);
}

Mathematics::Vector3 ColorOf(const cgltf_float (&color)[3])
{
    return {color[0], color[1], color[2]};
}

// Copies the factors of the material extensions the engine's material has properties for.
void ReadMaterialExtensions(const cgltf_material& material, ImportedMaterialData& out)
{
    if (material.has_clearcoat)
        out.ClearCoat = ImportedClearCoat{material.clearcoat.clearcoat_factor,
                                          material.clearcoat.clearcoat_roughness_factor};
    if (material.has_sheen)
        out.Sheen = ImportedSheen{ColorOf(material.sheen.sheen_color_factor), material.sheen.sheen_roughness_factor};
    if (material.has_transmission)
        out.Transmission = material.transmission.transmission_factor;
    if (material.has_volume)
    {
        // cgltf stores the specification's infinite default distance as FLT_MAX.
        const float distance = material.volume.attenuation_distance;
        out.Volume = ImportedVolume{material.volume.thickness_factor, ColorOf(material.volume.attenuation_color),
                                    distance >= std::numeric_limits<float>::max()
                                        ? std::numeric_limits<float>::infinity()
                                        : distance};
    }
    if (material.has_ior)
        out.Ior = material.ior.ior;
    if (material.has_specular)
        out.Specular = ImportedSpecular{material.specular.specular_factor,
                                        ColorOf(material.specular.specular_color_factor)};
    if (material.has_anisotropy)
        out.Anisotropy = ImportedAnisotropy{material.anisotropy.anisotropy_strength,
                                            material.anisotropy.anisotropy_rotation};
    if (material.has_iridescence)
        out.Iridescence = ImportedIridescence{material.iridescence.iridescence_factor,
                                              material.iridescence.iridescence_ior,
                                              material.iridescence.iridescence_thickness_max};
}

void AppendTextureName(std::string& names, const cgltf_texture_view& view, std::string_view name)
{
    if (!view.texture)
        return;
    if (!names.empty())
        names += ", ";
    names += name;
}

// The textures of `material`'s read extensions that have no slot in the engine's material, comma
// separated; empty when there is none.
std::string UnslottedExtensionTextures(const cgltf_material& material)
{
    std::string names;
    if (material.has_clearcoat)
    {
        AppendTextureName(names, material.clearcoat.clearcoat_texture, "clearcoatTexture");
        AppendTextureName(names, material.clearcoat.clearcoat_roughness_texture, "clearcoatRoughnessTexture");
    }
    if (material.has_sheen)
    {
        AppendTextureName(names, material.sheen.sheen_color_texture, "sheenColorTexture");
        AppendTextureName(names, material.sheen.sheen_roughness_texture, "sheenRoughnessTexture");
    }
    if (material.has_transmission)
        AppendTextureName(names, material.transmission.transmission_texture, "transmissionTexture");
    if (material.has_volume)
        AppendTextureName(names, material.volume.thickness_texture, "thicknessTexture");
    if (material.has_specular)
    {
        AppendTextureName(names, material.specular.specular_texture, "specularTexture");
        AppendTextureName(names, material.specular.specular_color_texture, "specularColorTexture");
    }
    if (material.has_anisotropy)
        AppendTextureName(names, material.anisotropy.anisotropy_texture, "anisotropyTexture");
    if (material.has_iridescence)
    {
        AppendTextureName(names, material.iridescence.iridescence_texture, "iridescenceTexture");
        AppendTextureName(names, material.iridescence.iridescence_thickness_texture, "iridescenceThicknessTexture");
    }
    return names;
}

// The UV transform of `view` in ImportedMaterialData's rows (u' = a u + b v + c, v' = d u + e v + f);
// identity when the view has no KHR_texture_transform. glTF composes offset, rotation and scale about the
// top left UV origin, where the loader leaves TEXCOORD_0, so the transform applies as the file states it.
// The rotation sign is that of the Khronos sample renderer and Blender; the extension's GLSL has the opposite.
std::array<float, 8> TextureViewTransform(const cgltf_texture_view& view)
{
    std::array<float, 8> st{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    if (!view.texture || !view.has_transform)
        return st;
    const cgltf_texture_transform& transform = view.transform;
    st[0] = transform.scale[0];
    st[2] = transform.offset[0];
    st[5] = transform.scale[1];
    st[6] = transform.offset[1];
    if (transform.rotation != 0.0f)
    {
        const float cosine = std::cos(transform.rotation);
        const float sine = std::sin(transform.rotation);
        st[0] = transform.scale[0] * cosine;
        st[1] = transform.scale[1] * sine;
        st[4] = -transform.scale[0] * sine;
        st[5] = transform.scale[1] * cosine;
    }
    return st;
}

// Appends `name` and its UV set to `names` when `view` reads a UV set other than TEXCOORD_0, the only
// one the loader reads. A KHR_texture_transform texCoord replaces the view's own.
void AppendOtherUvSet(std::string& names, const cgltf_texture_view& view, std::string_view name)
{
    if (!view.texture)
        return;
    const cgltf_int set =
        view.has_transform && view.transform.has_texcoord ? view.transform.texcoord : view.texcoord;
    if (set == 0)
        return;
    if (!names.empty())
        names += ", ";
    names += std::format("{} (TEXCOORD_{})", name, set);
}

// glTF bounds a buffer view's byteStride to 4 to 252 bytes in steps of 4.
constexpr cgltf_size kMinimumByteStride = 4;
constexpr cgltf_size kMaximumByteStride = 252;
constexpr cgltf_size kByteStrideStep = 4;

// True when offset + stride * (count - 1) + elementSize, the extent cgltf_validate compares with a
// buffer view in size_t arithmetic, is larger than a size_t holds, so that the comparison wraps.
bool ExtentWraps(cgltf_size offset, cgltf_size stride, cgltf_size count, cgltf_size elementSize)
{
    if (count == 0)
        return false;
    constexpr cgltf_size kLargest = std::numeric_limits<cgltf_size>::max();
    if (elementSize > kLargest - offset)
        return true;
    return stride != 0 && count - 1 > (kLargest - offset - elementSize) / stride;
}

// cgltf_validate checks no byteStride; its extent checks wrap, so an accessor whose extent passes the
// size of a size_t compares as a small one and passes; and its accessor loop scans each sparse block's
// indices from the loaded buffer before its buffer view loop checks that each view fits its buffer.
// The first buffer view with a byteStride outside the glTF range or running past its buffer, or
// accessor whose dense or sparse extent wraps, described for a refusal; empty when none is.
std::string StrideOrExtentOutOfRange(const cgltf_data& document)
{
    for (cgltf_size i = 0; i < document.buffer_views_count; ++i)
    {
        const cgltf_buffer_view& view = document.buffer_views[i];
        const cgltf_size stride = view.stride;
        if (stride != 0 && (stride < kMinimumByteStride || stride > kMaximumByteStride || stride % kByteStrideStep != 0))
            return "buffer view " + std::to_string(i) + " has byteStride " + std::to_string(stride) +
                   "; glTF allows 4 to 252 in steps of 4";
        const cgltf_buffer* buffer = view.buffer;
        if (buffer && (view.size > buffer->size || view.offset > buffer->size - view.size))
            return "buffer view " + std::to_string(i) + " holds " + std::to_string(view.size) + " bytes from byte " +
                   std::to_string(view.offset) + ", past the " + std::to_string(buffer->size) + " bytes of buffer " +
                   std::to_string(buffer - document.buffers);
    }
    for (cgltf_size i = 0; i < document.accessors_count; ++i)
    {
        const cgltf_accessor& accessor = document.accessors[i];
        const cgltf_size elementSize = cgltf_calc_size(accessor.type, accessor.component_type);
        if (accessor.buffer_view && ExtentWraps(accessor.offset, accessor.stride, accessor.count, elementSize))
            return "accessor " + std::to_string(i) + " declares " + std::to_string(accessor.count) + " elements " +
                   std::to_string(accessor.stride) + " bytes apart, more bytes than a buffer can hold";
        if (!accessor.is_sparse)
            continue;
        const cgltf_accessor_sparse& sparse = accessor.sparse;
        const cgltf_size indexSize = cgltf_component_size(sparse.indices_component_type);
        if (ExtentWraps(sparse.indices_byte_offset, indexSize, sparse.count, indexSize) ||
            ExtentWraps(sparse.values_byte_offset, elementSize, sparse.count, elementSize))
            return "accessor " + std::to_string(i) + " declares a sparse block of " + std::to_string(sparse.count) +
                   " entries, more bytes than a buffer can hold";
    }
    return {};
}

// A buffer view bounds its accessor's count by the bytes the file holds. An accessor without one reads
// zeros, or a sparse block's values over zeros, for whatever count it declares, and LoadGLTF and the
// clip path size their arrays by that count. Such an accessor holds no more elements than the HLOD
// cache allows a submesh (kMaxVerticesPerSubmesh and kMaxIndicesPerSubmesh): 2^27
// when primitives read it only as their indices, 2^26 otherwise.
constexpr cgltf_size kMaxElementsWithoutABufferView = cgltf_size{kMaxVerticesPerSubmesh};
constexpr cgltf_size kMaxIndicesWithoutABufferView = cgltf_size{kMaxIndicesPerSubmesh};

// The first accessor without a buffer view whose count is past its limit above, described for a
// refusal; empty when none is. An accessor that a primitive or morph target also reads as an attribute
// takes the smaller limit, because its count then sizes a mesh's vertices.
std::string AccessorWithoutABufferViewPastItsLimit(const cgltf_data& document)
{
    Vector<uint8> readAsIndices(document.accessors_count, 0u);
    Vector<uint8> readAsAttribute(document.accessors_count, 0u);
    for (cgltf_size meshIndex = 0; meshIndex < document.meshes_count; ++meshIndex)
    {
        const cgltf_mesh& mesh = document.meshes[meshIndex];
        for (cgltf_size primitiveIndex = 0; primitiveIndex < mesh.primitives_count; ++primitiveIndex)
        {
            const cgltf_primitive& primitive = mesh.primitives[primitiveIndex];
            if (primitive.indices)
                readAsIndices[primitive.indices - document.accessors] = 1u;
            for (cgltf_size attributeIndex = 0; attributeIndex < primitive.attributes_count; ++attributeIndex)
            {
                if (primitive.attributes[attributeIndex].data)
                    readAsAttribute[primitive.attributes[attributeIndex].data - document.accessors] = 1u;
            }
            for (cgltf_size targetIndex = 0; targetIndex < primitive.targets_count; ++targetIndex)
            {
                const cgltf_morph_target& target = primitive.targets[targetIndex];
                for (cgltf_size attributeIndex = 0; attributeIndex < target.attributes_count; ++attributeIndex)
                {
                    if (target.attributes[attributeIndex].data)
                        readAsAttribute[target.attributes[attributeIndex].data - document.accessors] = 1u;
                }
            }
        }
    }
    for (cgltf_size i = 0; i < document.accessors_count; ++i)
    {
        const bool onlyIndices = readAsIndices[i] && !readAsAttribute[i];
        const cgltf_size limit = onlyIndices ? kMaxIndicesWithoutABufferView : kMaxElementsWithoutABufferView;
        const cgltf_accessor& accessor = document.accessors[i];
        if (!accessor.buffer_view && accessor.count > limit)
            return "accessor " + std::to_string(i) + " declares " + std::to_string(accessor.count) +
                   " elements without a buffer view, past the limit of " + std::to_string(limit) +
                   (onlyIndices ? " for primitive indices" : " for an accessor that is not only primitive indices");
    }
    return {};
}

// cgltf_validate does not compare a skin's inverseBindMatrices accessor with its
// joints, and LoadGLTF reads one matrix per joint. The first skin that holds
// fewer matrices than joints, described for a refusal; empty when none does.
std::string SkinShortOfInverseBindMatrices(const cgltf_data& document)
{
    for (cgltf_size i = 0; i < document.skins_count; ++i) {
        const cgltf_skin& skin = document.skins[i];
        if (!skin.inverse_bind_matrices || skin.inverse_bind_matrices->count >= skin.joints_count)
            continue;
        return "skin " + std::to_string(i) + " has " + std::to_string(skin.joints_count) +
               " joints but its inverseBindMatrices accessor holds " +
               std::to_string(skin.inverse_bind_matrices->count) + " matrices";
    }
    return {};
}

// A Transform holds only an affine pose. The first node whose matrix has a bottom row other than
// 0, 0, 0, 1, described for a refusal; empty when every node matrix is affine.
std::string NodeMatrixNotAffine(const cgltf_data& document)
{
    for (cgltf_size i = 0; i < document.nodes_count; ++i) {
        const cgltf_node& node = document.nodes[i];
        const cgltf_float* m = node.matrix;
        if (!node.has_matrix || (m[3] == 0.0f && m[7] == 0.0f && m[11] == 0.0f && m[15] == 1.0f))
            continue;
        return std::format("node {} ('{}') has a matrix whose bottom row is ({}, {}, {}, {}), not (0, 0, 0, 1)", i,
                           node.name ? node.name : "", m[3], m[7], m[11], m[15]);
    }
    return {};
}

// The first node more than kMaxGltfNodeDepth levels below its scene root, described for a refusal;
// empty when every node is within the bound. A parent cycle never reaches a root, so it is refused
// here too. Each node's walk up stops at the first ancestor whose level is known, so the pass is
// linear in the node count.
std::string NodeDeeperThanItsLimit(const cgltf_data& document)
{
    std::vector<size_t> levels(document.nodes_count, 0); // 1 for a root; 0 while unknown
    std::vector<cgltf_size> unknownChain;
    for (cgltf_size i = 0; i < document.nodes_count; ++i) {
        unknownChain.clear();
        const cgltf_node* node = &document.nodes[i];
        while (node && levels[static_cast<size_t>(node - document.nodes)] == 0 &&
               unknownChain.size() <= kMaxGltfNodeDepth) {
            unknownChain.push_back(static_cast<cgltf_size>(node - document.nodes));
            node = node->parent;
        }
        size_t level = node ? levels[static_cast<size_t>(node - document.nodes)] : 0;
        if (level + unknownChain.size() > kMaxGltfNodeDepth) {
            const cgltf_node& deep = document.nodes[i];
            return "node " + std::to_string(i) + " ('" + (deep.name ? deep.name : "<unnamed>") +
                   "') is more than " + std::to_string(kMaxGltfNodeDepth) +
                   " levels below its scene root, or its parents form a cycle";
        }
        for (auto chained = unknownChain.rbegin(); chained != unknownChain.rend(); ++chained)
            levels[static_cast<size_t>(*chained)] = ++level;
    }
    return {};
}

// Every refusal of a glTF file is logged here, once, with the file and the reason; `refusal`, when set, keeps the
// reason for the caller.
void RefuseGltfFile(std::string* refusal, const std::filesystem::path& path, std::string_view reason)
{
    Logger::Log::Error("glTF '{}' is not loaded: {}", PathToUtf8(path), reason);
    if (refusal)
        *refusal = reason;
}

// Reads one VEC3 morph target attribute (POSITION, NORMAL or TANGENT deltas) into `deltas`, three
// floats per element in engine axes, through UnpackAccessorFloats, which applies a sparse block (where
// cgltf_accessor_read_float reads nothing) and reads zeros for an accessor with neither a buffer view
// nor a sparse block. Empty when read; otherwise the reason, for a refusal.
std::string UnpackMorphDeltas(const cgltf_accessor& accessor, const ModelImport::AxisConversion& conversion,
                              Vector<float>& deltas, GltfSparseScratch& sparseScratch)
{
    assert(accessor.type == cgltf_type_vec3);
    std::string problem = UnpackAccessorFloats(accessor, deltas, sparseScratch);
    if (!problem.empty())
        return problem;
    for (size_t i = 0; i < deltas.size(); i += 3u) {
        const ModelImport::Vec3 delta =
            ModelImport::ConvertVec3({deltas[i], deltas[i + 1u], deltas[i + 2u]}, conversion, 1.0f);
        deltas[i] = delta.x;
        deltas[i + 1u] = delta.y;
        deltas[i + 2u] = delta.z;
    }
    return {};
}

// Mesh `meshIndex` of the file as a refusal names it: "mesh 2", followed by " ('Body')" when the file
// names it.
std::string MeshInRefusal(size_t meshIndex, const char* meshName)
{
    std::string mesh = "mesh " + std::to_string(meshIndex);
    if (meshName && meshName[0])
        mesh += " ('" + std::string(meshName) + "')";
    return mesh;
}

// The start of a refusal naming the `attribute` accessor of morph target `targetIndex` of mesh
// `meshIndex`.
std::string MorphAttributeRefusal(size_t targetIndex, std::string_view targetName, size_t meshIndex,
                                  const char* meshName, std::string_view attribute)
{
    return "morph target " + std::to_string(targetIndex) + " ('" + std::string(targetName) + "') of " +
           MeshInRefusal(meshIndex, meshName) + " has a " + std::string(attribute) + " accessor ";
}

// The start of a refusal naming the accessor for `accessorRole` ("indices" or an attribute name such as
// "POSITION") of primitive `primitiveIndex` of mesh `meshIndex`.
std::string PrimitiveAccessorRefusal(size_t primitiveIndex, size_t meshIndex, const char* meshName,
                                     std::string_view accessorRole)
{
    return "primitive " + std::to_string(primitiveIndex) + " of " + MeshInRefusal(meshIndex, meshName) +
           " has an accessor for " + std::string(accessorRole) + " ";
}

// The glTF type LoadGLTF reads base attribute `attribute` as: VEC3 for POSITION and NORMAL, VEC2 for
// TEXCOORD_0, VEC4 for TANGENT and for every set of JOINTS_n and WEIGHTS_n, and for COLOR_0 its accessor's own
// type when that is VEC3 or VEC4 (the one base attribute with two legal types; VEC4 otherwise, which refuses it);
// cgltf_type_invalid for an attribute it does not read.
cgltf_type BaseAttributeType(const cgltf_attribute& attribute)
{
    switch (attribute.type) {
    case cgltf_attribute_type_position:
    case cgltf_attribute_type_normal:
        return cgltf_type_vec3;
    case cgltf_attribute_type_texcoord:
        return attribute.index == 0 ? cgltf_type_vec2 : cgltf_type_invalid;
    case cgltf_attribute_type_tangent:
        return attribute.index == 0 ? cgltf_type_vec4 : cgltf_type_invalid;
    case cgltf_attribute_type_joints:
    case cgltf_attribute_type_weights:
        return cgltf_type_vec4;
    case cgltf_attribute_type_color:
        if (attribute.index != 0)
            return cgltf_type_invalid;
        return attribute.data && attribute.data->type == cgltf_type_vec3 ? cgltf_type_vec3 : cgltf_type_vec4;
    default:
        return cgltf_type_invalid;
    }
}

// An index or attribute accessor has data when it has a buffer view or a sparse block; LoadGLTF skips
// one with neither (all zeros in glTF).
bool AccessorHasData(const cgltf_accessor* accessor)
{
    return accessor && (accessor->buffer_view || accessor->is_sparse);
}

} // namespace

String MorphTargetName(const cgltf_mesh& mesh, size_t targetIndex)
{
    const bool named = mesh.target_names && targetIndex < mesh.target_names_count && mesh.target_names[targetIndex];
    return named ? String(mesh.target_names[targetIndex]) : "morph_" + std::to_string(targetIndex);
}

namespace {

// The default weight of morph target `targetIndex` of `mesh` as `node` draws it (null: no node draws it): the
// node's weights entry when the node gives weights, else the mesh.weights entry, as glTF 2.0 orders them
// (Meshes, Morph Targets). 0 when the file gives none or a number that is not finite (a glTF number past a
// float's range).
float MorphTargetDefaultWeight(const cgltf_node* node, const cgltf_mesh& mesh, size_t targetIndex)
{
    float weight = 0.0f;
    if (node && node->weights)
        weight = targetIndex < node->weights_count ? node->weights[targetIndex] : 0.0f;
    else if (mesh.weights && targetIndex < mesh.weights_count)
        weight = mesh.weights[targetIndex];
    return std::isfinite(weight) ? weight : 0.0f;
}

// The nodes that draw one glTF mesh with the same default weights, in node order, and those weights.
struct MorphDefaultsGroup
{
    std::vector<float> Weights;
    std::vector<int32> Nodes;
};

// The nodes `nodes` that draw `mesh`, grouped by the default weights each draws it with, in the order of each
// group's first node; one group with no node and the mesh's weights when no node draws it. A mesh without
// morph targets has one group.
std::vector<MorphDefaultsGroup> GroupNodesByMorphDefaults(const cgltf_data& document, const cgltf_mesh& mesh,
                                                          const std::vector<int32>& nodes)
{
    size_t targetCount = 0;
    for (size_t primitiveIndex = 0; primitiveIndex < mesh.primitives_count; ++primitiveIndex)
        targetCount = std::max(targetCount, mesh.primitives[primitiveIndex].targets_count);
    const auto weightsOf = [&](const cgltf_node* node)
    {
        std::vector<float> weights(targetCount);
        for (size_t targetIndex = 0; targetIndex < targetCount; ++targetIndex)
            weights[targetIndex] = MorphTargetDefaultWeight(node, mesh, targetIndex);
        return weights;
    };
    std::vector<MorphDefaultsGroup> groups;
    if (nodes.empty())
    {
        groups.push_back({weightsOf(nullptr), {}});
        return groups;
    }
    FlatMap<std::vector<float>, size_t> groupOfWeights;
    for (const int32 node : nodes)
    {
        std::vector<float> weights = weightsOf(&document.nodes[static_cast<size_t>(node)]);
        size_t group = groups.size();
        if (const size_t* found = groupOfWeights.Find(weights))
            group = *found;
        else
        {
            groupOfWeights.InsertOrAssign(weights, group);
            groups.push_back({std::move(weights), {}});
        }
        groups[group].Nodes.push_back(node);
    }
    return groups;
}

// Places `mesh` on the nodes past the first of `nodes` (the first places the Mesh itself): one ExtraPlacement
// each, at its world matrix in `restWorld`.
void PlaceOnFurtherNodes(Mesh& mesh, const std::vector<int32>& nodes, const std::vector<glm::mat4>& restWorld)
{
    mesh.ExtraPlacements.clear();
    for (size_t placementIndex = 1; placementIndex < nodes.size(); ++placementIndex) {
        MeshPlacement& placement = mesh.ExtraPlacements.emplace_back();
        placement.SourceNodeIndex = nodes[placementIndex];
        // glm stores a matrix by columns, as SourceNodeTransform does.
        const glm::mat4& world = restWorld[static_cast<size_t>(nodes[placementIndex])];
        std::memcpy(placement.SourceNodeTransform, glm::value_ptr(world), sizeof(placement.SourceNodeTransform));
    }
}

// Every node that draws each mesh of `document`, in node order.
std::vector<std::vector<int32>> NodesDrawingEachMesh(const cgltf_data& document)
{
    std::vector<std::vector<int32>> nodesOfMesh(document.meshes_count);
    for (size_t nodeIndex = 0; nodeIndex < document.nodes_count; ++nodeIndex)
    {
        const cgltf_mesh* mesh = document.nodes[nodeIndex].mesh;
        if (mesh && mesh >= document.meshes && mesh < document.meshes + document.meshes_count)
            nodesOfMesh[static_cast<size_t>(mesh - document.meshes)].push_back(static_cast<int32>(nodeIndex));
    }
    return nodesOfMesh;
}

// 1 for each glTF mesh that the import leaves out: glTF draws a mesh only where a node uses it. A file in which no
// node uses a mesh keeps every mesh, at the origin of the model. `nodesOfMesh` is NodesDrawingEachMesh.
Vector<uint8> MeshesLeftOut(const std::vector<std::vector<int32>>& nodesOfMesh)
{
    Vector<uint8> leftOut(nodesOfMesh.size(), 0u);
    if (std::all_of(nodesOfMesh.begin(), nodesOfMesh.end(), [](const std::vector<int32>& nodes) { return nodes.empty(); }))
        return leftOut;
    for (size_t meshIndex = 0; meshIndex < nodesOfMesh.size(); ++meshIndex)
        leftOut[meshIndex] = nodesOfMesh[meshIndex].empty() ? 1u : 0u;
    return leftOut;
}

// One warning for each glTF mesh or node whose `weights` for the targets of `mesh` hold a number that is not
// finite. `owner` names the mesh or node in the warning: "mesh 'Face'" or "node 'Head'".
void ReportNonFiniteWeights(const std::filesystem::path& path, std::string_view owner, const cgltf_float* weights,
                            size_t weightCount, const cgltf_mesh& mesh)
{
    size_t count = 0;
    size_t first = 0;
    for (size_t targetIndex = 0; weights && targetIndex < weightCount; ++targetIndex)
    {
        if (std::isfinite(weights[targetIndex]))
            continue;
        first = count == 0 ? targetIndex : first;
        ++count;
    }
    if (count == 0)
        return;
    Logger::Log::Warning("glTF '{}': {} gives {} morph {} a default weight that is not a finite number; the "
                         "import uses 0. The first: '{}'.",
                         PathToUtf8(path), owner, count, count == 1 ? "target" : "targets",
                         MorphTargetName(mesh, first));
}

// The warnings of ReportNonFiniteWeights for glTF mesh `mesh` and for each node in `nodes` that draws it.
void ReportNonFiniteMorphDefaults(const std::filesystem::path& path, const cgltf_data& document,
                                  const cgltf_mesh& mesh, const std::vector<int32>& nodes)
{
    ReportNonFiniteWeights(path, std::format("mesh '{}'", mesh.name ? mesh.name : "<unnamed>"), mesh.weights,
                           mesh.weights_count, mesh);
    for (const int32 nodeIndex : nodes)
    {
        const cgltf_node& node = document.nodes[static_cast<size_t>(nodeIndex)];
        ReportNonFiniteWeights(path, std::format("node '{}'", node.name ? node.name : "<unnamed>"), node.weights,
                               node.weights_count, mesh);
    }
}

// Folded into a file's parse-options hash when nodes that draw one mesh with other default weights get copies of
// its meshes, so the cooked LODs and far forms of the shorter mesh list are not read for it.
constexpr uint8 kMorphDefaultsCopiesSalt = 3u;

// Folded into a file's parse-options hash when a node gives the targets past the driven ones of the mesh it places
// other defaults than the mesh does: the bake then makes another base shape under the same bake salt.
constexpr uint8 kNodeMorphDefaultsBakedSalt = 4u;

// Folded into a file's parse-options hash when the import leaves out a mesh that no node uses (MeshesLeftOut), so
// the cooked LODs and far forms of the longer mesh list are not read for it. Its value differs from every other salt
// of the glTF loader: the salts fold one after another, so two of one value are one key.
constexpr uint8 kMeshesLeftOutSalt = 6u;
static_assert(kMeshesLeftOutSalt != kUndrivenMorphDefaultsBakedSalt && kMeshesLeftOutSalt != kSkinBindsRebasedSalt &&
              kMeshesLeftOutSalt != kMorphDefaultsCopiesSalt && kMeshesLeftOutSalt != kNodeMorphDefaultsBakedSalt &&
              kMeshesLeftOutSalt != kSkinPlacedAtRestSalt);

// True when `nodeDefaults` and `meshDefaults` (one entry per target) differ at a target an entity does not drive.
bool DefaultsDifferPastTheDrivenTargets(const std::vector<float>& nodeDefaults, const std::vector<float>& meshDefaults)
{
    constexpr size_t kDriven = Components::MorphTargetWeights::kMaxWeights;
    return nodeDefaults.size() > kDriven &&
           !std::equal(nodeDefaults.begin() + kDriven, nodeDefaults.end(), meshDefaults.begin() + kDriven);
}

// The inverse bind of joint `jointIndex` of `skin` in engine axes, read as the skeleton reads skins[0]'s: the
// identity when the skin has no inverse bind matrices with data.
Mathematics::Matrix4x4 SkinInverseBind(const cgltf_skin& skin, size_t jointIndex,
                                       const ModelImport::AxisConversion& axisConversion)
{
    const cgltf_buffer_view* view = skin.inverse_bind_matrices ? skin.inverse_bind_matrices->buffer_view : nullptr;
    if (!view || !view->buffer || !view->buffer->data)
        return Mathematics::Matrix4x4(glm::mat4(1.0f));
    float source[16]{};
    cgltf_accessor_read_float(skin.inverse_bind_matrices, jointIndex, source, 16);
    float converted[16];
    ModelImport::ConvertColumnMajor16(source, axisConversion, 1.0f, converted);
    return Mathematics::Matrix4x4::FromColumnMajor(converted);
}

// The joints of every skin of a file on its one skeleton: skins[0]'s joints, then each joint node that only a
// later skin holds. Empty for a file with fewer than two skins.
struct FileSkinJoints
{
    std::vector<uint32> AddedJointNodes;
    std::vector<Mathematics::Matrix4x4> AddedJointBinds; // in the skeleton's bind, one per added joint
    std::vector<std::vector<uint16>> JointOf;            // per skin: the skeleton joint of each of its joints
    std::vector<SkinBindMatch> Binds;                    // per skin: how its binds meet the skeleton's
};

// Matches each skin after the first to the joints and binds that the skins before it gave the skeleton. A joint
// that a skin adds takes the skin's bind moved into the skeleton's frame by the skin's rebase.
FileSkinJoints MatchFileSkins(const cgltf_data& document, const ModelImport::AxisConversion& axisConversion)
{
    FileSkinJoints result;
    if (document.skins_count < 2)
        return result;
    result.JointOf.resize(document.skins_count);
    result.Binds.resize(document.skins_count);

    // Per node: its skeleton joint (or -1) and its bind. Within skins[0] the last bind of a node wins, as in the
    // skeleton.
    std::vector<int32> jointOfNode(document.nodes_count, -1);
    std::vector<Mathematics::Matrix4x4> bindOfNode(document.nodes_count);
    const cgltf_skin& first = document.skins[0];
    for (size_t jointIndex = 0; jointIndex < first.joints_count; ++jointIndex)
    {
        const size_t node = static_cast<size_t>(first.joints[jointIndex] - document.nodes);
        if (jointOfNode[node] < 0)
            jointOfNode[node] = static_cast<int32>(jointIndex);
        bindOfNode[node] = SkinInverseBind(first, jointIndex, axisConversion);
    }

    std::vector<Mathematics::Matrix4x4> skinBinds;
    std::vector<SkinBindPair> sharedBinds;
    for (size_t skinIndex = 1; skinIndex < document.skins_count; ++skinIndex)
    {
        const cgltf_skin& skin = document.skins[skinIndex];
        skinBinds.clear();
        sharedBinds.clear();
        for (size_t jointIndex = 0; jointIndex < skin.joints_count; ++jointIndex)
        {
            skinBinds.push_back(SkinInverseBind(skin, jointIndex, axisConversion));
            const size_t node = static_cast<size_t>(skin.joints[jointIndex] - document.nodes);
            if (jointOfNode[node] >= 0)
                sharedBinds.push_back({bindOfNode[node], skinBinds.back()});
        }
        const SkinBindMatch match = MatchSkinBinds(sharedBinds);
        const glm::mat4 inverseRebase = glm::inverse(match.Rebase.GetGLM());
        std::vector<uint16>& jointOf = result.JointOf[skinIndex];
        for (size_t jointIndex = 0; jointIndex < skin.joints_count; ++jointIndex)
        {
            const size_t node = static_cast<size_t>(skin.joints[jointIndex] - document.nodes);
            if (jointOfNode[node] < 0)
            {
                jointOfNode[node] = static_cast<int32>(first.joints_count + result.AddedJointNodes.size());
                bindOfNode[node] = Mathematics::Matrix4x4(skinBinds[jointIndex].GetGLM() * inverseRebase);
                result.AddedJointNodes.push_back(static_cast<uint32>(node));
                result.AddedJointBinds.push_back(bindOfNode[node]);
            }
            jointOf.push_back(static_cast<uint16>(std::min(jointOfNode[node], 0xFFFF)));
        }
        result.Binds[skinIndex] = match;
    }
    return result;
}

// Points the joints of `mesh`, a mesh of skin `skinIndex`, at the file's skeleton, and moves it into the
// skeleton's bind when one move explains its skin's binds. A joint number past its skin's joints stays.
SkinBindFit FollowFileSkeleton(Mesh& mesh, const FileSkinJoints& fileSkins, size_t skinIndex)
{
    const std::vector<uint16>& jointOf = fileSkins.JointOf[skinIndex];
    for (Vector<uint16>* joints : {&mesh.Joints0, &mesh.Joints1})
    {
        for (uint16& joint : *joints)
        {
            if (joint < jointOf.size())
                joint = jointOf[joint];
        }
    }
    const SkinBindMatch& binds = fileSkins.Binds[skinIndex];
    if (binds.Fit == SkinBindFit::Rebased)
        RebaseSkinnedMesh(mesh, binds.Rebase);
    return binds.Fit;
}

// When the rest pose draws every joint of `skeleton` at one placement P (World * InverseBind, `restWorld` per node),
// moves each skinned mesh of `meshes` by P and each joint's bind to InverseBind * inverse(P). The drawing stays, and
// the bind vertices lie where the rest pose draws them, so each reader of the bind box agrees with the picture.
// Returns true when it moved them.
bool PlaceSkinnedMeshesAtRest(Animation::SkeletonData& skeleton, const std::vector<glm::mat4>& restWorld,
                              Vector<Mesh>& meshes)
{
    std::vector<float> restPalette(skeleton.JointNodes.size() * 16u);
    for (size_t joint = 0; joint < skeleton.JointNodes.size(); ++joint)
    {
        const size_t node = skeleton.JointNodes[joint];
        const glm::mat4 placement = restWorld[node] * glm::make_mat4(&skeleton.InverseBind[node * 16u]);
        std::memcpy(&restPalette[joint * 16u], glm::value_ptr(placement), 16 * sizeof(float));
    }
    const SkinBindMatch rest = MatchRestPlacement(restPalette);
    if (rest.Fit != SkinBindFit::Rebased)
        return false;

    for (Mesh& mesh : meshes)
    {
        if (mesh.IsSkinned())
            RebaseSkinnedMesh(mesh, rest.Rebase);
    }
    const glm::mat4 inversePlacement = glm::inverse(rest.Rebase.GetGLM());
    std::vector<uint8> moved(restWorld.size(), 0u);
    for (const uint32 node : skeleton.JointNodes)
    {
        if (moved[node] != 0u)
            continue;
        moved[node] = 1u;
        const size_t offset = static_cast<size_t>(node) * 16u;
        const glm::mat4 rebased = glm::make_mat4(&skeleton.InverseBind[offset]) * inversePlacement;
        std::memcpy(&skeleton.InverseBind[offset], glm::value_ptr(rebased), 16 * sizeof(float));
    }
    return true;
}

// One JOINTS_n / WEIGHTS_n set past set 0 of a primitive, as read: four joints and four weights a point, the
// weights not yet normalized.
struct LaterInfluenceSet
{
    cgltf_int Index = 0;
    Vector<uint16> Joints;
    Vector<float> Weights;
};

// Set `index` of `sets`, added empty when the primitive has not named it yet.
LaterInfluenceSet& LaterInfluenceSetOf(Vector<LaterInfluenceSet>& sets, cgltf_int index)
{
    for (LaterInfluenceSet& set : sets)
    {
        if (set.Index == index)
            return set;
    }
    sets.push_back({index, {}, {}});
    return sets.back();
}

// The influences a point keeps: as many as the GPU vertex layout reads (Joints0 and Joints1).
constexpr size_t kKeptInfluences = 8u;

// Divides the four weights at `weights` by their sum when it is above 0.
void NormalizeFourWeights(float* weights)
{
    const float sum = weights[0] + weights[1] + weights[2] + weights[3];
    if (sum > 0.0f) {
        weights[0] /= sum;
        weights[1] /= sum;
        weights[2] /= sum;
        weights[3] /= sum;
    }
}

// What NormalizeInfluences found in a primitive's sets, for the warnings of its mesh.
struct InfluenceReport
{
    // True when a point drops a weight above 0.
    bool DroppedWeight = false;
    // The first problem found, worded to follow "mesh 'Body' "; empty when there is none.
    std::string Problem;
};

// Sets each weight in `weights` that is not a finite number to 0. True when one was set.
bool ZeroNonFiniteWeights(Vector<float>& weights)
{
    bool zeroed = false;
    for (float& weight : weights) {
        if (!std::isfinite(weight)) {
            weight = 0.0f;
            zeroed = true;
        }
    }
    return zeroed;
}

// Why later set `set` is left out of a primitive whose WEIGHTS_0 holds `elements` weights, worded to follow
// "mesh 'Body' "; empty when the set has `elements` joints and `elements` weights.
std::string LaterSetProblem(const LaterInfluenceSet& set, size_t elements)
{
    if (set.Joints.size() == elements && set.Weights.size() == elements)
        return {};
    const std::string n = std::to_string(set.Index);
    std::string reason = "its JOINTS_" + n + " or WEIGHTS_" + n + " has another count than the points";
    if (set.Weights.empty())
        reason = "it has JOINTS_" + n + " without WEIGHTS_" + n;
    else if (set.Joints.empty())
        reason = "it has WEIGHTS_" + n + " without JOINTS_" + n;
    return "leaves out joint set " + n + ": " + reason + "; the mesh keeps its whole sets";
}

// Normalizes the influences of `mesh` after its primitive's sets are read. A weight that is not a finite number
// counts as 0. Set 0 alone: each point's four weights are divided by their sum. Set 0 and later sets with one
// element per point: each point keeps its eight largest weights of all sets (a tie keeps the earlier set), in set
// order, divided by their sum, as Joints0/Weights0 and then Joints1/Weights1; Joints1/Weights1 stay empty when
// no point keeps a weight there. A later set of another count is left out.
InfluenceReport NormalizeInfluences(Mesh& mesh, Vector<LaterInfluenceSet>& laterSets)
{
    InfluenceReport report;
    bool zeroedWeight = ZeroNonFiniteWeights(mesh.Weights0);
    for (LaterInfluenceSet& set : laterSets)
        zeroedWeight = ZeroNonFiniteWeights(set.Weights) || zeroedWeight;
    const size_t elements = mesh.Weights0.size();
    if (!mesh.Joints0.empty() && elements != 0 && mesh.Joints0.size() != elements)
        report.Problem = "has JOINTS_0 and WEIGHTS_0 of different counts; it is not skinned";
    std::sort(laterSets.begin(), laterSets.end(),
              [](const LaterInfluenceSet& a, const LaterInfluenceSet& b) { return a.Index < b.Index; });
    std::erase_if(laterSets, [elements, &report](const LaterInfluenceSet& set) {
        std::string problem = LaterSetProblem(set, elements);
        if (report.Problem.empty())
            report.Problem = problem;
        return !problem.empty();
    });
    if (zeroedWeight && report.Problem.empty())
        report.Problem = "has a weight that is not a finite number; it counts as 0";
    if (laterSets.empty() || mesh.Joints0.size() != elements) {
        for (size_t element = 0; element + 4u <= elements; element += 4u)
            NormalizeFourWeights(mesh.Weights0.data() + element);
        return report;
    }

    const size_t offered = 4u * (1u + laterSets.size());
    Vector<uint16> joints(offered);
    Vector<float> weights(offered);
    Vector<size_t> order(offered);
    mesh.Joints1.assign(elements, 0u);
    mesh.Weights1.assign(elements, 0.0f);
    bool keptSecondSet = false;
    for (size_t element = 0; element < elements; element += 4u) {
        std::copy_n(mesh.Joints0.data() + element, 4u, joints.data());
        std::copy_n(mesh.Weights0.data() + element, 4u, weights.data());
        for (size_t set = 0; set < laterSets.size(); ++set) {
            std::copy_n(laterSets[set].Joints.data() + element, 4u, joints.data() + 4u * (set + 1u));
            std::copy_n(laterSets[set].Weights.data() + element, 4u, weights.data() + 4u * (set + 1u));
        }
        for (size_t influence = 0; influence < offered; ++influence)
            order[influence] = influence;
        // The weights are finite, so this is a total order: a tie keeps the earlier influence on every platform.
        std::sort(order.begin(), order.end(), [&weights](size_t a, size_t b)
                  { return weights[a] != weights[b] ? weights[a] > weights[b] : a < b; });
        for (size_t influence = kKeptInfluences; influence < offered; ++influence)
            report.DroppedWeight = report.DroppedWeight || weights[order[influence]] > 0.0f;
        std::sort(order.begin(), order.begin() + kKeptInfluences);

        float sum = 0.0f;
        for (size_t kept = 0; kept < kKeptInfluences; ++kept)
            sum += weights[order[kept]];
        for (size_t kept = 0; kept < kKeptInfluences; ++kept) {
            const float weight = sum > 0.0f ? weights[order[kept]] / sum : weights[order[kept]];
            Vector<uint16>& keptJoints = kept < 4u ? mesh.Joints0 : mesh.Joints1;
            Vector<float>& keptWeights = kept < 4u ? mesh.Weights0 : mesh.Weights1;
            keptJoints[element + kept % 4u] = joints[order[kept]];
            keptWeights[element + kept % 4u] = weight;
            keptSecondSet = keptSecondSet || (kept >= 4u && weight != 0.0f);
        }
    }
    if (!keptSecondSet) {
        Vector<uint16>().swap(mesh.Joints1);
        Vector<float>().swap(mesh.Weights1);
    }
    return report;
}

// The attribute of `primitive` with data and the most elements: LoadGLTF sizes the primitive's vertices
// by it, before it checks an attribute's name. Null when no attribute has data.
const cgltf_attribute* WidestAttributeWithData(const cgltf_primitive& primitive)
{
    const cgltf_attribute* widest = nullptr;
    for (size_t attributeIndex = 0; attributeIndex < primitive.attributes_count; ++attributeIndex) {
        const cgltf_attribute& attribute = primitive.attributes[attributeIndex];
        if (AccessorHasData(attribute.data) && (!widest || attribute.data->count > widest->data->count))
            widest = &attribute;
    }
    return widest;
}

// Charges `budget` with the morph targets LoadGLTF keeps for `primitive`: per element of each target,
// the vertex index and the position, normal and tangent deltas MakeSparseMorphTarget stores (a
// position delta always, normal and tangent deltas when the target has them). The first charge that
// does not fit, described for a refusal; empty when every one fits.
std::string ChargeMorphTargets(const cgltf_mesh& mesh, size_t meshIndex, const cgltf_primitive& primitive,
                               GltfAllocationBudget& budget)
{
    constexpr size_t kBytesPerDelta = 3u * sizeof(float);
    for (size_t targetIndex = 0; targetIndex < primitive.targets_count; ++targetIndex) {
        const cgltf_morph_target& target = primitive.targets[targetIndex];
        const cgltf_attribute* first = nullptr;
        size_t deltaArrays = 1;
        for (size_t attributeIndex = 0; attributeIndex < target.attributes_count; ++attributeIndex) {
            const cgltf_attribute& attribute = target.attributes[attributeIndex];
            const bool read = attribute.type == cgltf_attribute_type_position ||
                              attribute.type == cgltf_attribute_type_normal ||
                              attribute.type == cgltf_attribute_type_tangent;
            if (!read || !attribute.data)
                continue;
            if (!first)
                first = &attribute;
            if (attribute.type != cgltf_attribute_type_position)
                ++deltaArrays;
        }
        if (!first)
            continue;
        const std::string problem =
            budget.Charge(*first->data, first->data->count, sizeof(uint32) + deltaArrays * kBytesPerDelta);
        if (!problem.empty())
            return MorphAttributeRefusal(targetIndex, MorphTargetName(mesh, targetIndex), meshIndex, mesh.name,
                                         first->name) +
                   problem;
    }
    return {};
}

// Charges `budget` with the arrays LoadGLTF keeps for triangle primitive `primitiveIndex` of mesh
// `meshIndex`: its indices; every set of JOINTS_n and WEIGHTS_n (all are held until the largest eight
// weights of each point are chosen) and COLOR_0 as four components each (an RGB COLOR_0 takes alpha 1);
// one Vertex per element of its widest attribute with data, and one index per vertex when it has no
// indices; and its morph targets. The first charge that does not fit, described for a refusal; empty
// when every one fits.
std::string ChargePrimitiveArrays(const cgltf_mesh& mesh, size_t meshIndex, size_t primitiveIndex,
                                  GltfAllocationBudget& budget)
{
    const cgltf_primitive& primitive = mesh.primitives[primitiveIndex];
    const bool indexed = AccessorHasData(primitive.indices) && primitive.indices->count > 0;
    if (indexed) {
        const std::string problem = budget.Charge(*primitive.indices, primitive.indices->count, sizeof(uint32));
        if (!problem.empty())
            return PrimitiveAccessorRefusal(primitiveIndex, meshIndex, mesh.name, "indices") + problem;
    }

    for (size_t attributeIndex = 0; attributeIndex < primitive.attributes_count; ++attributeIndex) {
        const cgltf_attribute& attribute = primitive.attributes[attributeIndex];
        const bool everySetHeld =
            attribute.type == cgltf_attribute_type_joints || attribute.type == cgltf_attribute_type_weights;
        if (!AccessorHasData(attribute.data) || (attribute.index != 0 && !everySetHeld))
            continue;
        size_t bytesPerElement = 0;
        if (attribute.type == cgltf_attribute_type_joints)
            bytesPerElement = 4u * sizeof(uint16);
        else if (attribute.type == cgltf_attribute_type_weights || attribute.type == cgltf_attribute_type_color)
            bytesPerElement = 4u * sizeof(float);
        if (bytesPerElement == 0)
            continue;
        const std::string problem = budget.Charge(*attribute.data, attribute.data->count, bytesPerElement);
        if (!problem.empty())
            return PrimitiveAccessorRefusal(primitiveIndex, meshIndex, mesh.name, attribute.name) + problem;
    }

    const cgltf_attribute* widest = WidestAttributeWithData(primitive);
    if (!widest)
        return {};
    const size_t bytesPerVertex = sizeof(Vertex) + (indexed ? 0u : sizeof(uint32));
    const std::string vertexProblem = budget.Charge(*widest->data, widest->data->count, bytesPerVertex);
    if (!vertexProblem.empty())
        return PrimitiveAccessorRefusal(primitiveIndex, meshIndex, mesh.name, widest->name) + vertexProblem;
    return ChargeMorphTargets(mesh, meshIndex, primitive, budget);
}

// The scratch LoadGLTF reads attributes and morph targets through, per vertex of the widest primitive:
// it is reused across primitives and grows to that primitive's elements. An attribute reads up to four
// floats (attributeFloats) or four integers (attributeIntegers), and a morph target three floats each
// of position, normal and tangent deltas.
constexpr size_t kScratchBytesPerVertex = 4u * sizeof(float) + 4u * sizeof(uint32) + 3u * 3u * sizeof(float);

// Charges `budget` with every triangle primitive's arrays, then once with the scratch for the widest
// one, before LoadGLTF sizes any. The first charge that does not fit, described for a refusal; empty
// when every one fits. Not charged: the merge of static primitives by material, which copies arrays
// already charged, so the peak during a load of 32 or more static primitives is up to twice their
// charge. A mesh that nodes draw with K sets of default weights is charged K times (GroupNodesByMorphDefaults),
// also when it is skinned and the import keeps one. A mesh that the import leaves out (MeshesLeftOut) is not charged.
std::string PrimitiveArraysPastTheBudget(const cgltf_data& document, GltfAllocationBudget& budget)
{
    const cgltf_attribute* widestOfAll = nullptr;
    size_t widestMeshIndex = 0;
    size_t widestPrimitiveIndex = 0;
    const std::vector<std::vector<int32>> nodesOfMesh = NodesDrawingEachMesh(document);
    const Vector<uint8> meshesLeftOut = MeshesLeftOut(nodesOfMesh);
    for (size_t meshIndex = 0; meshIndex < document.meshes_count; ++meshIndex) {
        if (meshesLeftOut[meshIndex])
            continue;
        const cgltf_mesh& mesh = document.meshes[meshIndex];
        const size_t copies = GroupNodesByMorphDefaults(document, mesh, nodesOfMesh[meshIndex]).size();
        for (size_t primitiveIndex = 0; primitiveIndex < mesh.primitives_count; ++primitiveIndex) {
            const cgltf_primitive& primitive = mesh.primitives[primitiveIndex];
            if (primitive.type != cgltf_primitive_type_triangles)
                continue;
            for (size_t copy = 0; copy < copies; ++copy) {
                const std::string problem = ChargePrimitiveArrays(mesh, meshIndex, primitiveIndex, budget);
                if (!problem.empty())
                    return problem;
            }
            const cgltf_attribute* widest = WidestAttributeWithData(primitive);
            if (widest && (!widestOfAll || widest->data->count > widestOfAll->data->count)) {
                widestOfAll = widest;
                widestMeshIndex = meshIndex;
                widestPrimitiveIndex = primitiveIndex;
            }
        }
    }
    if (!widestOfAll)
        return {};
    const std::string problem = budget.Charge(*widestOfAll->data, widestOfAll->data->count, kScratchBytesPerVertex);
    if (problem.empty())
        return {};
    const cgltf_mesh& mesh = document.meshes[widestMeshIndex];
    return PrimitiveAccessorRefusal(widestPrimitiveIndex, widestMeshIndex, mesh.name, widestOfAll->name) + problem;
}

// Charges one GltfAllocationBudget of the document, loaded from `path`, with what LoadGLTF sizes for
// it: every primitive's arrays, and the keys of every animation, which LoadGLTF loads as embedded clips
// that stay resident whether or not the model loads. The first charge that does not fit, described for
// a refusal; empty when every one fits.
std::string ModelArraysPastTheBudget(const cgltf_data& document, const std::filesystem::path& path)
{
    GltfAllocationBudget budget(document, path);
    const std::string primitiveProblem = PrimitiveArraysPastTheBudget(document, budget);
    if (!primitiveProblem.empty())
        return primitiveProblem;
    for (size_t animationIndex = 0; animationIndex < document.animations_count; ++animationIndex) {
        const std::string problem = ChargeAnimationKeys(document, animationIndex, budget);
        if (!problem.empty())
            return problem;
    }
    return {};
}

// cgltf_validate bounds the indices an index accessor's buffer view holds by the primitive's vertex
// count, but not the indices its sparse block writes. The first index at or past `vertexCount`, worded
// to follow "an accessor" in a refusal; empty when every index names a vertex.
std::string IndexPastTheVertices(const Vector<uint32>& indices, size_t vertexCount)
{
    for (size_t element = 0; element < indices.size(); ++element) {
        if (indices[element] >= vertexCount)
            return "whose element " + std::to_string(element) + " is vertex " + std::to_string(indices[element]) +
                   ", past the primitive's " + std::to_string(vertexCount) + " vertices; re-export it.";
    }
    return {};
}

// The bounds as the warnings state them in KiB beside their bytes.
constexpr size_t kBytesPerKibibyte = 1024;

// The kinds of object whose extras a model keeps, as a warning names them, indexed by ModelObjectKind.
constexpr std::array<std::string_view, kModelObjectKindCount> kModelObjectKindNames = {
    "scene", "node", "mesh", "material", "animation",
};

// Object `index` of `kind` as an extras warning names it: "node 3", followed by " ('Hand_L')" when the
// file names it.
std::string ObjectInExtrasWarning(ModelObjectKind kind, size_t index, const char* name)
{
    std::string object = std::string(kModelObjectKindNames[static_cast<size_t>(kind)]) + " " + std::to_string(index);
    if (name && name[0])
        object += " ('" + std::string(name) + "')";
    return object;
}

// " and of 3 later objects", or empty for none: the objects a warning counts after the one it names.
std::string AndOfLaterObjects(size_t count)
{
    if (count == 0)
        return {};
    return " and of " + std::to_string(count) + (count == 1 ? " later object" : " later objects");
}

// The blocks an import did not keep for the model bound or a shared name: each warning names the first
// and counts the rest, so one line reports any number of them.
struct ExtrasNotKept
{
    std::string FirstPastModelBound;
    size_t FirstPastModelBoundBytes = 0; // its extras and its name, what the model bound charges
    size_t PastModelBoundCount = 0;
    std::string FirstNameTaken;
    size_t NameTakenCount = 0;
};

// The raw text of `objectExtras`, empty when the object has none. cgltf copies the extras of scenes,
// nodes, materials and animations into `data`, but only locates a mesh's by its start and end offsets into
// the document's JSON text, so a mesh's text is read there. The offsets count from `document.json`, which
// in a GLB is the start of the JSON chunk, not of the file. jsmn tokenises exactly `json_size` bytes, so
// every offset cgltf records lies within them; the range check keeps that true if cgltf ever changes.
std::string_view ExtrasText(const cgltf_data& document, const cgltf_extras& objectExtras)
{
    if (objectExtras.data)
        return objectExtras.data;
    if (!document.json || objectExtras.end_offset <= objectExtras.start_offset ||
        objectExtras.end_offset > document.json_size)
        return {};
    return std::string_view(document.json + objectExtras.start_offset,
                            objectExtras.end_offset - objectExtras.start_offset);
}

// Keeps `text`, the extras of object `index` of `kind`, in `extras`. A block over the object bound is named
// in a warning of its own, which bounds those warnings to one per 256 KiB of the file; the blocks refused
// for the model bound or a shared name are counted in `notKept`.
void RetainObjectExtras(ModelExtras& extras, ExtrasNotKept& notKept, ModelObjectKind kind, size_t index,
                        const char* name, std::string_view text, const std::filesystem::path& path)
{
    if (text.empty())
        return;
    const std::string_view objectName = name ? name : "";
    switch (extras.Retain(kind, objectName, text)) {
    case ModelExtras::RetainResult::Retained:
        return;
    case ModelExtras::RetainResult::OverObjectBound:
        Logger::Log::Warning("glTF '{}': the extras of {} are not kept: they hold {} bytes, and an object keeps "
                             "at most {} bytes ({} KiB) of extras; the model loads without them.",
                             PathToUtf8(path), ObjectInExtrasWarning(kind, index, name), text.size(),
                             ModelExtras::kObjectBoundBytes, ModelExtras::kObjectBoundBytes / kBytesPerKibibyte);
        return;
    case ModelExtras::RetainResult::OverModelBound:
        if (notKept.PastModelBoundCount++ == 0) {
            notKept.FirstPastModelBound = ObjectInExtrasWarning(kind, index, name);
            notKept.FirstPastModelBoundBytes = objectName.size() + text.size();
        }
        return;
    case ModelExtras::RetainResult::NameTaken:
        if (notKept.NameTakenCount++ == 0)
            notKept.FirstNameTaken = ObjectInExtrasWarning(kind, index, name);
        return;
    }
}

// RetainObjectExtras for each of the `count` objects of `kind` at `objects` in `document`, in file order.
template <typename GltfObject>
void RetainEachObjectExtras(ModelExtras& extras, ExtrasNotKept& notKept, const cgltf_data& document,
                            ModelObjectKind kind, const GltfObject* objects, cgltf_size count,
                            const std::filesystem::path& path)
{
    for (cgltf_size index = 0; index < count; ++index)
        RetainObjectExtras(extras, notKept, kind, index, objects[index].name,
                           ExtrasText(document, objects[index].extras), path);
}

// The raw extras text of the document's scenes, nodes, meshes, materials and animations, kept in that
// order and each in file order within ModelExtras' bounds, so the blocks the model bound refuses are the
// last ones in that order. Every block not kept is reported; the model loads either way.
ModelExtras RetainGltfExtras(const cgltf_data& document, const std::filesystem::path& path)
{
    ModelExtras extras;
    ExtrasNotKept notKept;
    RetainEachObjectExtras(extras, notKept, document, ModelObjectKind::Scene, document.scenes,
                           document.scenes_count, path);
    RetainEachObjectExtras(extras, notKept, document, ModelObjectKind::Node, document.nodes,
                           document.nodes_count, path);
    RetainEachObjectExtras(extras, notKept, document, ModelObjectKind::Mesh, document.meshes,
                           document.meshes_count, path);
    RetainEachObjectExtras(extras, notKept, document, ModelObjectKind::Material, document.materials,
                           document.materials_count, path);
    RetainEachObjectExtras(extras, notKept, document, ModelObjectKind::Animation, document.animations,
                           document.animations_count, path);

    if (notKept.PastModelBoundCount > 0)
        Logger::Log::Warning("glTF '{}': the extras of {} ({} bytes with its name){} are not kept: a model keeps at "
                             "most {} bytes ({} KiB) of extras and their objects' names, taken from its scenes, "
                             "nodes, meshes, materials and animations in that order; the model loads without them.",
                             PathToUtf8(path), notKept.FirstPastModelBound, notKept.FirstPastModelBoundBytes,
                             AndOfLaterObjects(notKept.PastModelBoundCount - 1), ModelExtras::kModelBoundBytes,
                             ModelExtras::kModelBoundBytes / kBytesPerKibibyte);
    if (notKept.NameTakenCount > 0)
        Logger::Log::Warning("glTF '{}': the extras of {}{} are not readable: an earlier object of the same kind has "
                             "the same name, and a name reads the first; rename them to read their extras.",
                             PathToUtf8(path), notKept.FirstNameTaken, AndOfLaterObjects(notKept.NameTakenCount - 1));
    return extras;
}
// cgltf's base64 decoder writes into the image's own byte buffer: one owned allocation per image.
void* AllocateIntoImageBytes(void* imageBytes, cgltf_size size)
{
    auto& bytes = *static_cast<ByteBuffer*>(imageBytes);
    bytes = ByteBuffer(size);
    return bytes.Data();
}

void ReleaseNothing(void* /*imageBytes*/, void* /*data*/) {}

// A base64 data URI ("data:<type>[;<parameter>];base64,<payload>"): its media type, without
// parameters, and its payload without the trailing padding, which decodes to three quarters of its
// length.
struct Base64DataUri
{
    std::string_view MediaType;
    std::string_view Payload;
};

std::optional<Base64DataUri> ParseBase64DataUri(std::string_view uri)
{
    constexpr std::string_view kScheme = "data:";
    constexpr std::string_view kBase64Suffix = ";base64";
    const size_t comma = uri.find(',');
    if (uri.substr(0, kScheme.size()) != kScheme || comma == std::string_view::npos)
        return std::nullopt;
    const std::string_view header = uri.substr(kScheme.size(), comma - kScheme.size());
    if (header.size() < kBase64Suffix.size() || header.substr(header.size() - kBase64Suffix.size()) != kBase64Suffix)
        return std::nullopt;
    std::string_view payload = uri.substr(comma + 1);
    while (!payload.empty() && payload.back() == '=')
        payload.remove_suffix(1);
    return Base64DataUri{header.substr(0, header.find(';')), payload};
}

// Decodes an image's base64 data URI into `image`, taking the MIME type from the URI, lower-cased,
// when the image declares none. cgltf decodes the data URIs of buffers itself and leaves those of
// images to the importer. The decoded bytes are three quarters of the payload the file already
// holds, so a data URI cannot size an allocation past the file. False, with `image` left empty,
// when the URI is not base64 or its payload does not decode.
bool DecodeDataUriImage(std::string_view uri, EmbeddedImage& image)
{
    const std::optional<Base64DataUri> dataUri = ParseBase64DataUri(uri);
    if (!dataUri)
        return false;
    const cgltf_size decodedSize = dataUri->Payload.size() * 3 / 4;
    if (decodedSize == 0)
        return false;

    cgltf_options options{};
    options.memory.alloc_func = &AllocateIntoImageBytes;
    options.memory.free_func = &ReleaseNothing;
    options.memory.user_data = &image.Data;
    void* decoded = nullptr;
    if (cgltf_load_buffer_base64(&options, decodedSize, dataUri->Payload.data(), &decoded) != cgltf_result_success) {
        image.Data = ByteBuffer{};
        return false;
    }
    if (image.MimeType.empty())
        image.MimeType = ToLowerAscii(dataUri->MediaType);
    return true;
}

// cgltf_load_buffers allocates a base64 data URI buffer's declared byteLength before it decodes
// the payload. The first such buffer that declares more bytes than its payload decodes to,
// described for a refusal; empty when none does. A data URI that is not base64 is left to
// cgltf_load_buffers, which refuses it.
std::string DataUriBufferPastItsPayload(const cgltf_data& document)
{
    for (cgltf_size i = 0; i < document.buffers_count; ++i) {
        const cgltf_buffer& buffer = document.buffers[i];
        if (buffer.data || !buffer.uri)
            continue;
        const std::optional<Base64DataUri> dataUri = ParseBase64DataUri(buffer.uri);
        if (!dataUri)
            continue;
        const cgltf_size decodedSize = dataUri->Payload.size() * 3 / 4;
        if (buffer.size > decodedSize)
            return "buffer " + std::to_string(i) + " declares a byteLength of " + std::to_string(buffer.size) +
                   " bytes, but its base64 data URI decodes to " + std::to_string(decodedSize);
    }
    return {};
}

constexpr size_t kMostNamedRenamedObjects = 3; // the objects the warning of a file names; it counts the rest

// Whether `name` needs no decode: well-formed UTF-8 with no escape, the name of almost every file.
bool NameNeedsNoDecode(std::string_view name)
{
    return name.find('\\') == std::string_view::npos && IsValidUtf8(name);
}

// The names a DecodeGltfNames pass changed, kept in the document's own allocations, and the objects it renamed.
struct GltfNameDecode
{
    cgltf_data& Document;
    std::vector<std::string> Renamed;
};

// Decodes `name`, a string the document owns, in place; `kind` and `index` name its object when part of it is replaced.
// A warning shows the name without its control characters, so that it stays on one line.
void DecodeGltfNameInPlace(GltfNameDecode& decode, char*& name, std::string_view kind, size_t index)
{
    if (!name || NameNeedsNoDecode(name))
        return;
    const DecodedJsonText decoded = DecodeJsonStringText(name);
    if (decoded.Text != name) {
        const cgltf_memory_options& memory = decode.Document.memory;
        auto* copy = static_cast<char*>(memory.alloc_func(memory.user_data, decoded.Text.size() + 1));
        if (!copy)
            return;
        std::memcpy(copy, decoded.Text.c_str(), decoded.Text.size() + 1);
        memory.free_func(memory.user_data, name);
        name = copy;
    }
    if (decoded.Replaced)
        decode.Renamed.push_back(std::string(kind) + " " + std::to_string(index) + " ('" +
                                 RemoveControlCharacters(decoded.Text) + "')");
}

// Decodes the name of each of the `count` objects of `kind` at `objects`.
template <typename Object>
void DecodeEachGltfName(GltfNameDecode& decode, Object* objects, size_t count, std::string_view kind)
{
    for (size_t index = 0; index < count; ++index)
        DecodeGltfNameInPlace(decode, objects[index].name, kind, index);
}

} // namespace

std::vector<std::string> DecodeGltfNames(cgltf_data& document)
{
    GltfNameDecode decode{document, {}};
    DecodeEachGltfName(decode, document.scenes, document.scenes_count, "scene");
    DecodeEachGltfName(decode, document.nodes, document.nodes_count, "node");
    DecodeEachGltfName(decode, document.meshes, document.meshes_count, "mesh");
    for (size_t meshIndex = 0; meshIndex < document.meshes_count; ++meshIndex) {
        cgltf_mesh& mesh = document.meshes[meshIndex];
        if (mesh.target_names_count == 0)
            continue;
        const std::string kind = "morph target of mesh " + std::to_string(meshIndex);
        for (size_t target = 0; target < mesh.target_names_count; ++target)
            DecodeGltfNameInPlace(decode, mesh.target_names[target], kind, target);
    }
    DecodeEachGltfName(decode, document.materials, document.materials_count, "material");
    DecodeEachGltfName(decode, document.animations, document.animations_count, "animation");
    DecodeEachGltfName(decode, document.skins, document.skins_count, "skin");
    DecodeEachGltfName(decode, document.cameras, document.cameras_count, "camera");
    DecodeEachGltfName(decode, document.lights, document.lights_count, "light");
    DecodeEachGltfName(decode, document.images, document.images_count, "image");
    DecodeEachGltfName(decode, document.textures, document.textures_count, "texture");
    DecodeEachGltfName(decode, document.samplers, document.samplers_count, "sampler");
    DecodeEachGltfName(decode, document.accessors, document.accessors_count, "accessor");
    DecodeEachGltfName(decode, document.buffers, document.buffers_count, "buffer");
    DecodeEachGltfName(decode, document.variants, document.variants_count, "material variant");
    return std::move(decode.Renamed);
}

void GltfDocumentRelease::operator()(cgltf_data* document)
{
    cgltf_free(document);
    ExternalBuffers.reset();
}

GltfDocument OpenGltfDocument(std::span<const uint8> bytes, const std::filesystem::path& path, std::string* refusal)
{
    cgltf_options options{};
    options.file.read = &CgltfReadFileShared;
    options.file.release = &CgltfReleaseSharedFile;
    cgltf_data* parsed = nullptr;
    const cgltf_result parseResult = cgltf_parse(&options, bytes.data(), bytes.size(), &parsed);
    GltfDocument document(parsed);
    if (parseResult != cgltf_result_success || !document) {
        RefuseGltfFile(refusal, path, "it does not parse (cgltf_parse: " + std::string(CgltfResultName(parseResult)) +
                                 "); re-export it as glTF 2.0.");
        return {};
    }

    const std::vector<std::string> renamed = DecodeGltfNames(*document);
    if (!renamed.empty()) {
        const size_t named = std::min(renamed.size(), kMostNamedRenamedObjects);
        const std::string more =
            renamed.size() > named ? " and " + std::to_string(renamed.size() - named) + " more" : std::string();
        Logger::Log::Warning("glTF '{}': the names of {}{} are not UTF-8 (a damaged file, or an exporter that wrote "
                             "another code page); each part that is not reads as U+FFFD. Rename them in the source "
                             "and export the file again.",
                             PathToUtf8(path), Join(std::span(renamed).first(named), ", "), more);
    }

    const std::string unimplemented =
        UnimplementedExtensions(document->extensions_required, document->extensions_required_count);
    if (!unimplemented.empty()) {
        RefuseGltfFile(refusal, path, "it requires " + unimplemented +
                                 ", which this engine does not implement; export it without these extensions, "
                                 "or with them optional (in extensionsUsed only).");
        return {};
    }

    const std::string pastItsPayload = DataUriBufferPastItsPayload(*document);
    if (!pastItsPayload.empty()) {
        RefuseGltfFile(refusal, path, pastItsPayload + "; re-export it.");
        return {};
    }

    // External buffer URIs resolve relative to the full file path.
    const std::string fullPath = PathToUtf8(path);
    for (cgltf_size index = 0; index < document->buffers_count; ++index) {
        if (ExternalGltfBufferPath(document->buffers[index], fullPath))
            continue;
        RefuseGltfFile(refusal, path, "buffer " + std::to_string(index) + " names its file by a path that is not "
                                 "UTF-8 ('" + RemoveControlCharacters(DecodeJsonStringText(document->buffers[index].uri).Text) +
                                 "'): the engine reads no file by that name. Rename the file, and name it in the "
                                 "model by UTF-8 text.");
        return {};
    }
    ExternalBufferSizes bufferSizes = DeclaredExternalBufferSizes(*document, fullPath);
    // A model reads no buffer outside the project: each such file gives one warning, and the model does not load.
    const AssetSourceScope scope;
    bool bufferOutsideTheProject = false;
    for (const auto& [file, size] : bufferSizes) {
        if (scope.Contains(file))
            continue;
        scope.WarnFileOutside(path, file);
        bufferOutsideTheProject = true;
    }
    if (bufferOutsideTheProject)
        return {};
    auto& backing = document.get_deleter().ExternalBuffers;
    backing = std::make_unique<GltfExternalBufferStorage>();
    GltfBufferReadContext reads{*backing, std::move(bufferSizes), BufferFilesByCgltfPath(*document, fullPath)};
    // Only this synchronous load uses the context; the document copied file options at parse time.
    options.file.user_data = &reads;
    const cgltf_result loadResult =
        cgltf_load_buffers(&options, document.get(), fullPath.empty() ? nullptr : fullPath.c_str());
    if (loadResult != cgltf_result_success) {
        RefuseGltfFile(refusal, path, "its buffers do not load (cgltf_load_buffers: " +
                                 std::string(CgltfResultName(loadResult)) +
                                 "); check that every buffer file sits beside it at its declared byteLength.");
        return {};
    }

    const std::string outOfRange = StrideOrExtentOutOfRange(*document);
    if (!outOfRange.empty()) {
        RefuseGltfFile(refusal, path, outOfRange + "; re-export it.");
        return {};
    }

    const std::string pastItsLimit = AccessorWithoutABufferViewPastItsLimit(*document);
    if (!pastItsLimit.empty()) {
        RefuseGltfFile(refusal, path, pastItsLimit + "; re-export it.");
        return {};
    }

    const std::string tooDeep = NodeDeeperThanItsLimit(*document);
    if (!tooDeep.empty()) {
        RefuseGltfFile(refusal, path, tooDeep + "; flatten its node hierarchy and re-export it.");
        return {};
    }

    const cgltf_result validateResult = cgltf_validate(document.get());
    if (validateResult != cgltf_result_success) {
        RefuseGltfFile(refusal, path, "it fails validation (cgltf_validate: " + std::string(CgltfResultName(validateResult)) +
                                 "): an accessor, buffer view, sparse index, index or animation sampler "
                                 "does not fit the data the file holds; re-export it.");
        return {};
    }

    const std::string shortSkin = SkinShortOfInverseBindMatrices(*document);
    if (!shortSkin.empty()) {
        RefuseGltfFile(refusal, path, shortSkin + "; re-export it with one inverse bind matrix per joint.");
        return {};
    }

    const std::string projectiveNode = NodeMatrixNotAffine(*document);
    if (!projectiveNode.empty()) {
        RefuseGltfFile(refusal, path, projectiveNode + "; re-export it with the node's translation, rotation and scale.");
        return {};
    }
    return document;
}

std::string ChargeAnimationKeys(const cgltf_data& document, size_t animationIndex, GltfAllocationBudget& budget)
{
    const cgltf_animation& animation = document.animations[animationIndex];
    for (size_t channelIndex = 0; channelIndex < animation.channels_count; ++channelIndex) {
        const cgltf_animation_channel& channel = animation.channels[channelIndex];
        const cgltf_animation_sampler* sampler = channel.sampler;
        if (!sampler || !sampler->input || !sampler->output || !channel.target_node)
            continue;
        // A weights channel makes one channel for each morph target (cgltf_validate gave its node a mesh).
        const size_t channelsMade = channel.target_path == cgltf_animation_path_type_weights
                                        ? channel.target_node->mesh->primitives[0].targets_count
                                        : 1u;
        const std::string problem =
            budget.Charge(*sampler->input, sampler->input->count, sizeof(Animation::AnimKeyframe) * channelsMade);
        if (!problem.empty())
            return "channel " + std::to_string(channelIndex) + " of animation " + std::to_string(animationIndex) +
                   " ('" + (animation.name ? animation.name : "<unnamed>") + "') has a key time accessor " + problem;
    }
    return {};
}

std::optional<GltfFileReferences> ReadGltfFileReferences(std::span<const uint8> bytes,
                                                         const std::filesystem::path& model,
                                                         std::string& parseFailure)
{
    cgltf_options options{};
    cgltf_data* parsed = nullptr;
    const cgltf_result result = cgltf_parse(&options, bytes.data(), bytes.size(), &parsed);
    const std::unique_ptr<cgltf_data, decltype(&cgltf_free)> document(parsed, &cgltf_free);
    if (result != cgltf_result_success || !document) {
        parseFailure = "cgltf_parse: " + std::string(CgltfResultName(result));
        return std::nullopt;
    }

    GltfFileReferences references;
    references.ImageUris.reserve(document->images_count);
    for (cgltf_size index = 0; index < document->images_count; ++index) {
        const cgltf_image& image = document->images[index];
        references.ImageUris.emplace_back(image.buffer_view || !image.uri ? "" : image.uri);
    }
    const std::string fullPath = PathToUtf8(model);
    for (cgltf_size index = 0; index < document->buffers_count; ++index) {
        const cgltf_buffer& buffer = document->buffers[index];
        const std::optional<std::string> file = ExternalGltfBufferPath(buffer, fullPath);
        if (!file) {
            references.UnnamedBuffers.emplace_back(index, buffer.uri);
            continue;
        }
        if (file->empty())
            continue;
        std::filesystem::path normal = PathFromUtf8(*file).lexically_normal();
        if (std::find(references.BufferFiles.begin(), references.BufferFiles.end(), normal) ==
            references.BufferFiles.end())
            references.BufferFiles.push_back(std::move(normal));
    }
    std::sort(references.BufferFiles.begin(), references.BufferFiles.end());
    return references;
}

#else
std::optional<GltfFileReferences> ReadGltfFileReferences(std::span<const uint8>, const std::filesystem::path&,
                                                         std::string& parseFailure)
{
    parseFailure = "this build has no glTF reader";
    return std::nullopt;
}
#endif // GE_HAVE_CGLTF

namespace {

// The file the image URI `uri` names beside the model at `modelPath`, or empty when the URI names no such file: a URL,
// a path with a root or a NUL names none.
std::filesystem::path GltfImageFileBeside(const std::filesystem::path& modelPath, std::string_view uri)
{
    if (uri.empty() || IsDataUri(uri) || uri.find("://") != std::string_view::npos ||
        uri.find('\0') != std::string_view::npos)
        return {};
    const std::filesystem::path relative = PathFromUtf8(uri);
    if (relative.has_root_path())
        return {};
    return modelPath.parent_path() / relative;
}

} // namespace

std::filesystem::path ExternalGltfImageFile(const std::filesystem::path& modelPath, std::string_view uri)
{
    // The refusals apply to the decoded text, so "%2F" or "%3A%2F%2F" cannot name a root or a URL.
    if (GltfImageFileBeside(modelPath, uri).empty())
        return {};
    return GltfImageFileBeside(modelPath, DecodeUriPercentEscapes(uri));
}

std::optional<std::string> GltfUriText(std::string_view uri)
{
    DecodedJsonText decoded = DecodeJsonStringText(uri);
    if (decoded.Replaced || !IsValidUtf8(DecodeUriPercentEscapes(decoded.Text)))
        return std::nullopt;
    return std::move(decoded.Text);
}

bool ModelAsset::LoadGLTF(std::span<const uint8> data, const FbxLoaderOptions& loaderOptions) {
#if defined(GE_HAVE_CGLTF)
    m_ParseOptionsHash = Hashing::Fnv1a64Value(HashFbxLoaderOptions(loaderOptions), kGltfImportGeometryVersion);
    const ModelImport::AxisConversion axisConversion =
        ModelImport::MakeEngineConversion(GltfImport::SourceConversion(), loaderOptions.Axis);
    auto convertVec = [&](float x, float y, float z, float out[3]) {
        const ModelImport::Vec3 v = ModelImport::ConvertVec3({x, y, z}, axisConversion, 1.0f);
        out[0] = v.x;
        out[1] = v.y;
        out[2] = v.z;
    };
    auto convertQuat = [&](float x, float y, float z, float w, float out[4]) {
        const ModelImport::Quat q = ModelImport::ConvertQuat({x, y, z, w}, axisConversion);
        out[0] = q.x;
        out[1] = q.y;
        out[2] = q.z;
        out[3] = q.w;
    };

    // A step that could not tell without the disk whether a file is in the project named no file
    // (ModelAsset::NextLoadStep): this decode reads them from the disk.
    std::optional<ScopedAssetDecodeInputFiles> readsTheDisk;
    if (std::any_cast<GltfDecodeReadsTheDisk>(CurrentAssetDecodePlan()))
        readsTheDisk.emplace(nullptr);
    const GltfDocument gltf = OpenGltfDocument(data, GetPath(), &m_LoadFailure);
    if (!gltf)
        return false;
    const std::string pastTheBudget = ModelArraysPastTheBudget(*gltf, GetPath());
    if (!pastTheBudget.empty()) {
        RefuseGltfFile(&m_LoadFailure, GetPath(), pastTheBudget);
        return false;
    }
    ReportIgnoredGltfExtensions(*gltf, GetPath());
    SetExtras(std::make_shared<const ModelExtras>(RetainGltfExtras(*gltf, GetPath())));

    // An index or attribute accessor without data (AccessorHasData) is skipped. UnpackAccessorFloats and
    // UnpackAccessorIntegers report a buffer that holds no data; OpenGltfDocument bounded the count of an
    // accessor without a buffer view, and ModelArraysPastTheBudget the arrays all primitives size.

    static int sSkippedNonTrianglePrimWarnBudget = 8;

    // The elements of the attribute being read, reused across attributes; the per-vertex morph deltas
    // of the target being read, reused across targets; and the scratch for every sparse block.
    Vector<float> attributeFloats;
    Vector<uint32> attributeIntegers;
    Vector<float> positionDeltas;
    Vector<float> normalDeltas;
    Vector<float> tangentDeltas;
    GltfSparseScratch sparseScratch;
    // JOINTS_n and WEIGHTS_n past set 0 of the primitive being read.
    Vector<LaterInfluenceSet> laterInfluenceSets;
    // COLOR_n past COLOR_0 is not read; the first one is reported, once per import.
    bool reportedExtraColorSet = false;

    auto nodeIndexOf = [&](const cgltf_node* n) -> int
    {
        if (!n)
            return -1;
        return static_cast<int>(n - gltf->nodes);
    };

    const size_t nodeCount = gltf->nodes_count;
    std::vector<int32> parent(nodeCount, -1);
    std::vector<float> restT(nodeCount * 3u, 0.0f);
    std::vector<float> restR(nodeCount * 4u, 0.0f);
    std::vector<float> restS(nodeCount * 3u, 1.0f);
    std::vector<float> restLocalRM(nodeCount * 16u, 0.0f);
    std::vector<glm::mat4> restWorld(nodeCount, glm::mat4(1.0f));
    // Every node that draws each mesh, in node order. The nodes that draw it with its first node's default
    // weights place its engine Meshes: the first node the Mesh, the rest its ExtraPlacements. Each further set of
    // default weights gets copies of those Meshes (GroupNodesByMorphDefaults).
    const std::vector<std::vector<int32>> meshSourceNodes = NodesDrawingEachMesh(*gltf);
    auto storeColumnMajor = [](const glm::mat4& matrix, float* out)
    {
        for (int row = 0; row < 4; ++row)
        {
            for (int col = 0; col < 4; ++col)
                out[col * 4 + row] = matrix[col][row];
        }
    };
    if (nodeCount > 0)
    {
        for (size_t nodeIndex = 0; nodeIndex < nodeCount; ++nodeIndex)
        {
            const cgltf_node& node = gltf->nodes[nodeIndex];
            convertVec(static_cast<float>(node.translation[0]),
                       static_cast<float>(node.translation[1]),
                       static_cast<float>(node.translation[2]),
                       &restT[nodeIndex * 3]);
            convertQuat(static_cast<float>(node.rotation[0]),
                        static_cast<float>(node.rotation[1]),
                        static_cast<float>(node.rotation[2]),
                        static_cast<float>(node.rotation[3]),
                        &restR[nodeIndex * 4]);
            const ModelImport::Vec3 convertedScale = ModelImport::ConvertScale(
                {static_cast<float>(node.scale[0]),
                 static_cast<float>(node.scale[1]),
                 static_cast<float>(node.scale[2])},
                axisConversion);
            restS[nodeIndex * 3 + 0] = convertedScale.x;
            restS[nodeIndex * 3 + 1] = convertedScale.y;
            restS[nodeIndex * 3 + 2] = convertedScale.z;

            float localMatrix[16];
            if (node.has_matrix)
            {
                for (int i = 0; i < 16; ++i)
                    localMatrix[i] = static_cast<float>(node.matrix[i]);
            }
            else
            {
                cgltf_node_transform_local(&gltf->nodes[nodeIndex], localMatrix);
            }
            float convertedLocal[16];
            ModelImport::ConvertColumnMajor16(localMatrix, axisConversion, 1.0f, convertedLocal);
            std::memcpy(&restLocalRM[nodeIndex * 16u], convertedLocal, 16 * sizeof(float));
        }

        for (size_t nodeIndex = 0; nodeIndex < nodeCount; ++nodeIndex)
        {
            const cgltf_node& node = gltf->nodes[nodeIndex];
            for (size_t childIndex = 0; childIndex < node.children_count; ++childIndex)
            {
                const int childNodeIndex = nodeIndexOf(node.children[childIndex]);
                if (childNodeIndex >= 0)
                    parent[static_cast<size_t>(childNodeIndex)] = static_cast<int32>(nodeIndex);
            }
        }

        // Each node's unbuilt ancestors are gathered walking up, then built walking down, so a deep
        // hierarchy costs heap, not stack.
        std::vector<uint8_t> built(nodeCount, 0u);
        std::vector<size_t> unbuiltChain;
        for (size_t nodeIndex = 0; nodeIndex < nodeCount; ++nodeIndex)
        {
            for (int32 index = static_cast<int32>(nodeIndex); index >= 0 && !built[static_cast<size_t>(index)];
                 index = parent[static_cast<size_t>(index)])
                unbuiltChain.push_back(static_cast<size_t>(index));
            while (!unbuiltChain.empty())
            {
                const size_t index = unbuiltChain.back();
                unbuiltChain.pop_back();
                const int parentIndex = parent[index];
                const glm::mat4 localMatrix = glm::make_mat4(&restLocalRM[index * 16u]);
                restWorld[index] =
                    parentIndex >= 0 ? restWorld[static_cast<size_t>(parentIndex)] * localMatrix : localMatrix;
                built[index] = 1u;
            }
        }
    }

    const FileSkinJoints fileSkins = MatchFileSkins(*gltf, axisConversion);
    bool skinnedMeshRebased = false;
    size_t lastMeshWithUnexplainedBinds = std::numeric_limits<size_t>::max();
    size_t lastMeshPastEightJoints = std::numeric_limits<size_t>::max();
    size_t lastMeshWithInfluenceProblem = std::numeric_limits<size_t>::max();

    // Iterate meshes/primitives and convert into engine Mesh records.
    UndrivenMorphTargets undrivenMorphTargets;
    // Copies of meshes for nodes that draw them with other default weights; stored after every mesh, so the
    // index of each other mesh does not depend on them.
    Vector<Mesh> morphDefaultsCopies;
    bool nodeDefaultsBakeAnotherBase = false;
    const Vector<uint8> meshesLeftOut = MeshesLeftOut(meshSourceNodes);
    size_t leftOutCount = 0;
    std::string firstLeftOut;
    for (size_t mi = 0; mi < gltf->meshes_count; ++mi) {
        const cgltf_mesh& m = gltf->meshes[mi];
        if (meshesLeftOut[mi]) {
            if (leftOutCount++ == 0)
                firstLeftOut = MeshInRefusal(mi, m.name);
            continue;
        }
        ReportNonFiniteMorphDefaults(GetPath(), *gltf, m, meshSourceNodes[mi]);
        const std::vector<MorphDefaultsGroup> defaultsGroups = GroupNodesByMorphDefaults(*gltf, m, meshSourceNodes[mi]);
        nodeDefaultsBakeAnotherBase = nodeDefaultsBakeAnotherBase ||
                                      DefaultsDifferPastTheDrivenTargets(defaultsGroups.front().Weights,
                                                                         GroupNodesByMorphDefaults(*gltf, m, {}).front().Weights);
        for (size_t pi = 0; pi < m.primitives_count; ++pi) {
            const cgltf_primitive& p = m.primitives[pi];

            // Current runtime draw path is triangle-list only.
            if (p.type != cgltf_primitive_type_triangles) {
                if (sSkippedNonTrianglePrimWarnBudget-- > 0) {
                    Logger::Log::Warning(
                        "ModelAsset: skipping non-triangle glTF primitive '{}' (mesh='{}', primitiveIndex={}, type={}).",
                        GetName(),
                        m.name ? m.name : "<unnamed>",
                        static_cast<uint32>(pi),
                        static_cast<uint32>(p.type));
                }
                continue;
            }

            Mesh mesh;
            mesh.Name = m.name ? m.name : GetName();
            mesh.MaterialIndex = 0;
            if (mi < meshSourceNodes.size() && !meshSourceNodes[mi].empty())
            {
                mesh.SourceNodeIndex = meshSourceNodes[mi].front();
                const char* nodeName = gltf->nodes[static_cast<size_t>(mesh.SourceNodeIndex)].name;
                mesh.SourceNodeName = nodeName ? nodeName : "";
            }
            if (mesh.SourceNodeIndex >= 0 && static_cast<size_t>(mesh.SourceNodeIndex) < restWorld.size())
                storeColumnMajor(restWorld[static_cast<size_t>(mesh.SourceNodeIndex)], mesh.SourceNodeTransform);
            mesh.MinBounds[0] = mesh.MinBounds[1] = mesh.MinBounds[2] = std::numeric_limits<float>::max();
            mesh.MaxBounds[0] = mesh.MaxBounds[1] = mesh.MaxBounds[2] = std::numeric_limits<float>::lowest();

            // Indices and the attributes below are read whole through UnpackAccessorIntegers (indices and
            // every JOINTS_n) or UnpackAccessorFloats, as the morph targets are: both convert every legal
            // component type (including UNSIGNED_BYTE) and apply a sparse block, with or without a buffer
            // view, where cgltf's per-element readers read nothing from a sparse accessor.
            if (AccessorHasData(p.indices)) {
                const std::string problem = UnpackAccessorIntegers(*p.indices, mesh.Indices, sparseScratch);
                if (!problem.empty()) {
                    RefuseGltfFile(&m_LoadFailure, GetPath(), PrimitiveAccessorRefusal(pi, mi, m.name, "indices") + problem);
                    m_Meshes.clear();
                    return false;
                }
            }

            // Attributes: POSITION required, others optional.
            bool havePositions = false;
            bool haveNormals = false;
            bool haveTexcoords = false;
            bool haveTangents = false;
            size_t positionVertexCount = 0;
            for (size_t ai = 0; ai < p.attributes_count; ++ai) {
                const cgltf_attribute& a = p.attributes[ai];
                if (!a.data)
                    continue;
                const cgltf_accessor* acc = a.data;
                if (!AccessorHasData(acc))
                    continue;
                const size_t count = acc->count;
                if (mesh.Vertices.size() < count)
                    mesh.Vertices.resize(count, Vertex{});

                const cgltf_type readType = BaseAttributeType(a);
                if (readType == cgltf_type_invalid) {
                    if (a.type == cgltf_attribute_type_color && !reportedExtraColorSet) {
                        reportedExtraColorSet = true;
                        Logger::Log::Info("glTF '{}' has vertex color set {} on {}; only COLOR_0 is read.",
                                          PathToUtf8(GetPath()), a.name ? a.name : "COLOR_n", MeshInRefusal(mi, m.name));
                    }
                    continue;
                }
                // glTF allows COLOR_n only as FLOAT, normalized UNSIGNED_BYTE or normalized UNSIGNED_SHORT;
                // cgltf_validate does not check the component type, and any other one would import out of 0..1.
                if (a.type == cgltf_attribute_type_color &&
                    !(acc->component_type == cgltf_component_type_r_32f ||
                      (acc->normalized && (acc->component_type == cgltf_component_type_r_8u ||
                                           acc->component_type == cgltf_component_type_r_16u)))) {
                    RefuseGltfFile(&m_LoadFailure, GetPath(), PrimitiveAccessorRefusal(pi, mi, m.name, a.name) +
                                                  "that is not FLOAT, normalized UNSIGNED_BYTE or normalized "
                                                  "UNSIGNED_SHORT; re-export it.");
                    m_Meshes.clear();
                    return false;
                }
                if (acc->type != readType) {
                    const std::string expected = a.type == cgltf_attribute_type_color
                                                     ? std::string("VEC3 or VEC4")
                                                     : "VEC" + std::to_string(cgltf_num_components(readType));
                    RefuseGltfFile(&m_LoadFailure, GetPath(), PrimitiveAccessorRefusal(pi, mi, m.name, a.name) + "that is not " +
                                                  expected + "; re-export it.");
                    m_Meshes.clear();
                    return false;
                }
                const std::string problem = a.type == cgltf_attribute_type_joints
                                                ? UnpackAccessorIntegers(*acc, attributeIntegers, sparseScratch)
                                                : UnpackAccessorFloats(*acc, attributeFloats, sparseScratch);
                if (!problem.empty()) {
                    RefuseGltfFile(&m_LoadFailure, GetPath(), PrimitiveAccessorRefusal(pi, mi, m.name, a.name) + problem);
                    m_Meshes.clear();
                    return false;
                }

                if (a.type == cgltf_attribute_type_position) {
                    havePositions = true;
                    positionVertexCount = count;
                    for (size_t i = 0; i < count; ++i) {
                        const float* position = attributeFloats.data() + i * 3;
                        convertVec(position[0], position[1], position[2], mesh.Vertices[i].Position);
                    }
                } else if (a.type == cgltf_attribute_type_normal) {
                    haveNormals = true;
                    for (size_t i = 0; i < count; ++i) {
                        const float* normal = attributeFloats.data() + i * 3;
                        convertVec(normal[0], normal[1], normal[2], mesh.Vertices[i].Normal);
                    }
                } else if (a.type == cgltf_attribute_type_texcoord) {
                    haveTexcoords = true;
                    for (size_t i = 0; i < count; ++i) {
                        const float* texcoord = attributeFloats.data() + i * 2;
                        mesh.Vertices[i].TexCoords[0] = texcoord[0];
                        mesh.Vertices[i].TexCoords[1] = texcoord[1];
                    }
                } else if (a.type == cgltf_attribute_type_tangent) {
                    haveTangents = true;
                    for (size_t i = 0; i < count; ++i) {
                        const float* tangent = attributeFloats.data() + i * 4;
                        convertVec(tangent[0], tangent[1], tangent[2], mesh.Vertices[i].Tangent);
                        // reverseWinding (default Mirror X) flips the bitangent
                        // handedness, so Tangent.w is negated to keep
                        // cross(N, T) * w pointing along the surface.
                        mesh.Vertices[i].Tangent[3] =
                            axisConversion.reverseWinding ? -tangent[3] : tangent[3];
                    }
                } else if (a.type == cgltf_attribute_type_joints) {
                    Vector<uint16>& joints =
                        a.index == 0 ? mesh.Joints0 : LaterInfluenceSetOf(laterInfluenceSets, a.index).Joints;
                    if (joints.size() < count * 4)
                        joints.assign(count * 4, 0);
                    for (size_t i = 0; i < count * 4; ++i)
                        joints[i] = static_cast<uint16>(std::min(attributeIntegers[i], 0xFFFFu));
                } else if (a.type == cgltf_attribute_type_weights) {
                    // NormalizeInfluences divides the weights after every set is read.
                    Vector<float>& weights =
                        a.index == 0 ? mesh.Weights0 : LaterInfluenceSetOf(laterInfluenceSets, a.index).Weights;
                    if (weights.size() < count * 4)
                        weights.assign(count * 4, 0.0f);
                    std::copy_n(attributeFloats.data(), count * 4, weights.data());
                } else if (a.type == cgltf_attribute_type_color) {
                    // COLOR_0 is linear; UnpackAccessorFloats decodes the normalized UNSIGNED_BYTE and
                    // UNSIGNED_SHORT forms to 0..1. An RGB colour takes alpha 1.
                    const size_t components = cgltf_num_components(acc->type);
                    mesh.Color0.assign(count * 4, 1.0f);
                    for (size_t i = 0; i < count; ++i)
                        std::copy_n(attributeFloats.data() + i * components, components, mesh.Color0.data() + i * 4);
                }
            }
            const InfluenceReport influences = NormalizeInfluences(mesh, laterInfluenceSets);
            if (influences.DroppedWeight && lastMeshPastEightJoints != mi) {
                lastMeshPastEightJoints = mi;
                Logger::Log::Warning("glTF '{}': mesh '{}' gives a point more than eight weighted joints; each point "
                                     "keeps the eight with the largest weights.",
                                     PathToUtf8(GetPath()), m.name ? m.name : "<unnamed>");
            }
            if (!influences.Problem.empty() && lastMeshWithInfluenceProblem != mi) {
                lastMeshWithInfluenceProblem = mi;
                Logger::Log::Warning("glTF '{}': mesh '{}' {}. Export it again with each JOINTS_n beside its WEIGHTS_n, "
                                     "one element a point, and at most eight joints a point.",
                                     PathToUtf8(GetPath()), m.name ? m.name : "<unnamed>", influences.Problem);
            }
            laterInfluenceSets.clear();

            if (!havePositions || positionVertexCount == 0)
                continue;

            const std::string indexPastTheVertices = IndexPastTheVertices(mesh.Indices, mesh.Vertices.size());
            if (!indexPastTheVertices.empty()) {
                RefuseGltfFile(&m_LoadFailure, GetPath(), PrimitiveAccessorRefusal(pi, mi, m.name, "indices") + indexPastTheVertices);
                m_Meshes.clear();
                return false;
            }

            // Morph targets keep the file's order, empty ones included, so the engine's target i,
            // default weight i and name i are the file's target i, the weights[i] of the first node
            // (else mesh.weights[i]) and extras.targetNames[i] (cgltf's target_names). cgltf_validate gave
            // every target attribute the vertex count of the primitive's attributes.
            mesh.MorphTargets.reserve(p.targets_count);
            mesh.MorphTargetDefaultWeights.reserve(p.targets_count);
            for (size_t targetIndex = 0; targetIndex < p.targets_count; ++targetIndex)
            {
                String targetName = MorphTargetName(m, targetIndex);
                positionDeltas.clear();
                normalDeltas.clear();
                tangentDeltas.clear();
                const cgltf_morph_target& cgltfTarget = p.targets[targetIndex];
                for (size_t attributeIndex = 0; attributeIndex < cgltfTarget.attributes_count; ++attributeIndex)
                {
                    const cgltf_attribute& attribute = cgltfTarget.attributes[attributeIndex];
                    Vector<float>* deltas = nullptr;
                    if (attribute.type == cgltf_attribute_type_position)
                        deltas = &positionDeltas;
                    else if (attribute.type == cgltf_attribute_type_normal)
                        deltas = &normalDeltas;
                    else if (attribute.type == cgltf_attribute_type_tangent)
                        deltas = &tangentDeltas;
                    else
                        continue;

                    if (attribute.data->type != cgltf_type_vec3) {
                        RefuseGltfFile(&m_LoadFailure, GetPath(),
                                       MorphAttributeRefusal(targetIndex, targetName, mi, m.name, attribute.name) +
                                           "of " + std::to_string(cgltf_num_components(attribute.data->type)) +
                                           " components; morph target attributes are VEC3, re-export it with "
                                           "three components per delta.");
                        m_Meshes.clear();
                        return false;
                    }
                    const std::string problem =
                        UnpackMorphDeltas(*attribute.data, axisConversion, *deltas, sparseScratch);
                    if (!problem.empty()) {
                        RefuseGltfFile(&m_LoadFailure, GetPath(),
                                       MorphAttributeRefusal(targetIndex, targetName, mi, m.name, attribute.name) +
                                           problem);
                        m_Meshes.clear();
                        return false;
                    }
                }
                mesh.MorphTargets.push_back(MakeSparseMorphTarget(std::move(targetName), mesh.Vertices.size(),
                                                                  positionDeltas, normalDeltas, tangentDeltas));
                mesh.MorphTargetDefaultWeights.push_back(defaultsGroups.front().Weights[targetIndex]);
            }

            if (mesh.Indices.empty()) {
                // Non-indexed triangle list fallback.
                const uint32 triVertCount = static_cast<uint32>((mesh.Vertices.size() / 3u) * 3u);
                mesh.Indices.reserve(triVertCount);
                for (uint32 i = 0; i < triVertCount; ++i)
                    mesh.Indices.push_back(i);
            }

            // Every index names a vertex (bounded above), but the index count need not be a
            // multiple of three; a trailing partial triangle is dropped.
            if (mesh.Indices.size() % 3 != 0) {
                mesh.Indices.resize((mesh.Indices.size() / 3) * 3);
            }

            if (mesh.Indices.empty())
                continue;

            if (axisConversion.reverseWinding)
            {
                for (size_t i = 0; i + 2 < mesh.Indices.size(); i += 3)
                    std::swap(mesh.Indices[i + 1], mesh.Indices[i + 2]);
            }

            mesh.Skinned =
                (mesh.Joints0.size() == mesh.Vertices.size() * 4u) &&
                (mesh.Weights0.size() == mesh.Vertices.size() * 4u);

            // A skinned mesh of a later skin reads the file's skeleton: skins[0]'s joints and the joints added after
            // them. A mesh with joints but no weights is placed by its node and keeps its vertices.
            const cgltf_skin* meshSkin =
                mesh.SourceNodeIndex >= 0 ? gltf->nodes[static_cast<size_t>(mesh.SourceNodeIndex)].skin : nullptr;
            const size_t meshSkinIndex = meshSkin ? static_cast<size_t>(meshSkin - gltf->skins) : 0u;
            if (meshSkinIndex > 0u && mesh.IsSkinned()) {
                const SkinBindFit fit = FollowFileSkeleton(mesh, fileSkins, meshSkinIndex);
                skinnedMeshRebased = skinnedMeshRebased || fit == SkinBindFit::Rebased;
                if (fit == SkinBindFit::Unexplained && lastMeshWithUnexplainedBinds != mi) {
                    lastMeshWithUnexplainedBinds = mi;
                    Logger::Log::Warning("glTF '{}': mesh '{}' binds its joints otherwise than the first skin, and no "
                                         "one rigid move explains the difference; it takes the first skin's binds and "
                                         "can deform wrongly. Export the meshes with one bind pose.",
                                         PathToUtf8(GetPath()), m.name ? m.name : "<unnamed>");
                }
            }

            // Recompute bounds after attribute/index sanitization.
            mesh.MinBounds[0] = mesh.MinBounds[1] = mesh.MinBounds[2] = std::numeric_limits<float>::max();
            mesh.MaxBounds[0] = mesh.MaxBounds[1] = mesh.MaxBounds[2] = std::numeric_limits<float>::lowest();
            for (const auto& v : mesh.Vertices) {
                for (int c = 0; c < 3; ++c) {
                    mesh.MinBounds[c] = std::min(mesh.MinBounds[c], v.Position[c]);
                    mesh.MaxBounds[c] = std::max(mesh.MaxBounds[c], v.Position[c]);
                }
            }

            // If normals are missing, generate smooth per-vertex normals from geometry.
            if (!haveNormals) {
                for (auto& v : mesh.Vertices) {
                    v.Normal[0] = v.Normal[1] = v.Normal[2] = 0.0f;
                }
                const size_t triCount = mesh.Indices.size() / 3;
                for (size_t ti = 0; ti < triCount; ++ti) {
                    const uint32 i0 = mesh.Indices[3 * ti + 0];
                    const uint32 i1 = mesh.Indices[3 * ti + 1];
                    const uint32 i2 = mesh.Indices[3 * ti + 2];
                    const auto& v0 = mesh.Vertices[i0];
                    const auto& v1 = mesh.Vertices[i1];
                    const auto& v2 = mesh.Vertices[i2];
                    const glm::vec3 p0(v0.Position[0], v0.Position[1], v0.Position[2]);
                    const glm::vec3 p1(v1.Position[0], v1.Position[1], v1.Position[2]);
                    const glm::vec3 p2(v2.Position[0], v2.Position[1], v2.Position[2]);
                    const glm::vec3 e1 = p1 - p0;
                    const glm::vec3 e2 = p2 - p0;
                    const glm::vec3 n = glm::cross(e1, e2);
                    const float len2 = glm::dot(n, n);
                    if (len2 < 1e-12f)
                        continue;
                    mesh.Vertices[i0].Normal[0] += n.x;
                    mesh.Vertices[i0].Normal[1] += n.y;
                    mesh.Vertices[i0].Normal[2] += n.z;
                    mesh.Vertices[i1].Normal[0] += n.x;
                    mesh.Vertices[i1].Normal[1] += n.y;
                    mesh.Vertices[i1].Normal[2] += n.z;
                    mesh.Vertices[i2].Normal[0] += n.x;
                    mesh.Vertices[i2].Normal[1] += n.y;
                    mesh.Vertices[i2].Normal[2] += n.z;
                }
                for (auto& v : mesh.Vertices) {
                    const float nx = v.Normal[0];
                    const float ny = v.Normal[1];
                    const float nz = v.Normal[2];
                    const float len2 = nx * nx + ny * ny + nz * nz;
                    if (len2 > 0.0f) {
                        const float invLen = 1.0f / std::sqrt(len2);
                        v.Normal[0] = nx * invLen;
                        v.Normal[1] = ny * invLen;
                        v.Normal[2] = nz * invLen;
                    } else {
                        v.Normal[0] = 0.0f;
                        v.Normal[1] = 1.0f;
                        v.Normal[2] = 0.0f;
                    }
                }
            }

            // glTF leaves a missing TANGENT stream to the client. A normal map reads its tangent frame
            // from the stream, and a layout without one shades with the vertex normal and drops the map
            // (standard_pbr.glsl, HAS_TANGENT), so a primitive with UVs and a normal map, a clear coat
            // normal map or anisotropy (which runs along the tangent) gets a generated frame. It is built
            // from the converted positions and UVs, in the engine's axes.
            // GenerateMeshTangents points the bitangent (cross(N, T) * w) along +dP/dV. glTF's
            // normal textures put green toward -V (their UV origin is the image's top-left), which
            // is where an authored glTF tangent points the bitangent, so the generated handedness
            // is negated to read the map as an authored frame would.
            if (loaderOptions.GenerateMissingTangents && !haveTangents && haveTexcoords && p.material &&
                (p.material->normal_texture.texture ||
                 (p.material->has_clearcoat && p.material->clearcoat.clearcoat_normal_texture.texture) ||
                 p.material->has_anisotropy))
            {
                GenerateMeshTangents(mesh);
                // The two conventions differ by this sign: the generator's w puts B along +dP/dV,
                // an authored glTF tangent's w puts it along -dP/dV. Without the negation every
                // generated glTF frame reads its normal map's green channel inverted
                // (GltfImport.GeneratedTangentsAgreeWithTheAuthoredTangentsOfTheSameMesh).
                for (Vertex& vertex : mesh.Vertices)
                    vertex.Tangent[3] = -vertex.Tangent[3];
            }

            // Determine material index from primitive (default 0).
            if (p.material) {
                const int idx = static_cast<int>(p.material - gltf->materials);
                mesh.MaterialIndex = (idx >= 0 && idx < static_cast<int>(gltf->materials_count))
                                       ? static_cast<uint32>(idx)
                                       : 0u;
            } else {
                mesh.MaterialIndex = 0u;
            }

            // A skinned mesh is drawn by its first node alone.
            for (size_t group = 1; !mesh.IsSkinned() && group < defaultsGroups.size(); ++group) {
                const MorphDefaultsGroup& copyNodes = defaultsGroups[group];
                Mesh copy = mesh;
                std::copy_n(copyNodes.Weights.begin(), copy.MorphTargetDefaultWeights.size(),
                            copy.MorphTargetDefaultWeights.begin());
                copy.SourceNodeIndex = copyNodes.Nodes.front();
                const char* nodeName = gltf->nodes[static_cast<size_t>(copy.SourceNodeIndex)].name;
                copy.SourceNodeName = nodeName ? nodeName : "";
                copy.CopyOfNodeIndex = mesh.SourceNodeIndex;
                storeColumnMajor(restWorld[static_cast<size_t>(copy.SourceNodeIndex)], copy.SourceNodeTransform);
                PlaceOnFurtherNodes(copy, copyNodes.Nodes, restWorld);
                BakeAndNoteUndrivenMorphTargets(copy, mi, undrivenMorphTargets);
                morphDefaultsCopies.push_back(std::move(copy));
            }
            if (!mesh.IsSkinned())
                PlaceOnFurtherNodes(mesh, defaultsGroups.front().Nodes, restWorld);

            BakeAndNoteUndrivenMorphTargets(mesh, mi, undrivenMorphTargets);
            m_Meshes.push_back(std::move(mesh));
        }
    }
    if (leftOutCount > 0) {
        Logger::Log::Info("glTF '{}': no node uses {} of its meshes, the first {}; they are not imported.",
                          PathToUtf8(GetPath()), leftOutCount, firstLeftOut);
        m_ParseOptionsHash = Hashing::Fnv1a64Value(m_ParseOptionsHash, kMeshesLeftOutSalt);
    }
    if (!morphDefaultsCopies.empty())
        m_ParseOptionsHash = Hashing::Fnv1a64Value(m_ParseOptionsHash, kMorphDefaultsCopiesSalt);
    if (nodeDefaultsBakeAnotherBase)
        m_ParseOptionsHash = Hashing::Fnv1a64Value(m_ParseOptionsHash, kNodeMorphDefaultsBakedSalt);
    ReportUndrivenMorphTargets("glTF", GetPath(), undrivenMorphTargets);
    // A changed base shape gets its own cooked LODs and far forms; every other file keeps its key.
    if (undrivenMorphTargets.BaseShapeChanged)
        m_ParseOptionsHash = Hashing::Fnv1a64Value(m_ParseOptionsHash, kUndrivenMorphDefaultsBakedSalt);
    if (skinnedMeshRebased)
        m_ParseOptionsHash = Hashing::Fnv1a64Value(m_ParseOptionsHash, kSkinBindsRebasedSalt);

    // Extract node hierarchy for animation sampling, and skin metadata when present.
    if (nodeCount > 0) {
        using namespace GameEngine::Engine::Renderer;
        SkeletonData* skeleton = RetainOrCreateSkeleton(static_cast<uint32>(nodeCount));
        if (skeleton) {
            skeleton->Parent = std::move(parent);
            skeleton->RestTranslation = std::move(restT);
            skeleton->RestRotation = std::move(restR);
            skeleton->RestScale = std::move(restS);
            skeleton->RestLocalMatrix = std::move(restLocalRM);
            skeleton->BoneCount = static_cast<uint32>(nodeCount);
            skeleton->SourceModelPath = GetPath();

            // Bone names for sample-time name resolution (cross-rig animation).
            skeleton->BoneNames.resize(nodeCount);
            for (size_t i = 0; i < nodeCount; ++i)
            {
                const cgltf_node& node = gltf->nodes[i];
                if (node.name && node.name[0])
                    skeleton->BoneNames[i] = node.name;
            }
            skeleton->BuildBoneNameLookup();

            skeleton->InverseBind.assign(nodeCount * 16u, 0.0f);
            for (size_t nodeIndex = 0; nodeIndex < nodeCount; ++nodeIndex) {
                const size_t offset = nodeIndex * 16u;
                skeleton->InverseBind[offset + 0] = 1.0f;
                skeleton->InverseBind[offset + 5] = 1.0f;
                skeleton->InverseBind[offset + 10] = 1.0f;
                skeleton->InverseBind[offset + 15] = 1.0f;
            }

            if (gltf->skins_count > 0) {
                const cgltf_skin& skin = gltf->skins[0];
                const uint32 jointCount = static_cast<uint32>(skin.joints_count);
                skeleton->SkinJointCount = jointCount;
                skeleton->JointNodes.resize(jointCount);
                // The inverse bind matrices are read per element through cgltf_accessor_read_float from
                // a buffer view whose buffer holds data; without one every joint keeps the identity. A
                // sparse block is not applied: the reader reads nothing from a sparse accessor and
                // leaves the matrix zero.
                const cgltf_buffer_view* inverseBindView =
                    skin.inverse_bind_matrices ? skin.inverse_bind_matrices->buffer_view : nullptr;
                if (inverseBindView && inverseBindView->buffer && inverseBindView->buffer->data) {
                    for (uint32 jointIndex = 0; jointIndex < jointCount; ++jointIndex) {
                        const cgltf_node* jointNode = skin.joints[jointIndex];
                        const int nodeIdx = nodeIndexOf(jointNode);
                        if (nodeIdx < 0)
                            continue;
                        skeleton->JointNodes[jointIndex] = static_cast<uint32>(nodeIdx);
                        float inverseBindMatrix[16]{};
                        cgltf_accessor_read_float(skin.inverse_bind_matrices, jointIndex, inverseBindMatrix, 16);
                        float convertedIbm[16];
                        ModelImport::ConvertColumnMajor16(inverseBindMatrix, axisConversion, 1.0f, convertedIbm);
                        const size_t offset = static_cast<size_t>(nodeIdx) * 16u;
                        std::memcpy(&skeleton->InverseBind[offset], convertedIbm, 16 * sizeof(float));
                    }
                } else {
                    for (uint32 jointIndex = 0; jointIndex < jointCount; ++jointIndex) {
                        const int nodeIdx = nodeIndexOf(skin.joints[jointIndex]);
                        if (nodeIdx >= 0)
                            skeleton->JointNodes[jointIndex] = static_cast<uint32>(nodeIdx);
                    }
                }

                // The joints that only later skins hold follow skins[0]'s, each with its bind in the skeleton's frame.
                for (size_t addedIndex = 0; addedIndex < fileSkins.AddedJointNodes.size(); ++addedIndex) {
                    const uint32 node = fileSkins.AddedJointNodes[addedIndex];
                    skeleton->JointNodes.push_back(node);
                    std::memcpy(&skeleton->InverseBind[static_cast<size_t>(node) * 16u],
                                fileSkins.AddedJointBinds[addedIndex].Data(), 16 * sizeof(float));
                }
                skeleton->SkinJointCount = static_cast<uint32>(skeleton->JointNodes.size());

                if (skin.skeleton) {
                    const int skeletonRootIndex = nodeIndexOf(skin.skeleton);
                    if (skeletonRootIndex >= 0)
                        skeleton->SkeletonRootWorld = Mathematics::Matrix4x4(restWorld[static_cast<size_t>(skeletonRootIndex)]);
                }

                int meshRoot = -1;
                for (size_t nodeIndex = 0; nodeIndex < gltf->nodes_count; ++nodeIndex) {
                    const cgltf_node& node = gltf->nodes[nodeIndex];
                    if (node.mesh && node.skin == &skin) {
                        meshRoot = static_cast<int>(nodeIndex);
                        break;
                    }
                }
                skeleton->MeshRootNode = meshRoot;
                // glTF ignores the transform of a skinned mesh's node: the joints place the mesh. The entity stands
                // at identity, so the palette is World * InverseBind.
                skeleton->MeshRootWorld = Mathematics::Matrix4x4::Identity();
                if (PlaceSkinnedMeshesAtRest(*skeleton, restWorld, m_Meshes))
                    m_ParseOptionsHash = Hashing::Fnv1a64Value(m_ParseOptionsHash, kSkinPlacedAtRestSalt);

                // Per-world runtime state (CompactSkinMatrices, atlas offset) is
                // lazily initialized by SkeletonData::GetOrCreateRuntime().
            }

            if (gltf->animations_count > 0)
            {
                m_HasAnimations = true;
                m_AnimationNames.reserve(gltf->animations_count);
                m_EmbeddedClipGuids.reserve(gltf->animations_count);
                for (size_t ai = 0; ai < gltf->animations_count; ++ai)
                {
                    const cgltf_animation& a = gltf->animations[ai];
                    if (a.name && a.name[0])
                        m_AnimationNames.emplace_back(a.name);
                    else
                        m_AnimationNames.emplace_back("Animation " + std::to_string(ai));

                    // Eagerly load + register the embedded clip into the
                    // runtime ClipStore under a stable derived GUID — same
                    // policy as the FBX loader. See ModelAssetLoadFbx.cpp.
                    const GUID clipGuid = MintEmbeddedClipGuid(static_cast<uint32>(ai));

                    auto clip = std::make_shared<AnimationClip>(clipGuid, GetPath());
                    clip->SetSelectedAnimationIndex(static_cast<uint32>(ai));
                    clip->SetSource(AssetReference(GetGUID(), AssetType::Model, PathToUtf8(GetPath())),
                                    static_cast<uint32>(ai));
                    if (!clip->LoadFromGltf(*gltf, loaderOptions))
                    {
                        Logger::Log::Warning("ModelAsset: failed to load embedded glTF clip {} of '{}'",
                                             ai, GetName());
                    }
                    else if (clip->IsEmpty())
                    {
                        Logger::Log::Warning("ModelAsset: animation '{}' of '{}' has no length and no key, so it "
                                             "cannot play. Add a key to it in the source file, or delete it there.",
                                             m_AnimationNames.back(), GetName());
                    }
                    else
                    {
                        StageOrPublishRuntimeClip(clipGuid, std::move(clip));
                    }
                }
            }

            skeleton->ComputeTopologicalSort();
        }
    }

    // Extract images from glTF (GLB buffer views, data URIs, or external file URIs).
    m_EmbeddedImages.clear();
    if (gltf->images_count > 0) {
        const auto modelDir = GetPath().OnDisk().parent_path();
        m_EmbeddedImages.reserve(gltf->images_count);
        FastHashMap<String, size_t> firstImageOfFile;
        const AssetSourceScope scope;
        for (size_t imageIndex = 0; imageIndex < gltf->images_count; ++imageIndex) {
            const cgltf_image& image = gltf->images[imageIndex];
            EmbeddedImage embeddedImage{};
            embeddedImage.MimeType = image.mime_type ? image.mime_type : "";
            if (image.buffer_view && image.buffer_view->buffer && image.buffer_view->buffer->data) {
                // Embedded in GLB binary buffer
                const auto* bufferView = image.buffer_view;
                if (bufferView->offset + bufferView->size <= bufferView->buffer->size) {
                    const uint8_t* base = static_cast<const uint8_t*>(bufferView->buffer->data) + bufferView->offset;
                    embeddedImage.Data = ByteBuffer::CopyOf({base, bufferView->size});
                }
            }
            else if (image.uri && image.uri[0] != '\0') {
                const std::string_view uriView(image.uri);
                if (IsDataUri(uriView)) {
                    if (!DecodeDataUriImage(uriView, embeddedImage))
                        Logger::Log::Warning("glTF '{}': image {} has a data URI that is not standard base64 "
                                             "(data:<type>;base64,<payload>), so it imports without its bytes; "
                                             "re-export the file with base64-embedded or external images.",
                                             PathToUtf8(GetPath()), imageIndex);
                }
                else {
                    // External file URI — resolve relative to the .gltf file directory
                    const std::optional<std::string> uriText = GltfUriText(uriView);
                    if (!uriText) {
                        Logger::Log::Warning("LoadGLTF: '{}' names image {} by a path that is not UTF-8 ('{}'): the "
                                             "engine reads no file by that name, so the model loads without it. "
                                             "Rename the file, and name it in the model by UTF-8 text.",
                                             PathToUtf8(GetPath()), imageIndex,
                                             RemoveControlCharacters(DecodeJsonStringText(uriView).Text));
                        m_EmbeddedImages.push_back(std::move(embeddedImage));
                        continue;
                    }
                    const auto imagePath = ExternalGltfImageFile(GetPath(), *uriText);
                    if (imagePath.empty()) {
                        Logger::Log::Warning("LoadGLTF: '{}' names image {} by a URL or an absolute path ('{}'), "
                                             "which the load does not read; the model loads without it. Put the file "
                                             "in the project and name it by its path relative to the model.",
                                             PathToUtf8(GetPath()), imageIndex, image.uri);
                        m_EmbeddedImages.push_back(std::move(embeddedImage));
                        continue;
                    }
                    if (!scope.Contains(imagePath)) {
                        scope.WarnFileOutside(GetPath(), imagePath.lexically_normal());
                        m_EmbeddedImages.push_back(std::move(embeddedImage));
                        continue;
                    }
                    const GUID assetGuid = ModelImport::FindTrackedImage(imagePath);
                    if (!assetGuid.IsNull()) {
                        embeddedImage.AssetGuid = assetGuid;
                        m_EmbeddedImages.push_back(std::move(embeddedImage));
                        continue;
                    }
                    if (TakeExternalGltfImage(imagePath, m_EmbeddedImages, firstImageOfFile, embeddedImage.Data)) {
                        if (embeddedImage.Data.Size() != 0)
                            Logger::Log::Debug("LoadGLTF: loaded external texture '{}' ({} bytes)", PathToUtf8(imagePath), embeddedImage.Data.Size());
                        if (embeddedImage.MimeType.empty())
                            embeddedImage.MimeType = MimeFromTextureExtension(imagePath);
                    }
                    else {
                        Logger::Log::Warning("LoadGLTF: external texture not found: '{}' (modelDir='{}')", PathToUtf8(imagePath), PathToUtf8(modelDir));
                    }
                }
            }
            m_EmbeddedImages.push_back(std::move(embeddedImage));
        }
    }

    // Helper: get the image index for a cgltf_texture_view (returns -1 if none).
    auto imageIndexOf = [&](const cgltf_texture_view& tv) -> int {
        if (!tv.texture || !tv.texture->image) return -1;
        auto idx = static_cast<int>(tv.texture->image - gltf->images);
        if (idx < 0 || idx >= static_cast<int>(gltf->images_count)) return -1;
        return idx;
    };

    // Extract materials (glTF-level)
    m_Materials.clear();
    if (gltf->materials_count > 0) {
        m_Materials.reserve(gltf->materials_count);
        // The materials with extension textures that have no slot, each with those textures: one line for the model.
        std::string unslottedMaterials;
        // The materials whose textures read a UV set the loader does not read, likewise.
        std::string otherUvSetMaterials;
        for (size_t i = 0; i < gltf->materials_count; ++i) {
            const cgltf_material& m = gltf->materials[i];
            ImportedMaterialData mat{};
            mat.Name = m.name ? m.name : "Material";
            mat.DoubleSided = m.double_sided;
            switch (m.alpha_mode) {
                case cgltf_alpha_mode_mask:  mat.AlphaMode = AlphaMode::Mask;  break;
                case cgltf_alpha_mode_blend: mat.AlphaMode = AlphaMode::Blend; break;
                default:                      mat.AlphaMode = AlphaMode::Opaque; break;
            }
            mat.AlphaCutoff = (float)m.alpha_cutoff;

            // Populate basic PBR parameters from glTF metallic-roughness block
            const cgltf_pbr_metallic_roughness& pbr = m.pbr_metallic_roughness;
            // baseColorFactor is RGBA
            mat.DiffuseColor[0] = (float)pbr.base_color_factor[0];
            mat.DiffuseColor[1] = (float)pbr.base_color_factor[1];
            mat.DiffuseColor[2] = (float)pbr.base_color_factor[2];
            mat.DiffuseColor[3] = (float)pbr.base_color_factor[3];
            mat.Metallic = (float)pbr.metallic_factor;
            mat.Roughness = (float)pbr.roughness_factor;

            // Emission per the glTF specification: emissiveFactor (default black) times
            // the sRGB emissiveTexture (white when absent, alpha ignored) times
            // KHR_materials_emissive_strength (default 1). The bridge maps 1.0 to
            // reference white.
            const float emissiveStrength = m.has_emissive_strength ? m.emissive_strength.emissive_strength : 1.0f;
            for (int c = 0; c < 3; ++c)
                mat.EmissiveColor[c] = m.emissive_factor[c] * emissiveStrength;

            // Texture references (stored as "__embedded:<imageIndex>").
            AssignEmbeddedTextureRefs(mat, m_EmbeddedImages,
                imageIndexOf(pbr.base_color_texture),
                imageIndexOf(m.normal_texture),
                imageIndexOf(pbr.metallic_roughness_texture),
                imageIndexOf(m.emissive_texture),
                imageIndexOf(m.occlusion_texture));
            mat.DiffuseTextureTransform = TextureViewTransform(pbr.base_color_texture);
            mat.NormalTextureTransform = TextureViewTransform(m.normal_texture);
            mat.SpecularTextureTransform = TextureViewTransform(pbr.metallic_roughness_texture);
            mat.EmissiveTextureTransform = TextureViewTransform(m.emissive_texture);
            mat.OcclusionTextureTransform = TextureViewTransform(m.occlusion_texture);
            std::string otherUvSets;
            AppendOtherUvSet(otherUvSets, pbr.base_color_texture, "baseColorTexture");
            AppendOtherUvSet(otherUvSets, m.normal_texture, "normalTexture");
            AppendOtherUvSet(otherUvSets, pbr.metallic_roughness_texture, "metallicRoughnessTexture");
            AppendOtherUvSet(otherUvSets, m.emissive_texture, "emissiveTexture");
            AppendOtherUvSet(otherUvSets, m.occlusion_texture, "occlusionTexture");
            if (m.has_clearcoat)
                AppendOtherUvSet(otherUvSets, m.clearcoat.clearcoat_normal_texture, "clearcoatNormalTexture");
            if (!otherUvSets.empty())
                otherUvSetMaterials += std::string(otherUvSetMaterials.empty() ? "" : "; ") + "'" +
                                       std::string(mat.Name.c_str()) + "' (" + otherUvSets + ")";
            // The surfaces have no occlusion strength input: the map applies at full strength.
            if (m.occlusion_texture.texture && m.occlusion_texture.scale != 1.0f)
                Logger::Log::Info("glTF '{}': material '{}' sets occlusion strength {}, which this engine ignores; "
                                  "its occlusion map applies at full strength.",
                                  PathToUtf8(GetPath()), mat.Name, m.occlusion_texture.scale);

            ReadMaterialExtensions(m, mat);
            if (m.has_clearcoat && imageIndexOf(m.clearcoat.clearcoat_normal_texture) >= 0) {
                mat.CoatNormalTexture = ImageTextureRef(m_EmbeddedImages, imageIndexOf(m.clearcoat.clearcoat_normal_texture));
                mat.CoatNormalTextureTransform = TextureViewTransform(m.clearcoat.clearcoat_normal_texture);
            }
            if (const std::string unslotted = UnslottedExtensionTextures(m); !unslotted.empty())
                unslottedMaterials += std::string(unslottedMaterials.empty() ? "" : "; ") + "'" +
                                      std::string(mat.Name.c_str()) + "' (" + unslotted + ")";

            m_Materials.push_back(std::move(mat));
        }
        if (!unslottedMaterials.empty())
            Logger::Log::Info("glTF '{}': materials with textures this engine's material has no slot for: {}; "
                              "their factors apply alone.",
                              PathToUtf8(GetPath()), unslottedMaterials);
        if (!otherUvSetMaterials.empty())
            Logger::Log::Warning("glTF '{}': materials with textures on a UV set this engine does not read: {}; "
                                 "those textures are sampled on TEXCOORD_0.",
                                 PathToUtf8(GetPath()), otherUvSetMaterials);
    } else {
        ImportedMaterialData mat{}; mat.Name = "DefaultMaterial"; mat.DiffuseColor[0]=mat.DiffuseColor[1]=mat.DiffuseColor[2]=0.8f; mat.DiffuseColor[3]=1.0f; m_Materials.push_back(mat);
    }

    // Assemble MSFT_lod authored LOD chains (the highest-priority authored source)
    // BEFORE the by-material merge — which would otherwise flatten the co-located
    // LOD alternates into one mesh — and before ConsumeLodSuffixFamilies runs on
    // return (MSFT_lod wins the source priority). cgltf v1.15 does not decode
    // MSFT_lod, so each MSFT_lod node arrives as a raw-JSON extension blob; the
    // lower-detail nodes' submeshes are consumed into the LOD0 node's submeshes and
    // never emitted standalone. Coverage comes from the LOD0 node's extras.
    if (gltf->nodes_count > 0)
    {
        Vector<MsftLodGroup> msftGroups;
        for (size_t ni = 0; ni < gltf->nodes_count; ++ni)
        {
            const cgltf_node& node = gltf->nodes[ni];
            const cgltf_extension* lodExt = nullptr;
            for (size_t ei = 0; ei < node.extensions_count; ++ei)
                if (node.extensions[ei].name &&
                    std::strcmp(node.extensions[ei].name, "MSFT_lod") == 0)
                {
                    lodExt = &node.extensions[ei];
                    break;
                }
            if (!lodExt || !lodExt->data)
                continue;

            Vector<int32> ids;
            if (!ParseMsftLodIds(lodExt->data, ids))
            {
                Logger::Log::Warning("LoadGLTF[{}]: node {} MSFT_lod blob malformed or empty; "
                                     "skipping.", GetName(), ni);
                continue;
            }

            MsftLodGroup group;
            group.Lod0Node = static_cast<int32>(ni);
            group.LowerNodes = std::move(ids);
            if (node.extras.data)
                ParseMsftScreenCoverage(node.extras.data, group.Coverage);
            msftGroups.push_back(std::move(group));
        }
        if (!msftGroups.empty())
            AssembleMsftLodChains(m_Meshes, msftGroups, GetName());
    }

    // Merge static primitives sharing a material into single meshes when the
    // model has no skinning data and no embedded animations. Drops thousands
    // of tiny draws to ~one-per-material for high-fragmentation assets
    // (architectural / city dumps).
    //
    // Excluding skins_count > 0 (not just animations) is important: a glTF
    // exported with a leftover armature can have no animations but still
    // place non-skinned meshes under node carriers in ModelEntityFactory.
    // Merging those drops the SourceNodeIndex link and silently breaks any animator hot-attached later.
    if (gltf->animations_count == 0 && gltf->skins_count == 0)
        MergeStaticPrimitivesByMaterial(m_Meshes, PathToUtf8(GetPath()), kMaxMergedGltfVertices);

    // The copies come after the merge, which reorders the list and counts it, so each other mesh has the number it
    // has in the same file without copies, the number a saved MeshRenderer.meshId holds. An MSFT_lod chain finds a
    // node's meshes by SourceNodeIndex, so it does not take a copy, as it takes no further placement.
    for (Mesh& copy : morphDefaultsCopies)
        m_Meshes.push_back(std::move(copy));

    return !m_Meshes.empty();
#else
    Logger::Log::Warning("GLTF/GLB loading requires cgltf. Falling back: {}", GetName());
    return false;
#endif
}

} // namespace GameEngine
