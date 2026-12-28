#include "Assets/ModelAsset.h"
#include "ModelAssetLoadFbx.h"
#include "AssetSourceScope.h"
#include "AssetCore/AssetTypes.h"
#include "Assets/AssetRegistry.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Assets/AlphaCutoffThreshold.h"
#include "Assets/AlphaUVFootprint.h"
#include "Assets/AnimationClip.h"
#include "Assets/AuthoredLodImport.h"
#include "Assets/FbxLoaderOptions.h"
#include "Assets/TextureAsset.h"
#include "Assets/TextureCook.h"
#include "Assets/Textures/EmbeddedTextureUses.h"
#include "Assets/Textures/TextureMimeType.h"
#include "FbxAxisConversion.h"
#include "FbxEmission.h"
#include "ModelImageReference.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector2.h"
#include "SkinBindRebase.h"
#include "SparseMorphTarget.h"
#include "UndrivenMorphDefaults.h"
#include "Core/Engine.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"
#include "Types/Fnv1a.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"
#include "Image/Decode.h"
#include "Image/Encode.h"
#include "Logger/Logger.h"

#include "ECSModules/Rendering/SkeletonStore.h"

#include <ufbx.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace GameEngine
{

namespace
{

// Engine convention is +X right, +Y up, +Z forward, left-handed. FBX files
// can be Y-up or Z-up (and can disagree about which axis is "front"), so we
// load raw ufbx data and apply one consistent source->engine conversion to
// vertices, bone TRS, IBMs, and animation keys. Keeping the conversion on our
// side avoids ufbx splitting axis normalization between root nodes and
// geometry, which would mismatch during skinning evaluation.
//
// AnimationClip.cpp uses this same ModelImport conversion. Do not fork it.

using FbxAxisConversion = ModelImport::AxisConversion;

ufbx_vec3 ConvertFbxVec3(const ufbx_vec3& v, const FbxAxisConversion& c, float scale)
{
    return FbxImport::ConvertVec3(v, c, scale);
}

struct VertexDedupKey
{
    uint32_t pos = 0;
    uint32_t nrm = 0;
    uint32_t uv0 = 0;
    uint32_t uv1 = 0;
    uint32_t uv2 = 0;
    uint32_t uv3 = 0;
    uint32_t uv4 = 0;
    uint32_t uv5 = 0;
    uint32_t uv6 = 0;
    uint32_t uv7 = 0;
    uint32_t tangent = 0;
    uint32_t bitangent = 0;
    uint32_t color = 0;

    bool operator==(const VertexDedupKey& other) const
    {
        return pos == other.pos
            && nrm == other.nrm
            && uv0 == other.uv0
            && uv1 == other.uv1
            && uv2 == other.uv2
            && uv3 == other.uv3
            && uv4 == other.uv4
            && uv5 == other.uv5
            && uv6 == other.uv6
            && uv7 == other.uv7
            && tangent == other.tangent
            && bitangent == other.bitangent
            && color == other.color;
    }
};

struct VertexDedupKeyHash
{
    size_t operator()(const VertexDedupKey& key) const noexcept
    {
        uint64_t hash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, key.pos);
        hash = Hashing::Fnv1a64Value(hash, key.nrm);
        hash = Hashing::Fnv1a64Value(hash, key.uv0);
        hash = Hashing::Fnv1a64Value(hash, key.uv1);
        hash = Hashing::Fnv1a64Value(hash, key.uv2);
        hash = Hashing::Fnv1a64Value(hash, key.uv3);
        hash = Hashing::Fnv1a64Value(hash, key.uv4);
        hash = Hashing::Fnv1a64Value(hash, key.uv5);
        hash = Hashing::Fnv1a64Value(hash, key.uv6);
        hash = Hashing::Fnv1a64Value(hash, key.uv7);
        hash = Hashing::Fnv1a64Value(hash, key.tangent);
        hash = Hashing::Fnv1a64Value(hash, key.bitangent);
        hash = Hashing::Fnv1a64Value(hash, key.color);
        return static_cast<size_t>(hash);
    }
};

ufbx_vec3 ConvertFbxScale(const ufbx_vec3& v, const FbxAxisConversion& c)
{
    return FbxImport::ConvertScale(v, c);
}

ufbx_quat ConvertFbxQuat(const ufbx_quat& q, const FbxAxisConversion& c)
{
    return FbxImport::ConvertQuat(q, c);
}

void StoreUfbxMatrixAsColumnMajorTargetSpace(const ufbx_matrix& m,
                                             const FbxAxisConversion& c,
                                             float s,
                                             float* out16)
{
    FbxImport::StoreMatrixColumnMajor(m, c, s, out16);
}

void StoreIdentityColumnMajor(float* out16)
{
    std::memset(out16, 0, 16 * sizeof(float));
    out16[0] = out16[5] = out16[10] = out16[15] = 1.0f;
}

// The bone of one skin cluster and its inverse bind in engine axes, for its mesh's node-local vertices.
struct ClusterBind
{
    uint32 Bone = 0;
    bool BoundByEarlierMesh = false;
    Mathematics::Matrix4x4 Bind;
};

// Writes the binds of one mesh's clusters into `skeleton`. A bone that no earlier mesh binds takes the cluster's
// bind, moved into the skeleton's frame when the mesh is rebased. A bone that an earlier mesh binds takes the
// cluster's bind only when the two agree, else it keeps the earlier bind. Returns how the mesh's binds meet.
SkinBindMatch WriteClusterBinds(Animation::SkeletonData& skeleton, std::span<const ClusterBind> clusters)
{
    std::vector<SkinBindPair> sharedBinds;
    for (const ClusterBind& cluster : clusters)
    {
        if (cluster.BoundByEarlierMesh)
            sharedBinds.push_back(
                {Mathematics::Matrix4x4::FromColumnMajor(skeleton.InverseBind.data() + cluster.Bone * 16u), cluster.Bind});
    }
    const SkinBindMatch match = MatchSkinBinds(sharedBinds);
    const glm::mat4 inverseRebase = glm::inverse(match.Rebase.GetGLM());
    for (const ClusterBind& cluster : clusters)
    {
        float* bind = skeleton.InverseBind.data() + static_cast<size_t>(cluster.Bone) * 16u;
        if (!cluster.BoundByEarlierMesh)
        {
            const Mathematics::Matrix4x4 moved =
                match.Fit == SkinBindFit::Rebased ? Mathematics::Matrix4x4(cluster.Bind.GetGLM() * inverseRebase)
                                                  : cluster.Bind;
            std::memcpy(bind, moved.Data(), 16 * sizeof(float));
        }
        else if (match.Fit == SkinBindFit::Same)
        {
            std::memcpy(bind, cluster.Bind.Data(), 16 * sizeof(float));
        }
        skeleton.SkinBoundBones[cluster.Bone] = 1u;
    }
    return match;
}

struct SkeletonCleanupStats
{
    uint32 parentFixes = 0;
    uint32 translationFixes = 0;
    uint32 rotationFixes = 0;
    uint32 scaleFixes = 0;
    uint32 matrixFixes = 0;
};

SkeletonCleanupStats SanitizeImportedSkeleton(std::vector<int32>& parent,
                                               std::vector<float>& restT,
                                               std::vector<float>& restR,
                                               std::vector<float>& restS,
                                               std::vector<float>& restLocalRM,
                                               uint32 boneCount)
{
    SkeletonCleanupStats stats{};

    for (uint32 i = 0; i < boneCount && i < parent.size(); ++i)
    {
        const int32 p = parent[i];
        if (p < 0)
            continue;
        if (p == static_cast<int32>(i) || static_cast<uint32>(p) >= boneCount)
        {
            parent[i] = -1;
            ++stats.parentFixes;
            continue;
        }

        int32 cursor = p;
        uint32 depth = 0;
        bool cycle = false;
        while (cursor >= 0)
        {
            if (static_cast<uint32>(cursor) >= boneCount || depth++ > boneCount)
            {
                cycle = true;
                break;
            }
            if (cursor == static_cast<int32>(i))
            {
                cycle = true;
                break;
            }
            cursor = parent[static_cast<size_t>(cursor)];
        }
        if (cycle)
        {
            parent[i] = -1;
            ++stats.parentFixes;
        }
    }

    for (uint32 i = 0; i < boneCount; ++i)
    {
        for (uint32 c = 0; c < 3 && i * 3u + c < restT.size(); ++c)
        {
            float& v = restT[i * 3u + c];
            if (!std::isfinite(v))
            {
                v = 0.0f;
                ++stats.translationFixes;
            }
        }

        if (i * 4u + 3 < restR.size())
        {
            float* q = restR.data() + i * 4u;
            const float lenSq = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
            if (!std::isfinite(lenSq) || lenSq < 1e-12f)
            {
                q[0] = q[1] = q[2] = 0.0f;
                q[3] = 1.0f;
                ++stats.rotationFixes;
            }
            else
            {
                const float invLen = 1.0f / std::sqrt(lenSq);
                q[0] *= invLen;
                q[1] *= invLen;
                q[2] *= invLen;
                q[3] *= invLen;
            }
        }

        for (uint32 c = 0; c < 3 && i * 3u + c < restS.size(); ++c)
        {
            float& v = restS[i * 3u + c];
            if (!std::isfinite(v) || std::abs(v) < 1e-8f)
            {
                v = 1.0f;
                ++stats.scaleFixes;
            }
        }

        if (i * 16u + 15 < restLocalRM.size())
        {
            float* m = restLocalRM.data() + i * 16u;
            bool valid = true;
            for (uint32 c = 0; c < 16; ++c)
                valid = valid && std::isfinite(m[c]);
            if (!valid)
            {
                StoreIdentityColumnMajor(m);
                ++stats.matrixFixes;
            }
            else
            {
                m[3] = m[7] = m[11] = 0.0f;
                m[15] = 1.0f;
            }
        }
    }

    return stats;
}

void AddVertexInfluence(uint16_t* jointOut, float* weightOut, size_t maxInfluences, uint32 boneIndex, float w)
{
    if (w <= 1e-8f)
        return;

    size_t smallest = 0;
    for (size_t k = 1; k < maxInfluences; ++k)
    {
        if (weightOut[k] < weightOut[smallest])
            smallest = k;
    }

    float sum = 0.0f;
    for (size_t k = 0; k < maxInfluences; ++k)
        sum += weightOut[k];
    if (sum < 1e-6f)
    {
        for (size_t k = 0; k < maxInfluences; ++k)
        {
            if (weightOut[k] < 1e-6f)
            {
                jointOut[k] = static_cast<uint16_t>(boneIndex);
                weightOut[k] = w;
                return;
            }
        }
    }

    if (w > weightOut[smallest])
    {
        jointOut[smallest] = static_cast<uint16_t>(boneIndex);
        weightOut[smallest] = w;
    }
}

void NormalizeWeights(float* w, size_t maxInfluences)
{
    float sum = 0.0f;
    for (size_t k = 0; k < maxInfluences; ++k)
        sum += w[k];
    if (sum > 1e-6f)
    {
        const float inv = 1.0f / sum;
        for (size_t k = 0; k < maxInfluences; ++k)
            w[k] *= inv;
    }
    else
    {
        w[0] = 1.0f;
        for (size_t k = 1; k < maxInfluences; ++k)
            w[k] = 0.0f;
    }
}

// FBX texture paths are notoriously unreliable: most exporters embed the
// authoring machine's absolute path (Dropbox/network share/etc.) which won't
// exist on the build machine, plus a relative path that's correct only if
// the artist's working layout was preserved. Real-world game assets often
// store textures in a shared `Textures/` folder several directory levels
// away from the FBX itself (e.g. POLYGON_ElvenRealm/Textures/* with the
// FBXes in POLYGON_ElvenRealm/FBX/Characters/...).
//
// Resolution strategy, applied in order until a hit:
//   1. The absolute path written into the FBX (works on the authoring machine).
//   2. `<modelDir>/<relativePath>` and `<modelDir>/<ufbx-resolved-filename>`.
//   3. Walk up from `modelDir` toward the filesystem root and at each level
//      recursively scan known texture-bearing directory names (Textures/,
//      Materials/, Maps/) for the basename. Extension-swap so a `.psd`
//      authored reference picks up the shipped `.png/.jpg/.tga` instead.
//
// The walk-up + recursive-search step is bounded (max upward levels and max
// recursion depth) so a misconfigured load doesn't traverse the whole disk.

namespace
{
constexpr int    kTextureSearchMaxAscend = 8; // levels above modelDir to walk
constexpr int    kTextureSearchMaxRecurse = 4; // depth into Textures/ etc.
constexpr const char* const kTextureBearingDirs[] = {
    "Textures", "textures", "Texture", "texture",
    "Materials", "materials", "Material", "material",
    "Maps", "maps", "Map", "map",
};
// The extensions that a search tries for a texture's stem, in order of preference. Each is a picture that the model's
// image decode (Image::Decode8) reads.
constexpr const char* const kTextureExtensionFallbacks[] = {
    ".png", ".jpg", ".jpeg", ".tga", ".bmp", ".hdr",
};

bool BasenameMatchesIgnoringExtension(const std::filesystem::path& candidate,
                                      const std::string& wantStem)
{
    return EqualsIgnoreCase(PathToUtf8(candidate.stem()), wantStem);
}

// The kind of map that a material slot reads, or that a texture file's name suffix states.
enum class FbxMapKind : uint8
{
    Color,
    Normal,
    Specular,
    Emissive,
    Occlusion,
    Roughness,
    Metallic,
    Opacity,
    Height,
};

// A texture object and the kind of the slot that reads it.
using FbxTextureUse = std::pair<const ufbx_texture*, FbxMapKind>;

// Name suffixes that state a map kind, in lower case. Single letters are only the common ones (_C, _D, _N, _R, _M, _E, _S):
// a variant letter such as _A or _B states no kind.
struct FbxMapSuffix
{
    std::string_view Suffix;
    FbxMapKind Kind;
};
constexpr FbxMapSuffix kFbxMapSuffixes[] = {
    {"c", FbxMapKind::Color},         {"d", FbxMapKind::Color},          {"col", FbxMapKind::Color},
    {"color", FbxMapKind::Color},     {"colour", FbxMapKind::Color},     {"albedo", FbxMapKind::Color},
    {"basecolor", FbxMapKind::Color}, {"diffuse", FbxMapKind::Color},    {"diff", FbxMapKind::Color},
    {"n", FbxMapKind::Normal},        {"nrm", FbxMapKind::Normal},       {"nor", FbxMapKind::Normal},
    {"norm", FbxMapKind::Normal},     {"normal", FbxMapKind::Normal},    {"normalmap", FbxMapKind::Normal},
    {"s", FbxMapKind::Specular},      {"spec", FbxMapKind::Specular},    {"specular", FbxMapKind::Specular},
    {"e", FbxMapKind::Emissive},      {"emissive", FbxMapKind::Emissive}, {"emission", FbxMapKind::Emissive},
    {"ao", FbxMapKind::Occlusion},    {"occ", FbxMapKind::Occlusion},    {"occlusion", FbxMapKind::Occlusion},
    {"r", FbxMapKind::Roughness},     {"rough", FbxMapKind::Roughness},  {"roughness", FbxMapKind::Roughness},
    {"m", FbxMapKind::Metallic},      {"metal", FbxMapKind::Metallic},   {"metallic", FbxMapKind::Metallic},
    {"metalness", FbxMapKind::Metallic}, {"opacity", FbxMapKind::Opacity}, {"alpha", FbxMapKind::Opacity},
    {"height", FbxMapKind::Height},   {"disp", FbxMapKind::Height},      {"displacement", FbxMapKind::Height},
};

// The bytes that end a part of an FBX texture file's name.
constexpr std::string_view kFbxNameSeparators = "_-.";

// The map kind that the last known part of `tail` states (parts split at '_', '-' or '.'), or none.
std::optional<FbxMapKind> MapKindNamedBySuffix(std::string_view tail)
{
    std::optional<FbxMapKind> kind;
    for (const std::string_view part : SplitAtAnyOf(tail, kFbxNameSeparators))
        for (const FbxMapSuffix& known : kFbxMapSuffixes)
            if (EqualsIgnoreCase(part, known.Suffix)) kind = known.Kind;
    return kind;
}

// The lower-case user-facing name of a map kind, for a log line.
std::string_view FbxMapKindName(FbxMapKind kind)
{
    switch (kind)
    {
    case FbxMapKind::Color: return "color";
    case FbxMapKind::Normal: return "normal";
    case FbxMapKind::Specular: return "specular";
    case FbxMapKind::Emissive: return "emissive";
    case FbxMapKind::Occlusion: return "occlusion";
    case FbxMapKind::Roughness: return "roughness";
    case FbxMapKind::Metallic: return "metallic";
    case FbxMapKind::Opacity: return "opacity";
    case FbxMapKind::Height: return "height";
    }
    return "unknown";
}

// The format of a picture that the engine does not read as a texture (DDS, TIFF, WebP, OpenEXR, or a name without an
// extension), else empty. The not-found warning names such a file when the searches find only it. The asset types call
// `.exr` a texture, but no decoder reads it.
std::string_view RefusedPictureFormat(const std::filesystem::path& p)
{
    const std::string ext = LowerCaseExtension(p);
    if (ext.empty())
        return "a file without an extension";
    if (ext == ".tif" || ext == ".tiff")
        return "TIFF";
    if (ext == ".webp")
        return "WebP";
    if (ext == ".exr")
        return "OpenEXR";
    return FindUnsupportedTextureExtensionFormat(ext);
}

// A picture that the engine reads: a file it imports as a texture, or a source its texture cook decodes. A material,
// or a picture in a format that the engine refuses (RefusedPictureFormat), is not one.
bool IsTextureFileExtension(const std::filesystem::path& p)
{
    const std::string ext = LowerCaseExtension(p);
    return RefusedPictureFormat(p).empty() &&
           (GetAssetTypeFromExtension(ext) == AssetType::Texture || IsTextureCookSourceExtension(ext));
}

// The folder listings of the texture searches of one FBX load, or of one list of an FBX's texture files: each folder is
// listed once (ListContentOrDiskFolder). Where the file system ignores letter case (IsCaseSensitive), two spellings
// that differ only in ASCII letter case are one folder. The listings do not see a change to a folder after its listing.
class FolderListings
{
public:
    // The listing of `folder`. A node map keeps it at its address while a walk lists the folder's subfolders.
    const FileSystem::FolderListing& Of(const std::filesystem::path& folder)
    {
        std::string key = PathToUtf8(folder.lexically_normal());
        if (!FileSystem::IsCaseSensitive())
            key = ToLowerAscii(key);
        const auto [entry, added] = m_Listings.try_emplace(std::move(key));
        if (added)
            entry->second = FileSystem::ListContentOrDiskFolder(folder);
        return entry->second;
    }

private:
    std::unordered_map<std::string, FileSystem::FolderListing> m_Listings;
};

// The state of one texture search: the load's folder listings, and the first file of the wanted name in a format that
// the engine refuses (RefusedPictureFormat).
struct TextureSearch
{
    FolderListings& Listings;
    std::filesystem::path Refused;
};

// Keeps `file`, of the wanted name but not a texture file, as the search's refused file if it is the first.
void NoteRefusedPicture(const std::filesystem::path& file, TextureSearch& search)
{
    if (search.Refused.empty() && !RefusedPictureFormat(file).empty())
        search.Refused = file;
}

// How well a file named `wantStem`, a separator and a suffix fits a slot of `wantKind`, by its name only: 2 when the
// suffix states that kind, 1 when it states no kind and the slot is Color, 0 when it does not match.
int StemPrefixMatchRank(const std::filesystem::path& file, std::string_view wantStem, FbxMapKind wantKind)
{
    const std::string stem = PathToUtf8(file.stem());
    if (stem.size() <= wantStem.size() || !StartsWithIgnoreCase(stem, wantStem))
        return 0;
    const char separator = stem[wantStem.size()];
    if (kFbxNameSeparators.find(separator) == std::string_view::npos)
        return 0;
    const std::optional<FbxMapKind> named = MapKindNamedBySuffix(std::string_view(stem).substr(wantStem.size() + 1));
    if (named)
        return *named == wantKind ? 2 : 0;
    return wantKind == FbxMapKind::Color ? 1 : 0;
}

// `stem` without its last `_<part>`, or empty when no `_`, `-` or `.` stays in the rest (`Wood_01_A` gives
// `Wood_01`; `T_BaseORM` gives nothing, so a search does not take every `T_` file).
std::string StemWithoutLastPart(const std::string& stem)
{
    const size_t lastUnderscore = stem.rfind('_');
    if (lastUnderscore == std::string::npos || stem.find_first_of(kFbxNameSeparators) >= lastUnderscore)
        return {};
    return stem.substr(0, lastUnderscore);
}

// The first picture under `root` whose stem is `wantStem`, ASCII letter case ignored. The folders are listed from the
// disk and the game's packed content, once in one search, and each is read in name order; subfolders are searched
// only when the folder has no match.
std::filesystem::path FindTextureRecursive(const std::filesystem::path& root,
                                            const std::string& wantStem,
                                            int depthRemaining,
                                            TextureSearch& search)
{
    if (depthRemaining < 0)
        return {};
    const FileSystem::FolderListing& listing = search.Listings.Of(root);
    for (const std::filesystem::path& file : listing.Files)
    {
        if (!BasenameMatchesIgnoringExtension(file, wantStem))
            continue;
        if (IsTextureFileExtension(file))
            return file;
        NoteRefusedPicture(file, search);
    }
    if (depthRemaining > 0)
        for (const std::filesystem::path& folder : listing.Folders)
            if (auto found = FindTextureRecursive(folder, wantStem, depthRemaining - 1, search); !found.empty())
                return found;
    return {};
}

// A picture under `root` that StemPrefixMatchRank accepts. In one folder the highest rank wins, then the first name.
// The folders are listed as FindTextureRecursive lists them; subfolders are searched only when the folder has no match.
std::filesystem::path FindTextureByStemPrefix(const std::filesystem::path& root,
                                                const std::string& wantStem,
                                                FbxMapKind wantKind,
                                                int depthRemaining,
                                                TextureSearch& search)
{
    if (depthRemaining < 0)
        return {};
    const FileSystem::FolderListing& listing = search.Listings.Of(root);
    const std::filesystem::path* best = nullptr;
    int bestRank = 0;
    for (const std::filesystem::path& file : listing.Files)
    {
        const int rank = StemPrefixMatchRank(file, wantStem, wantKind);
        if (rank > 0 && !IsTextureFileExtension(file))
        {
            NoteRefusedPicture(file, search);
            continue;
        }
        // The files come in name order: of two with one rank the first stays.
        if (rank > bestRank)
        {
            best = &file;
            bestRank = rank;
        }
    }
    if (best)
        return *best;
    if (depthRemaining > 0)
        for (const std::filesystem::path& folder : listing.Folders)
            if (auto found = FindTextureByStemPrefix(folder, wantStem, wantKind, depthRemaining - 1, search);
                !found.empty())
                return found;
    return {};
}

// The files a texture search may read: those in the project, or, to name a file outside the project in a warning,
// those on the drive of an asset source (for a share, its server).
enum class SearchBound
{
    Project,
    SourceDrives,
};

// True when a search with `bound` may read the file or folder `p`.
bool MayRead(const std::filesystem::path& p, const AssetSourceScope& scope, SearchBound bound)
{
    return bound == SearchBound::Project ? scope.Contains(p) : scope.IsOnSourceDrive(p);
}

// `candidate` when `bound` lets the search read it and the game's packed content or the disk has the file, or the
// AssetDatabase tracks it at that absolute path (a package can ship the cooked payload without the source), else
// empty. It tests the bound before any file access.
std::filesystem::path KnownFileInScope(const std::filesystem::path& candidate, const AssetSourceScope& scope,
                                       SearchBound bound)
{
    if (candidate.empty() || !MayRead(candidate, scope, bound))
        return {};
    if (FileSystem::ContentOrDiskHasFile(candidate) || ModelImport::IsTrackedImage(candidate))
        return candidate;
    return {};
}

// The file that a texture names at `candidate`, as KnownFileInScope finds it, when it is a picture the engine reads. A
// name in another format (`Wood.dds`) gives the first picture of its stem in the same folder (`Wood.png`), and the
// search keeps the named file for the warning if it exists.
std::filesystem::path PictureInScope(const std::filesystem::path& candidate, const AssetSourceScope& scope,
                                     SearchBound bound, TextureSearch& search)
{
    if (IsTextureFileExtension(candidate))
        return KnownFileInScope(candidate, scope, bound);
    if (!candidate.has_stem())
        return {};
    if (!KnownFileInScope(candidate, scope, bound).empty())
        NoteRefusedPicture(candidate, search);
    for (const char* extension : kTextureExtensionFallbacks)
    {
        std::filesystem::path twin = candidate;
        if (auto found = KnownFileInScope(twin.replace_extension(extension), scope, bound); !found.empty())
            return found;
    }
    return {};
}

// True when the walk up may go on at `level`: `bound` lets the search read its first texture folder. In the project
// that is so for a level in an asset source and for a source's root, but not above it.
bool WalkMaySearch(const std::filesystem::path& level, const AssetSourceScope& scope, SearchBound bound)
{
    return MayRead(level / kTextureBearingDirs[0], scope, bound);
}

// The path that a ufbx string names. ufbx strings are UTF-8.
std::filesystem::path PathFromUfbxString(const ufbx_string& text)
{
    return PathFromUtf8(std::string_view(text.data ? text.data : "", text.length));
}

// The search of ResolveTextureOnDisk for a slot of map kind `kind`. It reads no candidate and walks into no folder
// that `bound` does not let it read. The folder searches list the disk and the packed content through `search`, and
// set `foundByWalk`.
std::filesystem::path SearchTextureOnDisk(const ufbx_texture* texture,
                                          const std::filesystem::path& modelDir,
                                          FbxMapKind kind,
                                          const AssetSourceScope& scope,
                                          SearchBound bound,
                                          bool& foundByWalk,
                                          TextureSearch& search)
{
    foundByWalk = false;
    if (!texture)
        return {};

    // 1. Absolute path the FBX was exported with.
    if (texture->absolute_filename.length > 0)
    {
        if (auto found = PictureInScope(PathFromUfbxString(texture->absolute_filename), scope, bound, search);
            !found.empty())
            return found;
    }
    // 2. Relative path resolved against the model directory.
    if (!modelDir.empty() && texture->relative_filename.length > 0)
    {
        if (auto found = PictureInScope(modelDir / PathFromUfbxString(texture->relative_filename), scope, bound, search);
            !found.empty())
            return found;
    }
    // 3. ufbx's resolved `filename` (already relative to load opts).
    if (!modelDir.empty() && texture->filename.length > 0)
    {
        if (auto found = PictureInScope(modelDir / PathFromUfbxString(texture->filename), scope, bound, search);
            !found.empty())
            return found;
        if (auto found = PictureInScope(PathFromUfbxString(texture->filename), scope, bound, search); !found.empty())
            return found;
    }
    if (modelDir.empty() || texture->filename.length == 0)
        return {};

    const std::filesystem::path file = PathFromUfbxString(texture->filename).filename();
    if (auto found = PictureInScope(modelDir / file, scope, bound, search); !found.empty())
        return found;

    // 4. Walk up the directory tree. At each level look for one of the
    // known texture-bearing directory names and recursively search inside.
    // Try the original filename first, then extension-swapped variants
    // (e.g. .psd → .png) since shipped assets are usually game-ready.
    const std::string wantStem = PathToUtf8(file.stem());
    std::filesystem::path level = modelDir;
    for (int up = 0; up <= kTextureSearchMaxAscend && WalkMaySearch(level, scope, bound); ++up)
    {
        for (const char* folderName : kTextureBearingDirs)
        {
            // A level's first folder can be a link into the project while the folders beside it are outside.
            const std::filesystem::path textureFolder = level / folderName;
            if (!MayRead(textureFolder, scope, bound))
                continue;
            // Direct hit: <textureFolder>/<filename>
            if (auto found = PictureInScope(textureFolder / file, scope, bound, search); !found.empty())
                return found;
            // Extension-swap: <textureFolder>/<stem><extension> for each known extension
            for (const char* extension : kTextureExtensionFallbacks)
            {
                if (auto found = KnownFileInScope(textureFolder / PathFromUtf8(wantStem + extension), scope, bound);
                    !found.empty())
                    return found;
            }
            // Search by stem: a picture in the folder or in a subfolder.
            if (auto found = FindTextureRecursive(textureFolder, wantStem, kTextureSearchMaxRecurse, search);
                !found.empty() && MayRead(found, scope, bound))
            {
                foundByWalk = true;
                return found;
            }
        }

        if (!level.has_parent_path() || level.parent_path() == level)
            break;
        level = level.parent_path();
    }

    // 5. Last resort: a file named the stem, a separator and a suffix (`Wood_01` finds `Wood_01_A`), first with the
    // full stem, then with its last `_<part>` removed if a `_`, `-` or `.` stays in it (`T_BaseORM` does not search every
    // `T_` file). Only a suffix that states the slot's kind fills a data slot (FindTextureByStemPrefix).
    std::string prefixCandidates[2] = { wantStem, StemWithoutLastPart(wantStem) };
    for (const std::string& candidateStem : prefixCandidates)
    {
        if (candidateStem.empty())
            continue;
        level = modelDir;
        for (int up = 0; up <= kTextureSearchMaxAscend && WalkMaySearch(level, scope, bound); ++up)
        {
            for (const char* folderName : kTextureBearingDirs)
            {
                const std::filesystem::path textureFolder = level / folderName;
                if (!MayRead(textureFolder, scope, bound))
                    continue;
                if (auto found =
                        FindTextureByStemPrefix(textureFolder, candidateStem, kind, kTextureSearchMaxRecurse, search);
                    !found.empty() && MayRead(found, scope, bound))
                {
                    foundByWalk = true;
                    return found;
                }
            }
            if (!level.has_parent_path() || level.parent_path() == level)
                break;
            level = level.parent_path();
        }
    }
    return {};
}

// The file for a texture: the one a load reads, inside the project, else the file outside it that the warning names.
struct TextureOnDisk
{
    std::filesystem::path File;
    std::filesystem::path OutsideProject; ///< Set only when File is empty and a project bounds the load.
    bool FoundByWalk = false;             ///< Only a folder search found File: the game lists folders to find it.
    /// Set only when File is empty: a file of the name in a refused format, in the project, or outside it when
    /// OutsideProject names the same file.
    std::filesystem::path Refused;
};

// The file that `texture` names, for a slot of map kind `kind`. `texture` must not be null. The searches list each
// folder once through `listings`.
TextureOnDisk ResolveTextureOnDisk(const ufbx_texture* texture,
                                   const std::filesystem::path& modelDir,
                                   FbxMapKind kind,
                                   const AssetSourceScope& scope,
                                   FolderListings& listings)
{
    bool foundByWalk = false;
    TextureSearch search{.Listings = listings};
    if (std::filesystem::path file =
            SearchTextureOnDisk(texture, modelDir, kind, scope, SearchBound::Project, foundByWalk, search);
        !file.empty())
        return {.File = std::move(file), .FoundByWalk = foundByWalk};
    std::filesystem::path refused;
    if (!search.Refused.empty() && MayRead(search.Refused, scope, SearchBound::Project))
        refused = search.Refused;
    if (!scope.IsBounded())
        return {.Refused = std::move(refused)};
    // The warning names the file that the search on the asset sources' drives finds outside the project.
    if (std::filesystem::path outside =
            SearchTextureOnDisk(texture, modelDir, kind, scope, SearchBound::SourceDrives, foundByWalk, search);
        !outside.empty())
        return {.OutsideProject = std::move(outside)};
    // A file in a refused format that only the search outside the project found is named as outside, with its format.
    if (refused.empty() && !search.Refused.empty())
        return {.OutsideProject = search.Refused, .Refused = search.Refused};
    // Else an exported absolute path outside the project names the file by its spelling, unread. On a source's drive
    // the bound test and the warning each resolve its links; on another drive nothing asks the disk about it. A path in
    // another platform's absolute form (a drive letter off Windows, a rooted '/' on Windows) is relative here, so this
    // branch does not apply to it.
    const std::filesystem::path exported = PathFromUfbxString(texture->absolute_filename);
    if (exported.is_absolute() && !scope.Contains(exported))
        return {.OutsideProject = exported};
    return {.Refused = std::move(refused)};
}

// The warning for a texture slot that stays empty because the only file of its name is `refused`, in a format that
// the engine does not decode: it names the file, its format and the fix.
void WarnRefusedPicture(const std::filesystem::path& modelPath, FbxMapKind kind, std::string_view fileName,
                        const std::filesystem::path& refused)
{
    const std::string refusal = FormatUnsupportedTextureMessage({}, refused, RefusedPictureFormat(refused));
    Logger::Log::Warning("FBX '{}': the {} texture '{}' is found only as '{}'. {}; the slot stays empty.",
                         PathToUtf8(modelPath), FbxMapKindName(kind), fileName,
                         PathToUtf8(refused), refusal);
}
} // namespace

// Append (or reuse) the image of `texture` and return its index in `outImages`, or -1. A tracked file has its AssetGuid
// and no bytes unless `needsBytes` (the alpha merge decodes it). A file outside the project is not read and gives one
// warning per file; `warnedMissing` holds the file names and slot kinds of the missing-file warnings already given.
int AppendEmbeddedTextureForUfbx(const ufbx_texture* texture,
                                  const std::filesystem::path& modelPath,
                                  FbxMapKind kind,
                                  bool needsBytes,
                                  const AssetSourceScope& scope,
                                  Vector<EmbeddedImage>& outImages,
                                  FlatMap<FbxTextureUse, int>& cache,
                                  FlatMap<std::string, int>& diskCache,
                                  FlatSet<std::pair<std::string, FbxMapKind>>& warnedMissing,
                                  FolderListings& listings)
{
    if (!texture)
        return -1;
    const FbxTextureUse use{texture, kind}; // The stem search depends on the kind.
    if (const int* cached = cache.Find(use))
        return *cached;

    // Embedded blob inside the FBX itself.
    if (texture->content.size > 0 && texture->content.data != nullptr)
    {
        EmbeddedImage image{};
        const auto* bytes = static_cast<const uint8_t*>(texture->content.data);
        image.Data = ByteBuffer::CopyOf({bytes, texture->content.size});
        image.MimeType = texture->filename.length > 0
            ? MimeFromTextureExtension(PathFromUfbxString(texture->filename))
            : "image/png";
        const int imageIndex = static_cast<int>(outImages.size());
        outImages.push_back(std::move(image));
        cache.InsertOrAssign(use, imageIndex);
        return imageIndex;
    }

    // External file on disk.
    const TextureOnDisk found = ResolveTextureOnDisk(texture, modelPath.parent_path(), kind, scope, listings);
    const std::filesystem::path& resolved = found.File;
    std::error_code ec;
    if (resolved.empty() && !found.OutsideProject.empty())
    {
        // diskCache keeps -1 for an outside file whose path has an exact UTF-8 form, so a second texture that
        // names it gives no second warning.
        const std::filesystem::path outside = std::filesystem::absolute(found.OutsideProject, ec).lexically_normal();
        if (!HasExactUtf8Form(outside))
            scope.WarnFileOutside(modelPath, outside);
        else if (const std::string key = PathToUtf8(outside); !diskCache.Contains(key))
        {
            diskCache.InsertOrAssign(key, -1);
            scope.WarnFileOutside(modelPath, outside);
        }
        if (const std::string fileName = PathToUtf8(PathFromUfbxString(texture->filename).filename());
            !found.Refused.empty() && !fileName.empty() && warnedMissing.Insert({fileName, kind}))
            WarnRefusedPicture(modelPath, kind, fileName, outside);
        cache.InsertOrAssign(use, -1);
        return -1;
    }
    if (resolved.empty())
    {
        const std::string fileName = PathToUtf8(PathFromUfbxString(texture->filename).filename());
        const bool warns = !fileName.empty() && warnedMissing.Insert({fileName, kind});
        if (warns && !found.Refused.empty())
            WarnRefusedPicture(modelPath, kind, fileName, found.Refused);
        else if (warns)
            Logger::Log::Warning("FBX '{}': the {} texture '{}' is not found beside the model or in a Textures, Materials "
                                 "or Maps folder at or above it; the slot stays empty. A file is not used when its name ends "
                                 "in another map kind (_N, _S, _M), when the slot is not a color slot and the file's name "
                                 "states no map kind, or when only the first part of the name (up to the first _, - or .) "
                                 "matches. Put the file there, or change the file name in the FBX.",
                                 PathToUtf8(modelPath), FbxMapKindName(kind), fileName);
        cache.InsertOrAssign(use, -1);
        return -1;
    }

    // A path with no exact UTF-8 form can share its text with another file, so it stays out of diskCache.
    const std::filesystem::path absolutePath = std::filesystem::absolute(resolved, ec);
    const bool cacheable = HasExactUtf8Form(absolutePath);
    const std::string canonical = PathToUtf8(absolutePath);
    if (const int* known = cacheable ? diskCache.Find(canonical) : nullptr)
    {
        cache.InsertOrAssign(use, *known);
        return *known;
    }

    EmbeddedImage image{};
    if (!needsBytes)
        image.AssetGuid = ModelImport::FindTrackedImage(resolved);
    if (image.AssetGuid.IsNull())
    {
        ByteBuffer fileBytes;
        if (!ReadFileBytesShared(resolved, fileBytes))
        {
            Logger::Log::Warning("FBX: could not read external texture '{}'", PathToUtf8(resolved));
            cache.InsertOrAssign(use, -1);
            return -1;
        }
        image.Data = std::move(fileBytes);
        if (image.Data.Size() == 0)
        {
            Logger::Log::Warning("FBX: external texture is empty '{}'", PathToUtf8(resolved));
            cache.InsertOrAssign(use, -1);
            return -1;
        }
    }
    image.MimeType = MimeFromTextureExtension(resolved);
    const int imageIndex = static_cast<int>(outImages.size());
    outImages.push_back(std::move(image));
    cache.InsertOrAssign(use, imageIndex);
    if (cacheable)
        diskCache.InsertOrAssign(canonical, imageIndex);
    return imageIndex;
}

// The name an embedded image's decode warning carries.
std::string EmbeddedImageName(int imageIndex, std::string_view modelName)
{
    return "image " + std::to_string(imageIndex) + " of model '" + std::string(modelName) + "'";
}

int MergeAlphaTextureIntoAlbedo(Vector<EmbeddedImage>& images,
                                int albedoIndex,
                                int alphaIndex,
                                AlphaMode& alphaMode,
                                std::string_view modelName)
{
    if (albedoIndex < 0 || alphaIndex < 0 ||
        albedoIndex >= static_cast<int>(images.size()) ||
        alphaIndex >= static_cast<int>(images.size()) ||
        albedoIndex == alphaIndex)
        return albedoIndex;

    Image::Image8 albedo = Image::Decode8(images[static_cast<size_t>(albedoIndex)].Data,
                                          EmbeddedImageName(albedoIndex, modelName), Image::DecodeChannels::Rgba);
    const Image::Image8 mask = Image::Decode8(images[static_cast<size_t>(alphaIndex)].Data,
                                              EmbeddedImageName(alphaIndex, modelName), Image::DecodeChannels::Rgba);
    if (!albedo.Valid || !mask.Valid || albedo.Width != mask.Width || albedo.Height != mask.Height)
        return albedoIndex;

    bool onlyCutoutValues = true;
    const size_t pixelCount = static_cast<size_t>(albedo.Width) * static_cast<size_t>(albedo.Height);
    for (size_t i = 0; i < pixelCount; ++i)
    {
        const uint8 alpha = mask.Pixels[i * 4u];
        albedo.Pixels[i * 4u + 3u] = alpha;
        if (alpha != 0u && alpha != 255u)
            onlyCutoutValues = false;
    }

    Vector<uint8> encoded = Image::EncodePng(albedo.Pixels, albedo.Width, albedo.Height);
    if (encoded.empty())
        return albedoIndex;

    EmbeddedImage merged{};
    merged.Data = ByteBuffer::CopyOf(encoded);
    merged.MimeType = "image/png";
    const int mergedIndex = static_cast<int>(images.size());
    images.push_back(std::move(merged));
    alphaMode = onlyCutoutValues ? AlphaMode::Mask : AlphaMode::Blend;
    return mergedIndex;
}

namespace
{
// The texture state of one FBX load. A path-only image and a byte-holding image of one texture are
// separate entries, so each has its own caches. Scope bounds the files that the load reads.
struct FbxTextureLoad
{
    const std::filesystem::path& ModelPath;
    Vector<EmbeddedImage>& Images;
    AssetSourceScope Scope;
    FlatMap<FbxTextureUse, int> Textures;
    FlatMap<FbxTextureUse, int> ByteTextures;
    FlatMap<std::string, int> Files;
    FlatMap<std::string, int> ByteFiles;
    FlatSet<std::pair<std::string, FbxMapKind>> WarnedMissing;
    FolderListings Listings; // The texture searches of the load list each folder once.
};

// Load the image of `texture` once and return its index in `load.Images`, or -1. `needsBytes` selects the
// byte-holding image.
int LoadFbxTextureImage(FbxTextureLoad& load, const ufbx_texture* texture, FbxMapKind kind, bool needsBytes)
{
    return AppendEmbeddedTextureForUfbx(texture, load.ModelPath, kind, needsBytes, load.Scope, load.Images,
                                        needsBytes ? load.ByteTextures : load.Textures,
                                        needsBytes ? load.ByteFiles : load.Files, load.WarnedMissing, load.Listings);
}

const ufbx_texture* FirstTexture(const ufbx_texture* first, const ufbx_texture* second)
{
    return first ? first : second;
}

// The texture that LoadFBX reads for each slot of a material: the PBR map first, then the FBX map
// for an export that has no PBR block. LoadFBX reads Transparency only when Opacity gives no image.
// FbxImport::ListTextureFileUses uses the same choice.
struct FbxSlotTextures
{
    const ufbx_texture* Opacity = nullptr;
    const ufbx_texture* Transparency = nullptr;
    const ufbx_texture* Diffuse = nullptr;
    const ufbx_texture* Normal = nullptr;
    const ufbx_texture* Specular = nullptr;
    const ufbx_texture* Emissive = nullptr;
    const ufbx_texture* Occlusion = nullptr;
    const ufbx_texture* Roughness = nullptr;
    const ufbx_texture* Metallic = nullptr;
};

FbxSlotTextures ChooseFbxSlotTextures(const ufbx_material& material)
{
    return {
        .Opacity = material.pbr.opacity.texture,
        .Transparency = material.fbx.transparency_color.texture,
        .Diffuse = FirstTexture(material.pbr.base_color.texture, material.fbx.diffuse_color.texture),
        .Normal = FirstTexture(material.pbr.normal_map.texture,
                               FirstTexture(material.fbx.normal_map.texture, material.fbx.bump.texture)),
        .Specular = FirstTexture(material.pbr.metalness.texture, material.fbx.specular_color.texture),
        .Emissive = FirstTexture(material.pbr.emission_color.texture, material.fbx.emission_color.texture),
        .Occlusion = FirstTexture(material.pbr.ambient_occlusion.texture, material.fbx.ambient_color.texture),
        .Roughness = material.pbr.roughness.texture,
        .Metallic = material.pbr.metalness.texture,
    };
}
} // namespace

// Footprint demotion for inferred Mask. MergeAlphaTextureIntoAlbedo classifies
// from whole-texture content, so a shared atlas with cutout regions (e.g.
// Synty foliage) forces Mask onto every material referencing it — including
// architecture whose meshes never touch a cutout texel. Alpha test that can
// never discard still pays discard-mode depth rasterization and is barred
// from the material-independent depth classes, so when every texel reachable
// through the meshes' diffuse-UV footprint is opaque above the cutoff, the
// material is demoted to Opaque. FBX-only on purpose: Mask here is inferred
// from texture content, while glTF alpha modes are authored intent.
//
// Conservative by construction: the footprint is dilated for filtered
// sampling, the threshold sits a safety margin above the cutoff, base-color
// alpha attenuation (and vertex-color alpha attenuation on a material that
// reads vertex color) disables demotion, and any analysis doubt
// keeps Mask. Residual: at heavy minification the Mask path could discard
// where atlas neighbors bleed into coarse mips (eroding opaque geometry at a
// distance); demoted materials no longer erode, which is the intended output
// for genuinely opaque surfaces.

constexpr float kFootprintDilationTexels = 4.0f;
constexpr float kOpaqueAlphaAttenuationMin = 0.999f;
constexpr float kMaxDemotableAlphaCutoff = 0.99f;

// Pre-existing margin, deliberately NOT re-derived here. The alpha-envelope
// measurement found source->cooked alpha drops of
// up to 29 steps on realistic content (and 105 on adversarial content) through
// the PNG -> stbir mips -> BC7 cook that feeds THIS site (measured with the
// DirectXTex encoder, not repeated with bc7e), so 8 does not bound it.
// Raising it changes model-import alpha modes project-wide, which is
// outside the branch that found it; recorded here as a known gap
// rather than silently inherited as validated.
constexpr uint32 kAlphaCutoffSafetyMargin = 8; // 8-bit alpha steps above the cutoff

uint32 DemoteMaskMaterialsWithOpaqueUVFootprint(const Vector<Mesh>& meshes,
                                                Vector<ImportedMaterialData>& materials,
                                                const Vector<EmbeddedImage>& images,
                                                std::string_view modelName)
{
    // Shared atlases are the norm (Synty ships one per pack): decode each
    // embedded image once and memoize its alpha plane + min alpha across the
    // material loop. MinAlpha answers every whole-plane question in O(1): a
    // fully-opaque plane accepts a material without rasterizing a single
    // triangle, and TriangleFootprintIsOpaque's whole-plane fallbacks stop
    // re-scanning the image per triangle.
    struct DecodedAlphaPlane
    {
        Image::Image8 Rgba; // invalid: decode failed (material keeps Mask)
        AlphaPlaneView Plane; // points into Rgba's pixel buffer, which stays in place when the map moves the entry
        uint8 MinAlpha = 0;
    };
    static_assert(std::is_nothrow_move_constructible_v<DecodedAlphaPlane>);
    FastHashMap<uint32, DecodedAlphaPlane> decodedPlanes;
    auto decodedPlaneFor = [&images, &decodedPlanes, modelName](uint32 imageIndex) -> const DecodedAlphaPlane&
    {
        auto [it, inserted] = decodedPlanes.try_emplace(imageIndex);
        DecodedAlphaPlane& entry = it->second;
        if (!inserted)
            return entry;
        entry.Rgba = Image::Decode8(images[imageIndex].Data, EmbeddedImageName(static_cast<int>(imageIndex), modelName),
                                    Image::DecodeChannels::Rgba);
        if (!entry.Rgba.Valid)
            return entry;
        entry.Plane = AlphaPlaneView{entry.Rgba.Pixels.data() + 3, entry.Rgba.Width, entry.Rgba.Height, 4u};
        entry.MinAlpha = PlaneMinAlpha(entry.Plane);
        return entry;
    };

    uint32 demoted = 0;
    for (size_t mi = 0; mi < materials.size(); ++mi)
    {
        ImportedMaterialData& material = materials[mi];
        // Only merge-inferred Mask qualifies: authored alpha modes (glTF) are
        // intent, and this pass also runs from PostLoad where all loaders'
        // materials are visible.
        if (material.AlphaMode != AlphaMode::Mask || !material.AlphaModeInferred)
            continue;
        // The shader multiplies texture alpha by base-color alpha, and by
        // vertex-color alpha only when the material reads vertex color; any
        // attenuation could pull an opaque texel under the cutoff.
        if (material.DiffuseColor[3] < kOpaqueAlphaAttenuationMin)
            continue;
        // Near-one cutoffs sit inside float-filtering error of fully-opaque
        // texels; parity with the material-registration gate, which refuses
        // to reason about them.
        if (Math::Clamp01(material.AlphaCutoff) > kMaxDemotableAlphaCutoff)
            continue;
        const std::optional<uint32> imageIndex = EmbeddedImageIndex(material.DiffuseTexture);
        if (!imageIndex || *imageIndex >= images.size())
            continue;

        bool anyMesh = false;
        bool analyzable = true;
        for (const Mesh& mesh : meshes)
        {
            if (mesh.MaterialIndex != static_cast<uint32>(mi))
                continue;
            anyMesh = true;
            if (mesh.PrimitiveTopology != MeshPrimitiveTopology::Triangles)
            {
                analyzable = false;
                break;
            }
            if (!mesh.HasValidLODColor0())
            {
                analyzable = false;
                break;
            }
            if (mesh.HasColor0() && !material.IgnoresVertexColor)
            {
                for (size_t v = 3; analyzable && v < mesh.Color0.size(); v += 4)
                    analyzable = mesh.Color0[v] >= kOpaqueAlphaAttenuationMin;
                for (const auto& colours : mesh.ExtraLODColor0)
                    for (size_t v = 3; analyzable && v < colours.size(); v += 4)
                        analyzable = colours[v] >= kOpaqueAlphaAttenuationMin;
                if (!analyzable)
                    break;
            }
        }
        if (!anyMesh || !analyzable)
            continue;

        const DecodedAlphaPlane& decoded = decodedPlaneFor(*imageIndex);
        if (!decoded.Rgba.Valid)
            continue;

        // The material-registration probe uses the same threshold function.
        // nullopt means the cutoff is not usable (not finite, or the margin
        // does not fit under 255): the material keeps Mask.
        const std::optional<uint32> threshold =
            AlphaCutoffOpaqueThreshold(material.AlphaCutoff, kAlphaCutoffSafetyMargin);
        if (!threshold)
            continue;
        const uint8 opaqueThreshold = static_cast<uint8>(*threshold);

        // Every texel of the plane clears the threshold: any footprint over it
        // is opaque — demote without walking a single triangle.
        if (decoded.MinAlpha >= opaqueThreshold)
        {
            material.AlphaMode = AlphaMode::Opaque;
            ++demoted;
            continue;
        }

        const std::array<float, 8>& st = material.DiffuseTextureTransform;

        bool footprintOpaque = true;
        for (const Mesh& mesh : meshes)
        {
            if (!footprintOpaque)
                break;
            if (mesh.MaterialIndex != static_cast<uint32>(mi))
                continue;

            auto transformedUV = [&st](const Vertex& vert, Mathematics::Vector2& out)
            {
                const float u = vert.TexCoords[0];
                const float v = vert.TexCoords[1];
                out[0] = st[0] * u + st[1] * v + st[2];
                out[1] = st[4] * u + st[5] * v + st[6];
            };
            auto indicesOpaque = [&](const Vector<uint32>& indices,
                                     const Vector<Vertex>& vertices)
            {
                for (size_t i = 0; i + 2 < indices.size(); i += 3)
                {
                    const uint32 i0 = indices[i];
                    const uint32 i1 = indices[i + 1];
                    const uint32 i2 = indices[i + 2];
                    if (i0 >= vertices.size() || i1 >= vertices.size() || i2 >= vertices.size())
                        continue;
                    Mathematics::Vector2 a;
                    Mathematics::Vector2 b;
                    Mathematics::Vector2 c;
                    transformedUV(vertices[i0], a);
                    transformedUV(vertices[i1], b);
                    transformedUV(vertices[i2], c);
                    if (!TriangleFootprintIsOpaque(decoded.Plane, a, b, c, opaqueThreshold,
                                                   kFootprintDilationTexels, decoded.MinAlpha))
                        return false;
                }
                return true;
            };

            footprintOpaque = indicesOpaque(mesh.Indices, mesh.Vertices);
            // The pass runs from PostLoad AFTER authored-slot and generated/
            // cooked LOD resolution, so ExtraLODs here is the final LOD set:
            // index-only levels share the mesh's vertices, authored blocks
            // carry their own. Every drawn triangle contributes its footprint.
            for (size_t k = 0; footprintOpaque && k < mesh.ExtraLODs.size(); ++k)
            {
                const bool authored =
                    k < mesh.ExtraLODVertices.size() && !mesh.ExtraLODVertices[k].empty();
                footprintOpaque = indicesOpaque(
                    mesh.ExtraLODs[k], authored ? mesh.ExtraLODVertices[k] : mesh.Vertices);
            }
        }

        if (footprintOpaque)
        {
            material.AlphaMode = AlphaMode::Opaque;
            ++demoted;
        }
    }

    return demoted;
}

// First mesh-bearing node in `node`'s subtree (inclusive, pre-order). LOD-group
// children are often intermediate transform (Null) nodes with the mesh a level
// below (Maya's LOD_<n> wrappers), so descend to the geometry. Returns null when
// the subtree holds no mesh.
const ufbx_node* FindPrimaryMeshNode(const ufbx_node* node)
{
    if (!node)
        return nullptr;
    if (node->mesh)
        return node;
    for (size_t i = 0; i < node->children.count; ++i)
        if (const ufbx_node* found = FindPrimaryMeshNode(node->children.data[i]))
            return found;
    return nullptr;
}

std::array<float, 8> ReadTextureTransform(const ufbx_texture* tex)
{
    std::array<float, 8> st{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    if (!tex || !tex->has_uv_transform)
        return st;

    // ufbx gives the file's UV-to-texture matrix with V up. The vertices store
    // V flipped (1 - v), so the matrix goes through the same flip on both sides:
    // u' = a u - b v + (c + b), v' = -d u + e v + (1 - e - f).
    const ufbx_matrix& m = tex->uv_to_texture;
    st[0] = static_cast<float>(m.m00);
    st[1] = static_cast<float>(-m.m01);
    st[2] = static_cast<float>(m.m03 + m.m01);
    st[4] = static_cast<float>(-m.m10);
    st[5] = static_cast<float>(m.m11);
    st[6] = static_cast<float>(1.0 - m.m11 - m.m13);
    return st;
}

// The default take of a static export animates no property, so it has nothing
// for AnimationClip to bake.
bool StackAnimatesAnyProperty(const ufbx_anim_stack& stack)
{
    for (size_t layerIndex = 0; layerIndex < stack.layers.count; ++layerIndex)
    {
        if (stack.layers.data[layerIndex]->anim_props.count > 0)
            return true;
    }
    return false;
}

// The ufbx options of a model load. FbxImport::ListTextureFileUses uses them too, because they change
// what a material binds. `modelPath` must stay alive while ufbx loads.
ufbx_load_opts MakeFbxLoadOptions(const FbxLoaderOptions& loaderOptions, const std::string& modelPath)
{
    ufbx_load_opts opts{};
    // Load raw FBX data; we apply axis and unit (cm→m) conversion
    // ourselves below so vertex data, bone matrices, and animation keys all
    // land in a single, consistent engine target space. Letting ufbx do the
    // conversion via target_axes/target_unit_meters splits the conversion
    // between the root node and untouched geometry, which would mismatch
    // during skinning evaluation.
    opts.generate_missing_normals = true;
    opts.normalize_normals = true;
    opts.normalize_tangents = true;
    opts.clean_skin_weights = loaderOptions.CleanSkinWeights;
    opts.use_blender_pbr_material = true;
    opts.pivot_handling = loaderOptions.AdjustPivots
        ? UFBX_PIVOT_HANDLING_ADJUST_TO_PIVOT
        : UFBX_PIVOT_HANDLING_RETAIN;
    opts.geometry_transform_handling = loaderOptions.PreserveGeometryTransforms
        ? UFBX_GEOMETRY_TRANSFORM_HANDLING_PRESERVE
        : UFBX_GEOMETRY_TRANSFORM_HANDLING_MODIFY_GEOMETRY;
    opts.inherit_mode_handling = loaderOptions.PreserveGeometryTransforms
        ? UFBX_INHERIT_MODE_HANDLING_PRESERVE
        : UFBX_INHERIT_MODE_HANDLING_COMPENSATE;
    opts.node_depth_limit = 512;
    opts.ignore_embedded = !loaderOptions.ImportEmbeddedTextures;
    opts.evaluate_skinning = false;         // we sample skinning ourselves at runtime
    // ufbx opens no file besides the model: the engine reads nothing from a geometry cache file.
    opts.load_external_files = false;
    if (!modelPath.empty())
    {
        opts.filename.data = modelPath.c_str();
        opts.filename.length = modelPath.size();
    }
    return opts;
}

} // namespace

bool ModelAsset::LoadFBX(std::span<const uint8> data,
                         const std::filesystem::path& modelPathForExternalTextures,
                         const FbxLoaderOptions& loaderOptions)
{
    // Parse options change the produced geometry, so they are part of the
    // cooked-LOD cache key (F1): capture the resolved-options hash here, at parse
    // time, so the cook and the runtime provably key on the same options.
    m_ParseOptionsHash = HashFbxLoaderOptions(loaderOptions);

    const std::string modelPathStr = PathToUtf8(modelPathForExternalTextures);
    const ufbx_load_opts opts = MakeFbxLoadOptions(loaderOptions, modelPathStr);

    ufbx_error err{};
    ufbx_scene* scene = ufbx_load_memory(data.data(), data.size(), &opts, &err);
    if (!scene)
    {
        m_LoadFailure = std::string(err.description.data, err.description.length);
        Logger::Log::Error("ufbx: failed to load FBX '{}': {}", GetName(),
                           m_LoadFailure.empty() ? std::string("(no message)") : m_LoadFailure);
        return false;
    }

    int warningCount[UFBX_WARNING_TYPE_COUNT] = {};
    int ignoredWarningCount = 0;
    constexpr int kMaxWarningsPerType = 10;
    for (const ufbx_warning& warning : scene->metadata.warnings)
    {
        const int warningType = static_cast<int>(warning.type);
        if (warningType < 0 || warningType >= UFBX_WARNING_TYPE_COUNT)
        {
            ++ignoredWarningCount;
            continue;
        }

        if (warningCount[warningType]++ >= kMaxWarningsPerType)
        {
            ++ignoredWarningCount;
            continue;
        }

        const std::string description = warning.description.length > 0
            ? std::string(warning.description.data, warning.description.length)
            : std::string("(no description)");
        if (warning.element_id != UFBX_NO_INDEX && warning.element_id < scene->elements.count)
        {
            const ufbx_element* element = scene->elements.data[warning.element_id];
            const std::string elementName = element && element->name.length > 0
                ? std::string(element->name.data, element->name.length)
                : std::string("(unnamed)");
            Logger::Log::Warning("ufbx: warning in '{}': {}{}", elementName, description,
                                 warning.count > 1 ? " (repeated)" : "");
        }
        else
        {
            Logger::Log::Warning("ufbx: warning: {}{}", description,
                                 warning.count > 1 ? " (repeated)" : "");
        }
    }
    if (ignoredWarningCount > 0)
        Logger::Log::Warning("ufbx: ignored {} further warnings", ignoredWarningCount);

    // Source unit-to-meters factor (cm → 0.01, m → 1.0). FBX defaults to
    // centimeters so most files report 0.01. Used as the scale component
    // of the engine-target conversion C below.
    const float unitScale = scene->settings.unit_meters > 0.0
        ? static_cast<float>(scene->settings.unit_meters)
        : 1.0f;
    FbxAxisConversion axisConversion =
        FbxImport::MakeEngineConversion(scene->settings.axes, loaderOptions);

    // ---------------------------------------------------------------
    // Skeleton: every ufbx node becomes a "bone" in the engine skeleton,
    // mirroring the prior loader's convention of indexing by node tree.
    // Mesh.Joints0 stores node indices and the GPU palette is sized to
    // `BoneCount` so non-bone nodes stay identity. (See
    // SkeletonStore::CreateRuntime fallback.)
    // ---------------------------------------------------------------
    const uint32 boneCount = static_cast<uint32>(scene->nodes.count);
    std::vector<int32> parent(boneCount, -1);
    std::vector<float> restT(boneCount * 3u, 0.0f);
    std::vector<float> restR(boneCount * 4u, 0.0f);
    std::vector<float> restS(boneCount * 3u, 1.0f);
    std::vector<float> restLocalRM(boneCount * 16u, 0.0f);
    FastHashMap<const ufbx_node*, uint32> nodeToBoneIndex;
    nodeToBoneIndex.reserve(boneCount * 2u);

    // Pass 1: register every node so parent lookups can resolve regardless
    // of ordering in scene->nodes.
    for (uint32 i = 0; i < boneCount; ++i)
    {
        const ufbx_node* node = scene->nodes.data[i];
        nodeToBoneIndex.emplace(node, i);
    }

    // Pass 2: populate parent indices and rest TRS.
    for (uint32 i = 0; i < boneCount; ++i)
    {
        const ufbx_node* node = scene->nodes.data[i];
        if (const ufbx_node* parentNode = node->parent)
        {
            const auto it = nodeToBoneIndex.find(parentNode);
            parent[i] = (it != nodeToBoneIndex.end()) ? static_cast<int32>(it->second) : -1;
        }

        // Apply source FBX axes -> engine axes conversion to local TRS.
        const ufbx_transform& lt = node->local_transform;
        const ufbx_vec3 convertedT = ConvertFbxVec3(lt.translation, axisConversion, unitScale);
        const ufbx_quat convertedR = ConvertFbxQuat(lt.rotation, axisConversion);
        const ufbx_vec3 convertedS = ConvertFbxScale(lt.scale, axisConversion);
        restT[i * 3 + 0] = static_cast<float>(convertedT.x);
        restT[i * 3 + 1] = static_cast<float>(convertedT.y);
        restT[i * 3 + 2] = static_cast<float>(convertedT.z);
        restR[i * 4 + 0] = static_cast<float>(convertedR.x);
        restR[i * 4 + 1] = static_cast<float>(convertedR.y);
        restR[i * 4 + 2] = static_cast<float>(convertedR.z);
        restR[i * 4 + 3] = static_cast<float>(convertedR.w);
        restS[i * 3 + 0] = static_cast<float>(convertedS.x);
        restS[i * 3 + 1] = static_cast<float>(convertedS.y);
        restS[i * 3 + 2] = static_cast<float>(convertedS.z);

        StoreUfbxMatrixAsColumnMajorTargetSpace(
            node->node_to_parent,
            axisConversion,
            unitScale,
            restLocalRM.data() + i * 16u);
    }

    const SkeletonCleanupStats cleanupStats =
        SanitizeImportedSkeleton(parent, restT, restR, restS, restLocalRM, boneCount);
    if (cleanupStats.parentFixes || cleanupStats.translationFixes || cleanupStats.rotationFixes
        || cleanupStats.scaleFixes || cleanupStats.matrixFixes)
    {
        Logger::Log::Warning(
            "ModelAsset::LoadFBX '{}': skeleton cleanup fixed parents={}, translations={}, rotations={}, scales={}, matrices={}",
            GetName(), cleanupStats.parentFixes, cleanupStats.translationFixes,
            cleanupStats.rotationFixes, cleanupStats.scaleFixes, cleanupStats.matrixFixes);
    }

    using namespace GameEngine::Engine::Renderer;
    SkeletonData* skeleton = RetainOrCreateSkeleton(boneCount > 0 ? boneCount : 1u);
    if (!skeleton)
    {
        ufbx_free_scene(scene);
        return false;
    }

    skeleton->Parent = std::move(parent);
    skeleton->RestTranslation = std::move(restT);
    skeleton->RestRotation = std::move(restR);
    skeleton->RestScale = std::move(restS);
    skeleton->RestLocalMatrix = std::move(restLocalRM);
    skeleton->BoneCount = boneCount;
    skeleton->SourceModelPath = GetPath();

    // Bone names enable name-based channel resolution at sample time, so
    // clips authored against a sibling rig with matching names still drive
    // the right bones (cross-rig animation).
    skeleton->BoneNames.resize(boneCount);
    for (uint32 i = 0; i < boneCount; ++i)
    {
        const ufbx_node* node = scene->nodes.data[i];
        if (node->name.length > 0)
            skeleton->BoneNames[i].assign(node->name.data, node->name.length);
    }
    // The reader adds a root node with no name to every scene; the file cannot name it.
    const auto rootBone = nodeToBoneIndex.find(scene->root_node);
    skeleton->ImporterRootBone = rootBone != nodeToBoneIndex.end() ? rootBone->second : UINT32_MAX;
    skeleton->BuildBoneNameLookup();

    // Inverse bind matrices: identity by default, populated from skin
    // clusters below. ufbx exposes the bind-pose matrix that takes a
    // mesh-local vertex into bone-local space directly as
    // `ufbx_skin_cluster.geometry_to_bone` — that's the inverse bind
    // matrix the GPU palette wants.
    skeleton->InverseBind.assign(static_cast<size_t>(boneCount) * 16u, 0.0f);
    for (uint32 i = 0; i < boneCount; ++i)
        StoreIdentityColumnMajor(skeleton->InverseBind.data() + i * 16u);
    skeleton->SkinBoundBones.assign(boneCount, 0u);

    skeleton->SkinJointCount = 0;
    skeleton->JointNodes.clear();
    skeleton->MeshRootNode = -1;

    // ---------------------------------------------------------------
    // Scene extras: cameras, lights, and authored empty/helper nodes.
    // ---------------------------------------------------------------
    m_Cameras.clear();
    m_Lights.clear();
    m_SceneNodes.clear();

    auto nodeName = [](const ufbx_node* node, const char* fallback, size_t index) -> String
    {
        if (node && node->name.length > 0)
            return String(node->name.data, node->name.length);
        return String(fallback) + "_" + std::to_string(index);
    };

    auto nodeIndexOf = [&](const ufbx_node* node) -> int32
    {
        const auto it = nodeToBoneIndex.find(node);
        return (it != nodeToBoneIndex.end()) ? static_cast<int32>(it->second) : -1;
    };
    auto parentNodeIndexOf = [&](const ufbx_node* node) -> int32
    {
        return (node && node->parent && !node->parent->is_root) ? nodeIndexOf(node->parent) : -1;
    };
    auto storeNodeTransforms = [&](const ufbx_node* node, float* worldOut, float* localOut)
    {
        StoreUfbxMatrixAsColumnMajorTargetSpace(
            node->node_to_world, axisConversion, unitScale, worldOut);
        StoreUfbxMatrixAsColumnMajorTargetSpace(
            node->node_to_parent, axisConversion, unitScale, localOut);
    };

    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;

    for (size_t i = 0; i < scene->nodes.count; ++i)
    {
        const ufbx_node* node = scene->nodes.data[i];
        if (!node)
            continue;

        if (!node->is_root && !node->bone)
        {
            ImportedSceneNodeData imported{};
            imported.Name = nodeName(node, "Node", m_SceneNodes.size());
            imported.SourceNodeIndex = nodeIndexOf(node);
            imported.ParentSourceNodeIndex = parentNodeIndexOf(node);
            storeNodeTransforms(node, imported.Transform, imported.LocalTransform);
            m_SceneNodes.push_back(imported);
        }

        if (const ufbx_camera* camera = node->camera)
        {
            ImportedCameraData imported{};
            imported.Name = nodeName(node, "Camera", m_Cameras.size());
            imported.SourceNodeIndex = nodeIndexOf(node);
            imported.ParentSourceNodeIndex = parentNodeIndexOf(node);
            storeNodeTransforms(node, imported.Transform, imported.LocalTransform);
            imported.Perspective = camera->projection_mode == UFBX_PROJECTION_MODE_PERSPECTIVE;
            imported.FovY = camera->field_of_view_deg.y > 0.0
                ? static_cast<float>(camera->field_of_view_deg.y)
                : 60.0f;
            imported.OrthographicSize = camera->orthographic_size.y > 0.0
                ? static_cast<float>(camera->orthographic_size.y * unitScale)
                : 10.0f;
            imported.NearZ = camera->near_plane > 0.0
                ? static_cast<float>(camera->near_plane * unitScale)
                : 0.01f;
            imported.FarZ = camera->far_plane > camera->near_plane
                ? static_cast<float>(camera->far_plane * unitScale)
                : 1000.0f;
            m_Cameras.push_back(imported);
        }

        if (const ufbx_light* light = node->light)
        {
            ImportedLightData imported{};
            imported.Name = nodeName(node, "Light", m_Lights.size());
            imported.SourceNodeIndex = nodeIndexOf(node);
            imported.ParentSourceNodeIndex = parentNodeIndexOf(node);
            storeNodeTransforms(node, imported.Transform, imported.LocalTransform);
            imported.Color[0] = static_cast<float>(light->color.x);
            imported.Color[1] = static_cast<float>(light->color.y);
            imported.Color[2] = static_cast<float>(light->color.z);
            imported.Intensity = static_cast<float>(light->intensity);
            imported.InnerAngle = static_cast<float>(light->inner_angle) * kDegToRad;
            imported.OuterAngle = static_cast<float>(light->outer_angle) * kDegToRad;
            imported.CastsLight = light->cast_light;
            imported.CastsShadows = light->cast_shadows;
            imported.AreaWidth = static_cast<float>(std::max<ufbx_real>(
                0.001, ufbx_find_real(&light->props, "AreaLightWidth", 1.0)) * unitScale);
            imported.AreaHeight = static_cast<float>(std::max<ufbx_real>(
                0.001, ufbx_find_real(&light->props, "AreaLightHeight", 1.0)) * unitScale);
            imported.AreaRadius = static_cast<float>(std::max(imported.AreaWidth, imported.AreaHeight) * 0.5f);
            switch (light->decay)
            {
            case UFBX_LIGHT_DECAY_NONE:      imported.Decay = 0.0f; break;
            case UFBX_LIGHT_DECAY_LINEAR:    imported.Decay = 1.0f; break;
            case UFBX_LIGHT_DECAY_CUBIC:     imported.Decay = 3.0f; break;
            case UFBX_LIGHT_DECAY_QUADRATIC:
            default:                         imported.Decay = 2.0f; break;
            }
            imported.AreaShape = light->area_shape == UFBX_LIGHT_AREA_SHAPE_SPHERE
                ? ImportedAreaLightShape::Sphere
                : ImportedAreaLightShape::Rectangle;
            switch (light->type)
            {
            case UFBX_LIGHT_DIRECTIONAL: imported.Type = ImportedLightType::Directional; break;
            case UFBX_LIGHT_SPOT:        imported.Type = ImportedLightType::Spot;        break;
            case UFBX_LIGHT_AREA:        imported.Type = ImportedLightType::Area;        break;
            case UFBX_LIGHT_VOLUME:      imported.Type = ImportedLightType::Volume;      break;
            case UFBX_LIGHT_POINT:
            default:                     imported.Type = ImportedLightType::Point;       break;
            }
            m_Lights.push_back(imported);
        }
    }

    // ---------------------------------------------------------------
    // Materials + textures.
    // ---------------------------------------------------------------
    m_EmbeddedImages.clear();
    m_Materials.clear();
    m_Materials.reserve(scene->materials.count);

    FbxTextureLoad textures{.ModelPath = modelPathForExternalTextures, .Images = m_EmbeddedImages};

    auto floatOr = [](const ufbx_material_map& map, float fallback) -> float
    {
        return map.has_value ? static_cast<float>(map.value_real) : fallback;
    };

    for (size_t mi = 0; mi < scene->materials.count; ++mi)
    {
        const ufbx_material* mat = scene->materials.data[mi];
        ImportedMaterialData out{};
        out.IgnoresVertexColor = true;

        out.Name = mat->name.length > 0
            ? std::string(mat->name.data, mat->name.length)
            : "Material_" + std::to_string(mi);

        // Base color: prefer the FBX legacy diffuse pipeline (DiffuseColor *
        // DiffuseFactor) for Lambert/Phong source materials — that's how
        // those shaders actually compute their albedo. Fall back to the PBR
        // base_color (* base_factor) for PBR source shaders. Either way,
        // multiply by the corresponding factor when present so authoring
        // tools that use the factor for tinting come through correctly.
        const bool isLegacyFbxShader =
            mat->shader_type == UFBX_SHADER_FBX_LAMBERT ||
            mat->shader_type == UFBX_SHADER_FBX_PHONG ||
            mat->shader_type == UFBX_SHADER_BLENDER_PHONG;

        auto readColorXmap = [](const ufbx_material_map& colorMap,
                                const ufbx_material_map& factorMap,
                                float (&outRgb)[3]) -> bool
        {
            if (!colorMap.has_value)
                return false;
            const float f = factorMap.has_value ? static_cast<float>(factorMap.value_real) : 1.0f;
            outRgb[0] = static_cast<float>(colorMap.value_vec3.x) * f;
            outRgb[1] = static_cast<float>(colorMap.value_vec3.y) * f;
            outRgb[2] = static_cast<float>(colorMap.value_vec3.z) * f;
            return true;
        };

        float rgb[3] = {0.8f, 0.8f, 0.8f};
        bool gotColor = false;
        if (isLegacyFbxShader)
        {
            gotColor = readColorXmap(mat->fbx.diffuse_color, mat->fbx.diffuse_factor, rgb)
                    || readColorXmap(mat->pbr.base_color, mat->pbr.base_factor, rgb);
        }
        else
        {
            gotColor = readColorXmap(mat->pbr.base_color, mat->pbr.base_factor, rgb)
                    || readColorXmap(mat->fbx.diffuse_color, mat->fbx.diffuse_factor, rgb);
        }

        // Defensive: a value of essentially-black usually means the
        // exporter wrote a placeholder default, not a deliberate "render
        // pure black" choice. Fall back to the engine default gray so the
        // mesh remains visible in the editor.
        if (gotColor && (rgb[0] + rgb[1] + rgb[2]) < 1e-4f)
            rgb[0] = rgb[1] = rgb[2] = 0.8f;

        out.DiffuseColor[0] = rgb[0];
        out.DiffuseColor[1] = rgb[1];
        out.DiffuseColor[2] = rgb[2];
        out.DiffuseColor[3] = 1.0f;

        // Specular color (legacy FBX path; PBR materials don't expose this directly).
        if (mat->fbx.specular_color.has_value)
        {
            out.SpecularColor[0] = static_cast<float>(mat->fbx.specular_color.value_vec3.x);
            out.SpecularColor[1] = static_cast<float>(mat->fbx.specular_color.value_vec3.y);
            out.SpecularColor[2] = static_cast<float>(mat->fbx.specular_color.value_vec3.z);
        }
        else
        {
            out.SpecularColor[0] = out.SpecularColor[1] = out.SpecularColor[2] = 0.2f;
        }
        out.Shininess = floatOr(mat->fbx.specular_exponent, 32.0f);

        out.Metallic  = floatOr(mat->pbr.metalness, mat->pbr.metalness.texture ? 1.0f : 0.0f);
        if (mat->pbr.roughness.has_value)
        {
            out.Roughness = static_cast<float>(mat->pbr.roughness.value_real);
        }
        else if (mat->pbr.roughness.texture)
        {
            out.Roughness = 1.0f;
        }
        else
        {
            // Karis: shininess → roughness fallback for legacy Phong materials.
            out.Roughness = std::clamp(std::sqrt(2.0f / (out.Shininess + 2.0f)), 0.04f, 1.0f);
        }

        // Opacity: prefer the explicit PBR opacity field. The legacy FBX
        // `TransparencyFactor` channel is unreliable — many exporters set it
        // to a default 1.0 (which would mean fully transparent under naive
        // interpretation) on every material regardless of intent — so we
        // ignore scalar-only legacy transparency. A linked opacity /
        // transparency texture is explicit authoring intent, though: imports
        // such as Toon Dinosaurs' eye-shine planes store alpha in the diffuse
        // texture and also wire that image to FBX TransparencyColor.
        if (mat->pbr.opacity.has_value)
        {
            const float opacity = Math::Clamp01(static_cast<float>(mat->pbr.opacity.value_real));
            out.DiffuseColor[3] = opacity;
            if (opacity < 0.999f)
                out.AlphaMode = AlphaMode::Blend;
        }
        const FbxSlotTextures chosen = ChooseFbxSlotTextures(*mat);
        int alphaImageIndex = -1;
        if (chosen.Opacity || chosen.Transparency)
        {
            if (const int opacityIndex = LoadFbxTextureImage(textures, chosen.Opacity, FbxMapKind::Opacity, true);
                opacityIndex >= 0)
            {
                alphaImageIndex = opacityIndex;
                out.AlphaMode = AlphaMode::Blend;
            }
            else if (const int transparencyIndex =
                         LoadFbxTextureImage(textures, chosen.Transparency, FbxMapKind::Opacity, true);
                     transparencyIndex >= 0)
            {
                alphaImageIndex = transparencyIndex;
                out.AlphaMode = AlphaMode::Blend;
            }
        }

        out.DoubleSided = mat->features.double_sided.enabled;

        const ufbx_texture* diffuseTexture = chosen.Diffuse;
        // The alpha merge decodes the base color, so it is read as bytes when an opacity map gives an image.
        int diffuseImageIndex = LoadFbxTextureImage(textures, diffuseTexture, FbxMapKind::Color, alphaImageIndex >= 0);
        if (diffuseImageIndex >= 0 && alphaImageIndex >= 0)
        {
            diffuseImageIndex = MergeAlphaTextureIntoAlbedo(m_EmbeddedImages, diffuseImageIndex, alphaImageIndex,
                                                            out.AlphaMode, GetName());
            // The merge classifies Mask from texture content alone (only 0/255
            // alpha values) — mark it inferred so PostLoad's footprint demotion
            // knows this Mask is not authored intent.
            out.AlphaModeInferred = out.AlphaMode == AlphaMode::Mask;
        }
        if (diffuseImageIndex >= 0)
        {
            out.DiffuseTexture = ModelImport::ImageTextureRef(m_EmbeddedImages, diffuseImageIndex);
            out.DiffuseTextureTransform = ReadTextureTransform(diffuseTexture);
        }

        const ufbx_texture* normalTexture = chosen.Normal;
        if (const int normalIndex = LoadFbxTextureImage(textures, normalTexture, FbxMapKind::Normal, false);
            normalIndex >= 0)
        {
            out.NormalTexture = ModelImport::ImageTextureRef(m_EmbeddedImages, normalIndex);
            out.NormalTextureTransform = ReadTextureTransform(normalTexture);
        }

        const ufbx_texture* specularTexture = chosen.Specular;
        if (const int specularIndex = LoadFbxTextureImage(textures, specularTexture, FbxMapKind::Specular, false);
            specularIndex >= 0)
        {
            out.SpecularTexture = ModelImport::ImageTextureRef(m_EmbeddedImages, specularIndex);
            out.SpecularTextureTransform = ReadTextureTransform(specularTexture);
        }

        const ufbx_texture* emissiveTexture = chosen.Emissive;
        const int emissiveIndex = LoadFbxTextureImage(textures, emissiveTexture, FbxMapKind::Emissive, false);
        if (emissiveIndex >= 0)
        {
            out.EmissiveTexture = ModelImport::ImageTextureRef(m_EmbeddedImages, emissiveIndex);
            out.EmissiveTextureTransform = ReadTextureTransform(emissiveTexture);
        }
        FbxImport::ReadEmissiveColor(*mat, emissiveIndex >= 0, out.EmissiveColor);

        const ufbx_texture* occlusionTexture = chosen.Occlusion;
        if (const int occlusionIndex = LoadFbxTextureImage(textures, occlusionTexture, FbxMapKind::Occlusion, false);
            occlusionIndex >= 0)
        {
            out.OcclusionTexture = ModelImport::ImageTextureRef(m_EmbeddedImages, occlusionIndex);
            out.OcclusionTextureTransform = ReadTextureTransform(occlusionTexture);
        }

        const ufbx_texture* roughnessTexture = chosen.Roughness;
        if (const int roughnessIndex = LoadFbxTextureImage(textures, roughnessTexture, FbxMapKind::Roughness, false);
            roughnessIndex >= 0)
        {
            out.RoughnessTexture = ModelImport::ImageTextureRef(m_EmbeddedImages, roughnessIndex);
            out.RoughnessTextureTransform = ReadTextureTransform(roughnessTexture);
        }

        const ufbx_texture* metallicTexture = chosen.Metallic;
        if (const int metallicIndex = LoadFbxTextureImage(textures, metallicTexture, FbxMapKind::Metallic, false);
            metallicIndex >= 0)
        {
            out.MetallicTexture = ModelImport::ImageTextureRef(m_EmbeddedImages, metallicIndex);
            out.MetallicTextureTransform = ReadTextureTransform(metallicTexture);
        }

        m_Materials.push_back(std::move(out));
    }

    if (m_Materials.empty())
    {
        ImportedMaterialData defMat{};
        defMat.Name = "DefaultMaterial";
        defMat.DiffuseColor[0] = defMat.DiffuseColor[1] = defMat.DiffuseColor[2] = 0.8f;
        defMat.DiffuseColor[3] = 1.0f;
        defMat.IgnoresVertexColor = true;
        m_Materials.push_back(std::move(defMat));
    }

    // ---------------------------------------------------------------
    // Meshes — one engine Mesh per ufbx_mesh + material part. We split by
    // material so each draw call has a single material, matching the
    // existing batch-compactor / world-draw-builder expectations.
    // ---------------------------------------------------------------
    std::vector<ClusterBind> clusterBinds;
    bool skinnedMeshRebased = false;
    UndrivenMorphTargets undrivenMorphTargets;
    for (size_t mi = 0; mi < scene->meshes.count; ++mi)
    {
        const ufbx_mesh* uMesh = scene->meshes.data[mi];
        if (!uMesh || uMesh->num_faces == 0)
            continue;

        // The owning node positions this mesh in model space; a mesh instanced
        // under several nodes takes the first here and the rest as
        // ExtraPlacements below.
        const ufbx_node* meshNode = (uMesh->instances.count > 0)
            ? uMesh->instances.data[0]
            : nullptr;

        // Geometry->node transform for the owning node. We bake this into the
        // emitted vertices so they land in the node's LOCAL frame rather than
        // the raw geometry frame, then place the part with the node transform
        // (node_to_world / node_to_parent) stored below. This matters because
        // ufbx pivot adjustment folds a node's pivot offset into
        // geometry_to_node; a consumer that only has the node transform (a
        // Unity-scene converter emitting one entity per node, or a node carrier
        // that follows its node's pose) rotates about the node origin, so
        // vertices left in geometry space swing out by (R-I)*pivot under any
        // authored rotation. Baking makes the vertices node-local so both the
        // spawn path and a converter-authored node transform agree. Identity
        // for a node with no geometry transform (the common case), so this is
        // a no-op for ordinary meshes and skinned characters.
        const ufbx_matrix geometryToNode = meshNode ? meshNode->geometry_to_node : ufbx_identity_matrix;

        // Track which skin cluster each ufbx joint corresponds to so we
        // can flatten clusters into the engine's bone palette.
        const ufbx_skin_deformer* skin = (uMesh->skin_deformers.count > 0)
            ? uMesh->skin_deformers.data[0]
            : nullptr;

        // Populate the inverse bind matrix for every cluster. This runs
        // once per mesh; clusters reference the same bone nodes that were
        // indexed during skeleton construction above. A mesh whose bones an
        // earlier mesh binds otherwise follows WriteClusterBinds.
        SkinBindMatch meshBinds;
        if (skin)
        {
            clusterBinds.clear();
            for (size_t ci = 0; ci < skin->clusters.count; ++ci)
            {
                const ufbx_skin_cluster* cluster = skin->clusters.data[ci];
                if (!cluster || !cluster->bone_node)
                    continue;
                const auto it = nodeToBoneIndex.find(cluster->bone_node);
                if (it == nodeToBoneIndex.end())
                    continue;
                // The cluster's inverse bind (geometry_to_bone) maps a
                // geometry-space vertex into bone space. We bake geometryToNode
                // into the vertices below, so compose the inverse (node->geometry)
                // on the right to keep the bind mapping node-local vertices. The
                // two folds cancel exactly in the skin matrix, so skinned output
                // is bitwise-unchanged regardless of the geometry transform.
                const ufbx_matrix nodeToGeometry = ufbx_matrix_invert(&geometryToNode);
                const ufbx_matrix nodeToBone =
                    ufbx_matrix_mul(&cluster->geometry_to_bone, &nodeToGeometry);
                ClusterBind& clusterBind = clusterBinds.emplace_back();
                clusterBind.Bone = it->second;
                clusterBind.BoundByEarlierMesh = skeleton->SkinBoundBones[it->second] != 0u;
                StoreUfbxMatrixAsColumnMajorTargetSpace(nodeToBone, axisConversion, unitScale,
                                                        clusterBind.Bind.Data());
            }
            meshBinds = WriteClusterBinds(*skeleton, clusterBinds);
            if (meshBinds.Fit == SkinBindFit::Unexplained)
                Logger::Log::Warning("ModelAsset::LoadFBX '{}': mesh '{}' binds its bones otherwise than an earlier "
                                     "mesh, and no one rigid move explains the difference; it takes the earlier "
                                     "mesh's binds and can deform wrongly. Export the meshes with one bind pose.",
                                     GetName(), meshNode ? meshNode->name.data : uMesh->name.data);

            if (skeleton->MeshRootNode < 0 && meshNode)
            {
                if (auto it = nodeToBoneIndex.find(meshNode); it != nodeToBoneIndex.end())
                {
                    skeleton->MeshRootNode = static_cast<int32>(it->second);
                    static_assert(sizeof(Mathematics::Matrix4x4) == 16 * sizeof(float),
                                  "the store writes 16 column-major floats through Data()");
                    StoreUfbxMatrixAsColumnMajorTargetSpace(
                        meshNode->geometry_to_world, axisConversion, unitScale,
                        skeleton->MeshRootWorld.Data());
                }
            }
        }

        // Triangulate face by face so we work with a polygon-agnostic
        // representation. The maximum triangle count per face is bounded
        // and the temporary buffer is reused across faces.
        std::vector<uint32_t> triBuf(std::max<size_t>(uMesh->max_face_triangles, 1u) * 3u);

        // Per-material parts (one engine Mesh per part) so each draw uses
        // a single material; this matches the previous loader's behavior
        // when Assimp would split a multi-material FBX mesh into pieces.
        const size_t partCount = uMesh->material_parts.count > 0 ? uMesh->material_parts.count : 1u;
        for (size_t partIdx = 0; partIdx < partCount; ++partIdx)
        {
            const ufbx_mesh_part* part = (uMesh->material_parts.count > 0)
                ? &uMesh->material_parts.data[partIdx]
                : nullptr;

            Mesh mesh;
            // Prefer the geometry element name; many FBX (e.g. Synty packs) leave
            // the geometry unnamed and carry the meaningful name on the owning
            // node, so fall back to that. This makes Mesh.Name equal the DCC/FBX
            // object name a scene importer sees, enabling submesh-by-name binding.
            if (uMesh->name.length > 0)
                mesh.Name = std::string(uMesh->name.data, uMesh->name.length);
            else if (meshNode && meshNode->name.length > 0)
                mesh.Name = std::string(meshNode->name.data, meshNode->name.length);
            else
                mesh.Name = "Mesh_" + std::to_string(mi);
            if (uMesh->material_parts.count > 1)
                mesh.Name += "_" + std::to_string(partIdx);

            const size_t partTriangles = part ? part->num_triangles : uMesh->num_triangles;
            const size_t partLines = part ? part->num_line_faces : uMesh->num_line_faces;
            const size_t partPoints = part ? part->num_point_faces : uMesh->num_point_faces;
            if (partTriangles == 0 && partLines > 0)
                mesh.PrimitiveTopology = MeshPrimitiveTopology::Lines;
            else if (partTriangles == 0 && partLines == 0 && partPoints > 0)
                mesh.PrimitiveTopology = MeshPrimitiveTopology::Points;
            if (part && partTriangles > 0 && (partLines > 0 || partPoints > 0))
            {
                Logger::Log::Warning(
                    "ModelAsset::LoadFBX '{}': mesh part '{}' mixes triangle and point/line faces; importing triangle topology for this part",
                    GetName(), mesh.Name);
            }

            mesh.MaterialIndex = 0;
            if (part && uMesh->materials.count > 0 && partIdx < uMesh->materials.count)
            {
                const ufbx_material* matRef = uMesh->materials.data[partIdx];
                if (matRef)
                {
                    // Map mesh-local material → scene-level material index
                    // (which is what `m_Materials` is indexed by).
                    for (size_t si = 0; si < scene->materials.count; ++si)
                    {
                        if (scene->materials.data[si] == matRef)
                        {
                            mesh.MaterialIndex = static_cast<uint32>(si);
                            break;
                        }
                    }
                }
            }

            mesh.MinBounds[0] = mesh.MinBounds[1] = mesh.MinBounds[2] = std::numeric_limits<float>::max();
            mesh.MaxBounds[0] = mesh.MaxBounds[1] = mesh.MaxBounds[2] = std::numeric_limits<float>::lowest();

            if (meshNode)
            {
                if (auto it = nodeToBoneIndex.find(meshNode); it != nodeToBoneIndex.end())
                {
                    mesh.SourceNodeIndex = static_cast<int32>(it->second);
                    mesh.SourceNodeParentIndex = parentNodeIndexOf(meshNode);
                    mesh.SourceNodeName.assign(meshNode->name.data, meshNode->name.length);
                    // Vertices are now node-local (geometryToNode baked in), so
                    // the placement transform is the node transform itself:
                    // node_to_world composes node_to_world*geometry_to_node =
                    // geometry_to_world, leaving SourceNodeTransform*vertex
                    // invariant for consumers that bake into world (ocean depth,
                    // nav geometry). The local transform is identity: a mesh
                    // parented under its own node's scene entity (which already
                    // carries node_to_parent) sits at the node origin.
                    StoreUfbxMatrixAsColumnMajorTargetSpace(
                        meshNode->node_to_world, axisConversion, unitScale,
                        mesh.SourceNodeTransform);
                    StoreIdentityColumnMajor(mesh.SourceNodeLocalTransform);
                }
            }

            // Resolve indices for this material part. ufbx gives us a list
            // of face indices; for each face we triangulate, translate the
            // resulting per-corner indices through the mesh's vertex
            // attribute layers, and emit a unique vertex per
            // (position, normal, uv, tangent, ...) tuple — matching the
            // way the engine consumes interleaved vertex buffers today.
            const ufbx_uint32_list& faceIndices = part
                ? part->face_indices
                : ufbx_uint32_list{};
            const size_t faceCount = part ? part->num_faces : uMesh->num_faces;

            // Cache vertex dedup so attribute-split corners coincide where
            // appropriate. The dedup key is a tuple of per-attribute
            // index-lookups so a vertex split across UV/normal seams gets
            // its own entry but shared corners are reused.
            FastHashMap<VertexDedupKey, uint32, VertexDedupKeyHash> vertexCache;
            mesh.Vertices.reserve(uMesh->num_vertices);

            // Parallel to mesh.Vertices: the originating ufbx mesh vertex
            // (= index into vertex_position.values). Used below to look up
            // skinning weights via skin_deformer.vertices[srcVert].
            std::vector<uint32_t> vertSourceVertex;
            vertSourceVertex.reserve(uMesh->num_vertices);

            const bool hasNormal    = uMesh->vertex_normal.exists;
            const bool hasUV        = uMesh->vertex_uv.exists;
            const bool hasUV1       = uMesh->uv_sets.count >= 2u && uMesh->uv_sets.data[1].vertex_uv.exists;
            std::array<bool, 8> hasUVSet{};
            std::array<uint32_t, 8> uvSetToExtraIndex{};
            size_t extraUvCount = 0;
            for (size_t uvi = 2; uvi < 8u && uvi < uMesh->uv_sets.count; ++uvi)
            {
                if (uMesh->uv_sets.data[uvi].vertex_uv.exists)
                {
                    hasUVSet[uvi] = true;
                    uvSetToExtraIndex[uvi] = static_cast<uint32_t>(extraUvCount++);
                }
            }
            const bool hasTangent   = uMesh->vertex_tangent.exists;
            const bool hasBitangent = uMesh->vertex_bitangent.exists;
            const bool hasColor     = uMesh->vertex_color.exists;
            if (hasUV1)
                mesh.TexCoords1.reserve(uMesh->num_vertices * 2u);
            if (extraUvCount > 0)
            {
                mesh.ExtraTexCoords.resize(extraUvCount);
                for (Vector<float>& uvSet : mesh.ExtraTexCoords)
                    uvSet.reserve(uMesh->num_vertices * 2u);
            }
            if (hasColor)
                mesh.Color0.reserve(uMesh->num_vertices * 4u);

            auto getMeshIndex = [&](size_t f) -> ufbx_face
            {
                const uint32_t fi = part ? faceIndices.data[f] : static_cast<uint32_t>(f);
                return uMesh->faces.data[fi];
            };

            auto emitVertexForMeshIndex = [&](uint32_t srcIndex) -> uint32
            {
                const uint32_t posIdx  = uMesh->vertex_position.indices.data[srcIndex];
                const uint32_t nrmIdx  = hasNormal    ? uMesh->vertex_normal.indices.data[srcIndex]    : 0;
                const uint32_t uvIdx   = hasUV        ? uMesh->vertex_uv.indices.data[srcIndex]        : 0;
                const uint32_t uv1Idx  = hasUV1       ? uMesh->uv_sets.data[1].vertex_uv.indices.data[srcIndex] : 0;
                std::array<uint32_t, 8> uvSetIndices{};
                for (size_t uvi = 2; uvi < 8u; ++uvi)
                {
                    if (hasUVSet[uvi])
                        uvSetIndices[uvi] = uMesh->uv_sets.data[uvi].vertex_uv.indices.data[srcIndex];
                }
                const uint32_t tanIdx  = hasTangent   ? uMesh->vertex_tangent.indices.data[srcIndex]   : 0;
                const uint32_t btIdx   = hasBitangent ? uMesh->vertex_bitangent.indices.data[srcIndex] : 0;
                const uint32_t colIdx  = hasColor     ? uMesh->vertex_color.indices.data[srcIndex]     : 0;
                const VertexDedupKey key{
                    posIdx, nrmIdx, uvIdx, uv1Idx,
                    uvSetIndices[2], uvSetIndices[3], uvSetIndices[4],
                    uvSetIndices[5], uvSetIndices[6], uvSetIndices[7],
                    tanIdx, btIdx, colIdx};
                if (auto it = vertexCache.find(key); it != vertexCache.end())
                    return it->second;

                Vertex v{};
                const ufbx_vec3 p = ufbx_transform_position(&geometryToNode, uMesh->vertex_position.values.data[posIdx]);
                const ufbx_vec3 convertedP = ConvertFbxVec3(p, axisConversion, unitScale);
                v.Position[0] = static_cast<float>(convertedP.x);
                v.Position[1] = static_cast<float>(convertedP.y);
                v.Position[2] = static_cast<float>(convertedP.z);
                if (hasNormal)
                {
                    const ufbx_vec3 n = ufbx_transform_direction(&geometryToNode, uMesh->vertex_normal.values.data[nrmIdx]);
                    const ufbx_vec3 convertedN = ConvertFbxVec3(n, axisConversion, 1.0f);
                    v.Normal[0] = static_cast<float>(convertedN.x);
                    v.Normal[1] = static_cast<float>(convertedN.y);
                    v.Normal[2] = static_cast<float>(convertedN.z);
                }
                if (hasUV)
                {
                    const ufbx_vec2 uv = uMesh->vertex_uv.values.data[uvIdx];
                    v.TexCoords[0] = static_cast<float>(uv.x);
                    v.TexCoords[1] = 1.0f - static_cast<float>(uv.y);
                }

                for (int c = 0; c < 3; ++c)
                {
                    mesh.MinBounds[c] = std::min(mesh.MinBounds[c], v.Position[c]);
                    mesh.MaxBounds[c] = std::max(mesh.MaxBounds[c], v.Position[c]);
                }
                const uint32 newVertIndex = static_cast<uint32>(mesh.Vertices.size());
                mesh.Vertices.push_back(v);
                if (hasColor)
                {
                    const ufbx_vec4 color = uMesh->vertex_color.values.data[colIdx];
                    mesh.Color0.push_back(static_cast<float>(color.x));
                    mesh.Color0.push_back(static_cast<float>(color.y));
                    mesh.Color0.push_back(static_cast<float>(color.z));
                    mesh.Color0.push_back(static_cast<float>(color.w));
                }
                if (hasUV1)
                {
                    const ufbx_vec2 uv1 = uMesh->uv_sets.data[1].vertex_uv.values.data[uv1Idx];
                    mesh.TexCoords1.push_back(static_cast<float>(uv1.x));
                    mesh.TexCoords1.push_back(1.0f - static_cast<float>(uv1.y));
                }
                for (size_t uvi = 2; uvi < 8u; ++uvi)
                {
                    if (!hasUVSet[uvi])
                        continue;
                    const uint32_t extraIndex = uvSetToExtraIndex[uvi];
                    const ufbx_vertex_vec2& uvAttrib = uMesh->uv_sets.data[uvi].vertex_uv;
                    const ufbx_vec2 uv = uvAttrib.values.data[uvSetIndices[uvi]];
                    mesh.ExtraTexCoords[extraIndex].push_back(static_cast<float>(uv.x));
                    mesh.ExtraTexCoords[extraIndex].push_back(1.0f - static_cast<float>(uv.y));
                }
                vertSourceVertex.push_back(posIdx);
                vertexCache.emplace(key, newVertIndex);
                return newVertIndex;
            };

            for (size_t f = 0; f < faceCount; ++f)
            {
                const ufbx_face face = getMeshIndex(f);
                if (mesh.PrimitiveTopology == MeshPrimitiveTopology::Points)
                {
                    if (face.num_indices == 1)
                        mesh.Indices.push_back(emitVertexForMeshIndex(face.index_begin));
                    continue;
                }
                if (mesh.PrimitiveTopology == MeshPrimitiveTopology::Lines)
                {
                    if (face.num_indices == 2)
                    {
                        mesh.Indices.push_back(emitVertexForMeshIndex(face.index_begin + 0));
                        mesh.Indices.push_back(emitVertexForMeshIndex(face.index_begin + 1));
                    }
                    continue;
                }
                if (face.num_indices < 3)
                    continue;

                const uint32_t numTris = ufbx_triangulate_face(triBuf.data(), triBuf.size(), uMesh, face);
                for (uint32_t t = 0; t < numTris; ++t)
                {
                    uint32 outIdx[3] = {0, 0, 0};
                    for (int corner = 0; corner < 3; ++corner)
                    {
                        const uint32_t srcIndex = triBuf[t * 3 + corner];

                        const uint32_t posIdx  = uMesh->vertex_position.indices.data[srcIndex];
                        const uint32_t nrmIdx  = hasNormal    ? uMesh->vertex_normal.indices.data[srcIndex]    : 0;
                        const uint32_t uvIdx   = hasUV        ? uMesh->vertex_uv.indices.data[srcIndex]        : 0;
                        const uint32_t uv1Idx  = hasUV1       ? uMesh->uv_sets.data[1].vertex_uv.indices.data[srcIndex] : 0;
                        std::array<uint32_t, 8> uvSetIndices{};
                        for (size_t uvi = 2; uvi < 8u; ++uvi)
                        {
                            if (hasUVSet[uvi])
                                uvSetIndices[uvi] = uMesh->uv_sets.data[uvi].vertex_uv.indices.data[srcIndex];
                        }
                        const uint32_t tanIdx  = hasTangent   ? uMesh->vertex_tangent.indices.data[srcIndex]   : 0;
                        const uint32_t btIdx   = hasBitangent ? uMesh->vertex_bitangent.indices.data[srcIndex] : 0;
                        const uint32_t colIdx  = hasColor     ? uMesh->vertex_color.indices.data[srcIndex]     : 0;
                        const VertexDedupKey key{
                            posIdx, nrmIdx, uvIdx, uv1Idx,
                            uvSetIndices[2], uvSetIndices[3], uvSetIndices[4],
                            uvSetIndices[5], uvSetIndices[6], uvSetIndices[7],
                            tanIdx, btIdx, colIdx};

                        if (auto it = vertexCache.find(key); it != vertexCache.end())
                        {
                            outIdx[corner] = it->second;
                            continue;
                        }

                        Vertex v{};
                        // Bake the node's geometry transform, then apply the
                        // source FBX axes -> engine axes conversion so vertices
                        // land node-local. Direction vectors get no unit scaling.
                        const ufbx_vec3 p = ufbx_transform_position(&geometryToNode, uMesh->vertex_position.values.data[posIdx]);
                        const ufbx_vec3 convertedP = ConvertFbxVec3(p, axisConversion, unitScale);
                        v.Position[0] = static_cast<float>(convertedP.x);
                        v.Position[1] = static_cast<float>(convertedP.y);
                        v.Position[2] = static_cast<float>(convertedP.z);

                        if (hasNormal)
                        {
                            const ufbx_vec3 n = ufbx_transform_direction(&geometryToNode, uMesh->vertex_normal.values.data[nrmIdx]);
                            const ufbx_vec3 convertedN = ConvertFbxVec3(n, axisConversion, 1.0f);
                            v.Normal[0] = static_cast<float>(convertedN.x);
                            v.Normal[1] = static_cast<float>(convertedN.y);
                            v.Normal[2] = static_cast<float>(convertedN.z);
                        }
                        if (hasUV)
                        {
                            const ufbx_vec2 uv = uMesh->vertex_uv.values.data[uvIdx];
                            v.TexCoords[0] = static_cast<float>(uv.x);
                            // FBX V origin is at the bottom; flip to match
                            // Vulkan textures (row 0 at top).
                            v.TexCoords[1] = 1.0f - static_cast<float>(uv.y);
                        }
                        if (hasTangent)
                        {
                            const ufbx_vec3 tg = ufbx_transform_direction(&geometryToNode, uMesh->vertex_tangent.values.data[tanIdx]);
                            const ufbx_vec3 convertedTangent = ConvertFbxVec3(tg, axisConversion, 1.0f);
                            v.Tangent[0] = static_cast<float>(convertedTangent.x);
                            v.Tangent[1] = static_cast<float>(convertedTangent.y);
                            v.Tangent[2] = static_cast<float>(convertedTangent.z);

                            // Recover handedness from the supplied bitangent
                            // (FBX provides explicit B; glTF provides w directly).
                            // Sign of dot(cross(N, T), B) tells us whether the
                            // bitangent goes the same direction as cross(N, T).
                            // Default +1 when no bitangent is supplied.
                            float handedness = 1.0f;
                            if (hasBitangent && hasNormal)
                            {
                                const uint32_t bitangentIdx = uMesh->vertex_bitangent.indices.data[srcIndex];
                                const ufbx_vec3 bt = ufbx_transform_direction(&geometryToNode, uMesh->vertex_bitangent.values.data[bitangentIdx]);
                                const ufbx_vec3 convertedBt = ConvertFbxVec3(bt, axisConversion, 1.0f);
                                const float bx = static_cast<float>(convertedBt.x);
                                const float by = static_cast<float>(convertedBt.y);
                                const float bz = static_cast<float>(convertedBt.z);
                                const float cx = v.Normal[1] * v.Tangent[2] - v.Normal[2] * v.Tangent[1];
                                const float cy = v.Normal[2] * v.Tangent[0] - v.Normal[0] * v.Tangent[2];
                                const float cz = v.Normal[0] * v.Tangent[1] - v.Normal[1] * v.Tangent[0];
                                const float dot = cx * bx + cy * by + cz * bz;
                                handedness = (dot < 0.0f) ? -1.0f : 1.0f;
                            }
                            v.Tangent[3] = handedness;
                        }

                        for (int c = 0; c < 3; ++c)
                        {
                            mesh.MinBounds[c] = std::min(mesh.MinBounds[c], v.Position[c]);
                            mesh.MaxBounds[c] = std::max(mesh.MaxBounds[c], v.Position[c]);
                        }

                        const uint32 newVertIndex = static_cast<uint32>(mesh.Vertices.size());
                        mesh.Vertices.push_back(v);
                        if (hasColor)
                        {
                            const ufbx_vec4 color = uMesh->vertex_color.values.data[colIdx];
                            mesh.Color0.push_back(static_cast<float>(color.x));
                            mesh.Color0.push_back(static_cast<float>(color.y));
                            mesh.Color0.push_back(static_cast<float>(color.z));
                            mesh.Color0.push_back(static_cast<float>(color.w));
                        }
                        if (hasUV1)
                        {
                            const ufbx_vec2 uv1 = uMesh->uv_sets.data[1].vertex_uv.values.data[uv1Idx];
                            mesh.TexCoords1.push_back(static_cast<float>(uv1.x));
                            mesh.TexCoords1.push_back(1.0f - static_cast<float>(uv1.y));
                        }
                        for (size_t uvi = 2; uvi < 8u; ++uvi)
                        {
                            if (!hasUVSet[uvi])
                                continue;
                            const uint32_t extraIndex = uvSetToExtraIndex[uvi];
                            const ufbx_vertex_vec2& uvAttrib = uMesh->uv_sets.data[uvi].vertex_uv;
                            const ufbx_vec2 uv = uvAttrib.values.data[uvSetIndices[uvi]];
                            mesh.ExtraTexCoords[extraIndex].push_back(static_cast<float>(uv.x));
                            mesh.ExtraTexCoords[extraIndex].push_back(1.0f - static_cast<float>(uv.y));
                        }
                        vertSourceVertex.push_back(posIdx);
                        vertexCache.emplace(key, newVertIndex);
                        outIdx[corner] = newVertIndex;
                    }

                    if (axisConversion.reverseWinding)
                    {
                        mesh.Indices.push_back(outIdx[0]);
                        mesh.Indices.push_back(outIdx[2]);
                        mesh.Indices.push_back(outIdx[1]);
                    }
                    else
                    {
                        mesh.Indices.push_back(outIdx[0]);
                        mesh.Indices.push_back(outIdx[1]);
                        mesh.Indices.push_back(outIdx[2]);
                    }
                }
            }

            // Skinning weights per logical vertex — ufbx exposes
            // `skin_deformer.vertices[]` indexed by mesh vertex (not by
            // corner index). vertSourceVertex maps each emitted Vertex
            // back to its source mesh vertex.
            if (skin && skin->vertices.count > 0 && !mesh.Vertices.empty())
            {
                const size_t vcount = mesh.Vertices.size();
                const bool useEightWeights = skin->max_weights_per_vertex > 4u;
                const size_t maxInfluences = useEightWeights ? 8u : 4u;
                mesh.Joints0.assign(vcount * 4u, 0u);
                mesh.Weights0.assign(vcount * 4u, 0.0f);
                if (useEightWeights)
                {
                    mesh.Joints1.assign(vcount * 4u, 0u);
                    mesh.Weights1.assign(vcount * 4u, 0.0f);
                }

                for (size_t vi = 0; vi < vcount; ++vi)
                {
                    const uint32_t srcVert = vertSourceVertex[vi];
                    if (srcVert >= skin->vertices.count)
                        continue;
                    const ufbx_skin_vertex sv = skin->vertices.data[srcVert];
                    uint16_t j8[8] = {};
                    float w8[8] = {};
                    for (uint32_t wi = 0; wi < sv.num_weights; ++wi)
                    {
                        const ufbx_skin_weight sw = skin->weights.data[sv.weight_begin + wi];
                        if (sw.cluster_index >= skin->clusters.count)
                            continue;
                        const ufbx_skin_cluster* cluster = skin->clusters.data[sw.cluster_index];
                        if (!cluster || !cluster->bone_node)
                            continue;
                        const auto it = nodeToBoneIndex.find(cluster->bone_node);
                        if (it == nodeToBoneIndex.end())
                            continue;
                        AddVertexInfluence(j8, w8, maxInfluences, it->second, static_cast<float>(sw.weight));
                    }
                    NormalizeWeights(w8, maxInfluences);

                    uint16_t* j0 = mesh.Joints0.data() + vi * 4u;
                    float*    w0 = mesh.Weights0.data() + vi * 4u;
                    for (size_t k = 0; k < 4u; ++k)
                    {
                        j0[k] = j8[k];
                        w0[k] = w8[k];
                    }
                    if (useEightWeights)
                    {
                        uint16_t* j1 = mesh.Joints1.data() + vi * 4u;
                        float*    w1 = mesh.Weights1.data() + vi * 4u;
                        for (size_t k = 0; k < 4u; ++k)
                        {
                            j1[k] = j8[k + 4u];
                            w1[k] = w8[k + 4u];
                        }
                    }
                }
                // Mark the mesh as skinned when the joint/weight arrays were
                // populated correctly. Note: IsSkinned() reads `Skinned`, so
                // the size check has to be evaluated manually here.
                mesh.Skinned = !mesh.Vertices.empty()
                            && mesh.Joints0.size() == mesh.Vertices.size() * 4u
                            && mesh.Weights0.size() == mesh.Vertices.size() * 4u;
            }

            if (!mesh.HasColor0())
                mesh.Color0.clear();
            if (!mesh.HasTexCoords1())
                mesh.TexCoords1.clear();
            for (auto it = mesh.ExtraTexCoords.begin(); it != mesh.ExtraTexCoords.end();)
            {
                if (it->size() != mesh.Vertices.size() * 2u)
                    it = mesh.ExtraTexCoords.erase(it);
                else
                    ++it;
            }

            // Per-vertex deltas of the blend shape being read; stored sparse.
            Vector<float> positionDeltas;
            Vector<float> normalDeltas;
            size_t nonFiniteDefaults = 0;
            String firstNonFiniteDefault;
            size_t channelIndex = 0; // Every channel of the mesh, as BlendShapeName counts them.
            for (const ufbx_blend_deformer* blend : uMesh->blend_deformers)
            {
                if (!blend)
                    continue;
                for (const ufbx_blend_channel* channel : blend->channels)
                {
                    const size_t thisChannelIndex = channelIndex++;
                    if (!channel || channel->keyframes.count == 0)
                        continue;

                    const ufbx_blend_shape* shape =
                        channel->target_shape
                            ? channel->target_shape
                            : channel->keyframes.data[channel->keyframes.count - 1u].shape;
                    if (!shape)
                        continue;

                    String targetName = FbxImport::BlendShapeName(*channel, thisChannelIndex);

                    positionDeltas.assign(mesh.Vertices.size() * 3u, 0.0f);
                    normalDeltas.clear();
                    if (shape->normal_offsets.count > 0)
                        normalDeltas.assign(mesh.Vertices.size() * 3u, 0.0f);

                    bool anyPosition = false;
                    bool anyNormal = false;
                    for (size_t vi = 0; vi < mesh.Vertices.size(); ++vi)
                    {
                        const uint32_t srcVert = vertSourceVertex[vi];
                        const uint32_t offsetIndex = ufbx_get_blend_shape_offset_index(shape, srcVert);
                        if (offsetIndex == UFBX_NO_INDEX)
                            continue;

                        if (offsetIndex < shape->position_offsets.count)
                        {
                            const ufbx_vec3 delta = ConvertFbxVec3(
                                shape->position_offsets.data[offsetIndex], axisConversion, unitScale);
                            float* outDelta = positionDeltas.data() + vi * 3u;
                            outDelta[0] = static_cast<float>(delta.x);
                            outDelta[1] = static_cast<float>(delta.y);
                            outDelta[2] = static_cast<float>(delta.z);
                            anyPosition = true;
                        }
                        if (offsetIndex < shape->normal_offsets.count && !normalDeltas.empty())
                        {
                            const ufbx_vec3 delta = ConvertFbxVec3(
                                shape->normal_offsets.data[offsetIndex], axisConversion, 1.0f);
                            float* outDelta = normalDeltas.data() + vi * 3u;
                            outDelta[0] = static_cast<float>(delta.x);
                            outDelta[1] = static_cast<float>(delta.y);
                            outDelta[2] = static_cast<float>(delta.z);
                            anyNormal = true;
                        }
                    }

                    if (!anyNormal)
                        normalDeltas.clear();
                    if (anyPosition || anyNormal)
                    {
                        // ufbx gives the weight as a fraction (DeformPercent * 0.01). A weight that is not a
                        // finite float imports as 0, as in the glTF loader.
                        const float defaultWeight = static_cast<float>(channel->weight);
                        if (!std::isfinite(defaultWeight) && nonFiniteDefaults++ == 0)
                            firstNonFiniteDefault = targetName;
                        mesh.MorphTargetDefaultWeights.push_back(std::isfinite(defaultWeight) ? defaultWeight : 0.0f);
                        mesh.MorphTargets.push_back(MakeSparseMorphTarget(
                            std::move(targetName), mesh.Vertices.size(), positionDeltas, normalDeltas, {}));
                    }
                }
            }
            if (nonFiniteDefaults > 0)
                Logger::Log::Warning("ModelAsset::LoadFBX '{}': mesh '{}' gives {} blend {} a default weight that is "
                                     "not a finite number; the import uses 0. The first: '{}'.",
                                     GetName(), mesh.Name, nonFiniteDefaults,
                                     nonFiniteDefaults == 1 ? "shape" : "shapes", firstNonFiniteDefault);

            if (meshBinds.Fit == SkinBindFit::Rebased && mesh.IsSkinned())
            {
                RebaseSkinnedMesh(mesh, meshBinds.Rebase);
                skinnedMeshRebased = true;
            }

            if (loaderOptions.GenerateMissingTangents)
                GenerateMeshTangents(mesh);

            // The further nodes instancing this mesh. The vertices carry the first
            // node's geometry_to_node, so a further node draws them through
            // geometry_to_node(it) * inverse(geometry_to_node(first)) below its node.
            if (!mesh.IsSkinned() && mesh.SourceNodeIndex >= 0 && uMesh->instances.count > 1)
            {
                const ufbx_matrix firstNodeToGeometry = ufbx_matrix_invert(&geometryToNode);
                for (size_t instanceIndex = 1; instanceIndex < uMesh->instances.count; ++instanceIndex)
                {
                    const ufbx_node* instanceNode = uMesh->instances.data[instanceIndex];
                    const auto it = instanceNode ? nodeToBoneIndex.find(instanceNode) : nodeToBoneIndex.end();
                    if (it == nodeToBoneIndex.end())
                        continue;
                    const ufbx_matrix nodeLocal =
                        ufbx_matrix_mul(&instanceNode->geometry_to_node, &firstNodeToGeometry);
                    const ufbx_matrix nodeWorld = ufbx_matrix_mul(&instanceNode->node_to_world, &nodeLocal);
                    MeshPlacement& placement = mesh.ExtraPlacements.emplace_back();
                    placement.SourceNodeIndex = static_cast<int32>(it->second);
                    StoreUfbxMatrixAsColumnMajorTargetSpace(nodeWorld, axisConversion, unitScale,
                                                            placement.SourceNodeTransform);
                    StoreUfbxMatrixAsColumnMajorTargetSpace(nodeLocal, axisConversion, unitScale,
                                                            placement.SourceNodeLocalTransform);
                }
            }

            if (mesh.Vertices.empty() || mesh.Indices.empty())
                continue;
            BakeAndNoteUndrivenMorphTargets(mesh, mi, undrivenMorphTargets);
            m_Meshes.push_back(std::move(mesh));
        }
    }
    ReportUndrivenMorphTargets("FBX", GetPath(), undrivenMorphTargets);
    // A changed base shape gets its own cooked LODs and far forms; every other file keeps its key.
    if (undrivenMorphTargets.BaseShapeChanged)
        m_ParseOptionsHash = Hashing::Fnv1a64Value(m_ParseOptionsHash, kUndrivenMorphDefaultsBakedSalt);
    if (skinnedMeshRebased)
        m_ParseOptionsHash = Hashing::Fnv1a64Value(m_ParseOptionsHash, kSkinBindsRebasedSalt);

    // ---------------------------------------------------------------
    // FBX LOD groups (C2c). ufbx surfaces Maya/Max LOD groups first-class in
    // scene->lod_groups: each owns a node whose children are the LOD models in
    // order, with per-level switch distances. Resolve each group's per-level mesh
    // node (descending through Maya's intermediate LOD_<n> transform wrappers) and
    // switch distance, then consume the lower levels into LOD0's submeshes so they
    // never render standalone. Runs before ConsumeLodSuffixFamilies (the shared
    // post-load pass) so LOD groups outrank the _LOD name-suffix source.
    if (scene->lod_groups.count > 0)
    {
        Vector<FbxLodGroup> lodGroups;
        lodGroups.reserve(scene->lod_groups.count);
        for (size_t gi = 0; gi < scene->lod_groups.count; ++gi)
        {
            const ufbx_lod_group* lg = scene->lod_groups.data[gi];
            if (!lg || lg->instances.count == 0)
                continue;
            const ufbx_node* owner = lg->instances.data[0];
            const std::string groupName(owner->name.data, owner->name.length);
            const size_t levelCount = std::min(lg->lod_levels.count, owner->children.count);
            if (levelCount < 2u)
            {
                Logger::Log::Warning(
                    "ModelAsset::LoadFBX '{}': LOD group '{}' has fewer than 2 levels; "
                    "leaving its mesh standalone.", GetName(), groupName);
                continue;
            }

            // Child order is not level order: the FBX only guarantees lod_levels
            // runs parallel to children, and exporters do write them out of order
            // (LOD1, LOD2, LOD0 among others). Resolve the order from the group's
            // own data before anything reads a "first" child.
            Vector<FbxLodGroupChild> groupChildren;
            groupChildren.reserve(levelCount);
            for (size_t k = 0; k < levelCount; ++k)
            {
                FbxLodGroupChild child;
                child.SwitchDistance = static_cast<float>(lg->lod_levels.data[k].distance);
                if (const ufbx_node* childNode = owner->children.data[k])
                    child.Name.assign(childNode->name.data, childNode->name.length);
                groupChildren.push_back(std::move(child));
            }

            FbxLodGroupOrder resolved = ResolveFbxLodGroupOrder(groupChildren, lg->relative_distances);
            Vector<uint32>& order = resolved.Levels;
            if (order.empty())
            {
                Logger::Log::Warning(
                    "ModelAsset::LoadFBX '{}': LOD group '{}' carries neither distinct switch "
                    "distances nor _LOD-numbered child names, so its level order cannot be "
                    "derived; using the file's child order. Re-export with switch distances, or "
                    "name the level nodes '<mesh>_LOD0', '<mesh>_LOD1', ...",
                    GetName(), groupName);
                order.resize(levelCount);
                std::iota(order.begin(), order.end(), 0u);
            }
            else
            {
                const auto describe = [&](const Vector<uint32>& levels) {
                    std::string text;
                    for (uint32 childIndex : levels)
                    {
                        if (!text.empty())
                            text += ", ";
                        text += groupChildren[childIndex].Name;
                    }
                    return text;
                };
                if (!resolved.OverriddenDistanceOrder.empty())
                {
                    Logger::Log::Warning(
                        "ModelAsset::LoadFBX '{}': LOD group '{}' disagrees with itself — its level "
                        "names give the order [{}] and its switch distances give [{}]. Importing in "
                        "name order and falling back to the default switch thresholds. Re-export "
                        "with thresholds that match the level names to choose the distances.",
                        GetName(), groupName, describe(order),
                        describe(resolved.OverriddenDistanceOrder));
                }
                else
                {
                    bool reordered = false;
                    for (size_t k = 0; k < order.size(); ++k)
                        reordered = reordered || order[k] != static_cast<uint32>(k);
                    if (reordered)
                        Logger::Log::Info(
                            "ModelAsset::LoadFBX '{}': LOD group '{}' stores its levels out of order; "
                            "importing in the level order its own data gives.", GetName(), groupName);
                }
            }

            const ufbx_node* lod0Node = FindPrimaryMeshNode(owner->children.data[order[0]]);
            if (!lod0Node)
            {
                Logger::Log::Warning(
                    "ModelAsset::LoadFBX '{}': LOD group '{}' LOD0 has no mesh; leaving its "
                    "meshes standalone.", GetName(), groupName);
                continue;
            }

            FbxLodGroup group;
            group.Lod0Node = nodeIndexOf(lod0Node);
            group.RelativeDistances = lg->relative_distances;
            group.UnitScale = unitScale;
            for (size_t k = 1; k < order.size(); ++k)
            {
                const ufbx_node* levelNode = FindPrimaryMeshNode(owner->children.data[order[k]]);
                if (!levelNode)
                    break; // a gap ends the chain (contiguous from LOD1)
                group.LowerNodes.push_back(nodeIndexOf(levelNode));
                // Only the distances themselves can seed switch coverages. When the
                // level names decided the order, ufbx's positional entries — including
                // the synthetic level-0 one — do not describe these levels, so the
                // chain takes the default threshold table instead.
                if (resolved.FromSwitchDistances)
                    group.SwitchDistances.push_back(
                        static_cast<float>(lg->lod_levels.data[order[k]].distance));
            }
            if (!group.LowerNodes.empty())
                lodGroups.push_back(std::move(group));
        }
        if (!lodGroups.empty())
            AssembleFbxLodGroupChains(m_Meshes, lodGroups, GetName());
    }

    // ---------------------------------------------------------------
    // Animations — names, presence flag, and one embedded clip for each
    // stack that animates a property, loaded with the model.
    // ---------------------------------------------------------------
    m_HasAnimations = scene->anim_stacks.count > 0;
    m_AnimationNames.reserve(scene->anim_stacks.count);
    m_EmbeddedClipGuids.reserve(scene->anim_stacks.count);
    std::vector<std::shared_ptr<AnimationClip>> clips;
    for (size_t ai = 0; ai < scene->anim_stacks.count; ++ai)
    {
        const ufbx_anim_stack* stack = scene->anim_stacks.data[ai];
        if (stack->name.length > 0)
            m_AnimationNames.emplace_back(stack->name.data, stack->name.length);
        else
            m_AnimationNames.emplace_back("Animation " + std::to_string(ai));

        // Eagerly load + register each embedded clip into the runtime
        // ClipStore under a stable derived GUID. Consumers (Animator
        // component, inspector, preview) only ever resolve `clipGuid` →
        // ClipStore index; there is no separate "model index" path.
        const GUID clipGuid = MintEmbeddedClipGuid(static_cast<uint32>(ai));
        if (!StackAnimatesAnyProperty(*stack))
            continue;

        auto clip = std::make_shared<AnimationClip>(clipGuid, modelPathForExternalTextures);
        clip->SetSelectedAnimationIndex(static_cast<uint32>(ai));
        // Populate the clip's source-model path so cross-rig auto-bootstrap
        // (AnimationSystem.cpp:200-262) can fire its fast path. Without
        // this, the FBX-derived clips slip through the structural body-
        // bone fallback when target + source rigs share bone indices
        // (e.g., Synty BusinessMale + A_Walk_F_Masc).
        clip->SetSource(AssetReference(GetGUID(), AssetType::Model, PathToUtf8(GetPath())), static_cast<uint32>(ai));
        clips.push_back(std::move(clip));
    }

    // One parse of the bytes this load holds serves every clip; Load() would
    // read the file again for each clip.
    AnimationClip::LoadFbxClipsFromData(data, clips);
    for (std::shared_ptr<AnimationClip>& clip : clips)
    {
        const uint32 ai = clip->GetSelectedAnimationIndex();
        if (clip->GetState() != AssetState::Loaded)
        {
            Logger::Log::Warning("ModelAsset: failed to load embedded clip {} of '{}'",
                                 ai, GetName());
        }
        else if (clip->IsEmpty())
        {
            Logger::Log::Warning("ModelAsset: animation '{}' of '{}' has no length and no key, so it "
                                 "cannot play. Add a key to it in the source file, or delete it there.",
                                 m_AnimationNames[ai], GetName());
        }
        else
        {
            const GUID clipGuid = clip->GetGUID();
            StageOrPublishRuntimeClip(clipGuid, std::move(clip));
        }
    }

    skeleton->ComputeTopologicalSort();

    size_t totalVerts = 0;
    size_t totalIndices = 0;
    for (const auto& mesh : m_Meshes)
    {
        totalVerts += mesh.Vertices.size();
        totalIndices += mesh.Indices.size();
    }
    Logger::Log::Info("ModelAsset::LoadFBX '{}': meshes={}, verts={}, indices={}, bones={}, anims={}, cameras={}, lights={}, helpers={}",
                      GetName(), m_Meshes.size(), totalVerts, totalIndices, boneCount,
                      scene->anim_stacks.count, m_Cameras.size(), m_Lights.size(), m_SceneNodes.size());

    ufbx_free_scene(scene);

    // The asset is valid if it carried *anything* useful — geometry, an
    // armature, or animation curves. Animation-only FBXes (e.g. Synty
    // anim packs) ship no meshes; we still want them in the asset
    // registry so AnimationClip can read clips from them.
    return !m_Meshes.empty() || m_HasAnimations || boneCount > 0
        || !m_Cameras.empty() || !m_Lights.empty() || !m_SceneNodes.empty();
}

// Called from PostLoad AFTER authored-slot and generated/cooked LOD
// resolution: those append triangles whose UV footprints the load-time mesh
// set does not cover, so demoting any earlier could miss a cutout an LOD
// still reaches. Lives in this TU for the file-local footprint machinery;
// only FBX-merge-inferred Mask (AlphaModeInferred) is eligible, so the call
// is a no-op for every other loader.
void ModelAsset::DemoteInferredMaskMaterials()
{
    if (const uint32 demoted =
            DemoteMaskMaterialsWithOpaqueUVFootprint(m_Meshes, m_Materials, m_EmbeddedImages, GetName()))
    {
        Logger::Log::Info(
            "ModelAsset '{}': demoted {} inferred-Mask material(s) to Opaque "
            "(fully-opaque diffuse-UV footprint)",
            GetName(), demoted);
    }
}

namespace
{
// A material map of an FBX, the file that LoadFBX finds for it, and how LoadFBX uses that file.
struct FbxNamedTexture
{
    const char* Map = "";
    bool FillsSlot = true;
    bool Decoded = false; // LoadFBX decodes the file for an alpha merge.
    TextureOnDisk File;
};

// The file that LoadFBX finds for `texture`, read by a slot of map kind `kind`. Nothing for no texture or for
// embedded content. The searches list each folder once through `listings`.
TextureOnDisk FindFbxTextureFile(const ufbx_texture* texture, const std::filesystem::path& modelDir, FbxMapKind kind,
                                 const AssetSourceScope& scope, FolderListings& listings)
{
    if (texture == nullptr || texture->content.size > 0)
        return {};
    TextureOnDisk found = ResolveTextureOnDisk(texture, modelDir, kind, scope, listings);
    found.File = found.File.lexically_normal();
    found.OutsideProject = found.OutsideProject.lexically_normal();
    return found;
}

// True when LoadFBX loads an image for `texture`: embedded content or the file of `found`.
bool FbxTextureLoads(const ufbx_texture* texture, const TextureOnDisk& found)
{
    return texture != nullptr && (texture->content.size > 0 || !found.File.empty());
}
} // namespace

String FbxImport::BlendShapeName(const ufbx_blend_channel& channel, size_t channelIndex)
{
    if (channel.name.length > 0)
        return String(channel.name.data, channel.name.length);
    const ufbx_blend_shape* shape = channel.target_shape;
    if (!shape && channel.keyframes.count > 0)
        shape = channel.keyframes.data[channel.keyframes.count - 1u].shape;
    if (shape && shape->name.length > 0)
        return String(shape->name.data, shape->name.length);
    return "morph_" + std::to_string(channelIndex);
}

Vector<FbxImport::TextureFileUse> FbxImport::ListTextureFileUses(const std::filesystem::path& modelPath)
{
    Vector<TextureFileUse> uses;
    if (LowerCaseExtension(modelPath) != ".fbx")
        return uses;
    const std::string utf8Path = PathToUtf8(modelPath); // ufbx reads a file name as UTF-8.
    ufbx_load_opts options = MakeFbxLoadOptions(ResolveFbxLoaderOptions(modelPath), utf8Path);
    // Only the materials are read: no geometry or animation.
    options.ignore_geometry = true;
    options.ignore_animation = true;
    // A shared read, so that an external tool can replace or delete the model while the list reads it.
    ByteBuffer bytes;
    if (!ReadFileBytesShared(modelPath, bytes))
        return uses;
    ufbx_error error{};
    ufbx_scene* scene = ufbx_load_memory(bytes.Data(), bytes.Size(), &options, &error);
    if (!scene)
        return uses;
    const std::unique_ptr<ufbx_scene, decltype(&ufbx_free_scene)> owned(scene, &ufbx_free_scene);
    const std::filesystem::path modelDir = modelPath.parent_path();
    const AssetSourceScope scope;
    FolderListings listings;
    const auto findFile = [&](const ufbx_texture* texture, FbxMapKind kind)
    { return FindFbxTextureFile(texture, modelDir, kind, scope, listings); };
    for (size_t index = 0; index < scene->materials.count; ++index)
    {
        const FbxSlotTextures chosen = ChooseFbxSlotTextures(*scene->materials.data[index]);
        // LoadFBX merges an opacity image into the albedo's alpha: it decodes both files, and the opacity file fills
        // no slot of its own. It reads the transparency map only when the opacity map gives no image.
        const TextureOnDisk opacity = findFile(chosen.Opacity, FbxMapKind::Opacity);
        const bool opacityLoads = FbxTextureLoads(chosen.Opacity, opacity);
        const ufbx_texture* transparencyTexture = opacityLoads ? nullptr : chosen.Transparency;
        const TextureOnDisk transparency = findFile(transparencyTexture, FbxMapKind::Opacity);
        const bool mergesAlpha = opacityLoads || FbxTextureLoads(transparencyTexture, transparency);
        // ModelMaterialBridge binds the specular map as metallicRoughnessMap only when LoadFBX loads no roughness or
        // metallic map.
        const TextureOnDisk roughness = findFile(chosen.Roughness, FbxMapKind::Roughness);
        const TextureOnDisk metallic = findFile(chosen.Metallic, FbxMapKind::Metallic);
        const bool separateMaps = FbxTextureLoads(chosen.Roughness, roughness) || FbxTextureLoads(chosen.Metallic, metallic);
        const FbxNamedTexture named[] = {
            {"albedoMap", true, mergesAlpha, findFile(chosen.Diffuse, FbxMapKind::Color)},
            {"normalMap", true, false, findFile(chosen.Normal, FbxMapKind::Normal)},
            {separateMaps ? "specularColor" : "metallicRoughnessMap", !separateMaps, false,
             findFile(chosen.Specular, FbxMapKind::Specular)},
            {"emissiveMap", true, false, findFile(chosen.Emissive, FbxMapKind::Emissive)},
            {"aoMap", true, false, findFile(chosen.Occlusion, FbxMapKind::Occlusion)},
            {"roughnessMap", true, false, roughness},
            {"metallicMap", true, false, metallic},
            {"opacity", false, true, opacity},
            {"opacity", false, true, transparency},
        };
        for (const FbxNamedTexture& entry : named)
        {
            const bool outside = entry.File.File.empty();
            const std::filesystem::path& path = outside ? entry.File.OutsideProject : entry.File.File;
            if (!path.empty())
                uses.push_back({static_cast<uint32>(index), entry.Map, entry.FillsSlot, path,
                                !outside && (entry.Decoded || entry.File.FoundByWalk), outside});
        }
    }
    return uses;
}

} // namespace GameEngine
