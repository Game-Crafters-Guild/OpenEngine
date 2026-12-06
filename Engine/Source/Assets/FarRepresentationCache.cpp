#include "Assets/FarRepresentationCache.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MeshLODGeometry.h"
#include "Assets/ModelAsset.h"
#include "Assets/RuntimeAssetMetadata.h"
#include "Engine/Rendering/MeshLODThresholds.h"
#include "FarRepresentationCacheDetail.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Mathematics/Vector3.h"
#include "Types/Fnv1a.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <system_error>
#include <type_traits>

namespace GameEngine
{

namespace
{

// "GEFR": GameEngine far representation, so a hex dump reads G-E-F-R.
constexpr uint32 kFarFormMagic = 0x47454652u;
// Bump when the byte layout changes; the bake's output version is kFarBakeVersion.
constexpr uint32 kFarFormFormatVersion = 8u;
// The 26 directions from a cube's center to its faces, edges and corners. They are not normalized: a vertex's reach
// along one direction is compared only with the reach of other vertices along the same direction.
constexpr std::array<Mathematics::Vector3, kFarFormReachPointCount> kFarFormReachAxes = {{
    {-1.0f, -1.0f, -1.0f}, {-1.0f, -1.0f, 0.0f}, {-1.0f, -1.0f, 1.0f}, {-1.0f, 0.0f, -1.0f}, {-1.0f, 0.0f, 0.0f},
    {-1.0f, 0.0f, 1.0f},   {-1.0f, 1.0f, -1.0f}, {-1.0f, 1.0f, 0.0f},  {-1.0f, 1.0f, 1.0f},  {0.0f, -1.0f, -1.0f},
    {0.0f, -1.0f, 0.0f},   {0.0f, -1.0f, 1.0f},  {0.0f, 0.0f, -1.0f},  {0.0f, 0.0f, 1.0f},   {0.0f, 1.0f, -1.0f},
    {0.0f, 1.0f, 0.0f},    {0.0f, 1.0f, 1.0f},   {1.0f, -1.0f, -1.0f}, {1.0f, -1.0f, 0.0f},  {1.0f, -1.0f, 1.0f},
    {1.0f, 0.0f, -1.0f},   {1.0f, 0.0f, 0.0f},   {1.0f, 0.0f, 1.0f},   {1.0f, 1.0f, -1.0f},  {1.0f, 1.0f, 0.0f},
    {1.0f, 1.0f, 1.0f},
}};
// The bytes of one stored part: its submesh, then its points.
constexpr std::size_t kFarFormPartBytes = sizeof(uint32) + kFarFormReachPointCount * 3 * sizeof(float);
// The full sphere of directions (2e); the atlas shape the config hash folds.
constexpr uint32 kFarAtlasFullSphere = 1u;
// The bytes of a wide block: a BC7 or a BC5 block.
constexpr uint32 kWideBlockBytes = 16u;
// The side of a BC7, BC5 or BC4 block, in texels.
constexpr uint32 kBlockTexels = 4u;
constexpr uint32 kBc4BytesPerBlock = 8u;
// Maps 0, 1 and 2, whose blocks are 16 bytes; map 3's are 8.
constexpr uint64 kWideBlockMapCount = 3u;

template <typename T>
void WriteScalar(std::ostream& os, const T& value)
{
    static_assert(std::is_trivially_copyable_v<T>);
    os.write(reinterpret_cast<const char*>(&value), sizeof(T));
}

template <typename T>
bool ReadScalar(const uint8* data, std::size_t size, std::size_t& cursor, T& out)
{
    static_assert(std::is_trivially_copyable_v<T>);
    if (cursor + sizeof(T) > size)
        return false;
    std::memcpy(&out, data + cursor, sizeof(T));
    cursor += sizeof(T);
    return true;
}

void WriteGuid(std::ostream& os, const GUID& guid)
{
    os.write(reinterpret_cast<const char*>(guid.GetData().data()), GUID::kSize);
}

bool ReadGuid(const uint8* data, std::size_t size, std::size_t& cursor, GUID& out)
{
    if (cursor + GUID::kSize > size)
        return false;
    GUID::Data bytes{};
    std::memcpy(bytes.data(), data + cursor, GUID::kSize);
    cursor += GUID::kSize;
    out = GUID(bytes);
    return true;
}

// The largest atlas side, in texels, of a valid layout; its level 0 bytes fit in 32 bits, so no size wraps.
constexpr uint64 kLargestAtlasSide = static_cast<uint64>(kFarFormFrameCount) * kFarFormLargestFrameSize;
static_assert((kLargestAtlasSide / kBlockTexels) * (kLargestAtlasSide / kBlockTexels) * kWideBlockBytes <=
              UINT32_MAX);

void WriteMaps(std::ostream& os, const Vector<Vector<uint8>>& levels)
{
    for (const Vector<uint8>& level : levels)
    {
        WriteScalar(os, static_cast<uint64>(level.size()));
        os.write(reinterpret_cast<const char*>(level.data()), static_cast<std::streamsize>(level.size()));
    }
}

// Reads one map's levels; `levelBytes` gives the bytes of each level of its format.
bool ReadMaps(const uint8* data, std::size_t size, std::size_t& cursor, const FarFormLayout& layout,
              uint64 (*levelBytes)(const FarFormLayout&, uint32), Vector<Vector<uint8>>& levels)
{
    levels.resize(layout.MipCount);
    for (uint32 level = 0; level < layout.MipCount; ++level)
    {
        uint64 bytes = 0;
        if (!ReadScalar(data, size, cursor, bytes) || bytes != levelBytes(layout, level) ||
            bytes > size - cursor)
            return false;
        levels[level].assign(data + cursor, data + cursor + bytes);
        cursor += static_cast<std::size_t>(bytes);
    }
    return true;
}

uint64 TextureSettingsHash(const AssetRegistry& registry, const std::filesystem::path& path)
{
    uint64 hash = Hashing::kFnv1a64OffsetBasis;
    for (const RuntimeAssetMetadataKey& key : kRuntimeAssetMetadataKeys)
    {
        if (key.Type != AssetType::Texture)
            continue;
        std::string value;
        const bool present = registry.TryGetMetaValue(path, key.Name, value);
        hash = Hashing::Fnv1a64(key.Name, std::strlen(key.Name), hash);
        hash = Hashing::Fnv1a64Value(hash, static_cast<uint8>(present));
        hash = Hashing::Fnv1a64(value.data(), value.size(), hash);
    }
    return hash;
}

// The bounds of a record that a reader accepts: at most kFarMatchMaxSizes sizes, every value finite, every
// direction an index of the direction set.
bool IsValidMatchSize(const FarMatchSizeRecord& size)
{
    return std::isfinite(size.SizePx) && std::isfinite(size.TolerantOverlap) && std::isfinite(size.Overlap) &&
           std::isfinite(size.Luminance) && size.TolerantOverlapDirection < kFarMatchDirectionCount &&
           size.OverlapDirection < kFarMatchDirectionCount && size.LuminanceDirection < kFarMatchDirectionCount &&
           size.Unscored <= kFarMatchDirectionCount && std::isfinite(size.Density) &&
           size.DensityDirection < kFarMatchDirectionCount && std::isfinite(size.ThinPartsKept) &&
           size.ThinPartsKeptDirection < kFarMatchDirectionCount;
}

bool IsValidMatchRecord(const FarMatchRecord& record)
{
    return record.Sizes.size() <= kFarMatchMaxSizes && std::isfinite(record.SwitchSizePx) &&
           std::isfinite(record.FloorPx) && std::isfinite(record.NormalResponse) &&
           record.NormalResponseDirection < kFarMatchDirectionCount &&
           std::all_of(record.Sizes.begin(), record.Sizes.end(), IsValidMatchSize);
}

void WriteMatchRecord(std::ostream& os, const FarMatchRecord& record)
{
    WriteScalar(os, record.SwitchSizePx);
    WriteScalar(os, record.StepsPerOctave);
    WriteScalar(os, record.FloorPx);
    WriteScalar(os, record.NormalResponse);
    WriteScalar(os, record.NormalResponseDirection);
    WriteScalar(os, static_cast<uint32>(record.Sizes.size()));
    for (const FarMatchSizeRecord& size : record.Sizes)
    {
        WriteScalar(os, size.SizePx);
        WriteScalar(os, size.TolerantOverlap);
        WriteScalar(os, size.TolerantOverlapDirection);
        WriteScalar(os, size.Overlap);
        WriteScalar(os, size.OverlapDirection);
        WriteScalar(os, size.Luminance);
        WriteScalar(os, size.LuminanceDirection);
        WriteScalar(os, size.Unscored);
        WriteScalar(os, size.Density);
        WriteScalar(os, size.DensityDirection);
        WriteScalar(os, size.ThinPartsKept);
        WriteScalar(os, size.ThinPartsKeptDirection);
    }
}

bool ReadMatchSize(const uint8* data, std::size_t size, std::size_t& cursor, FarMatchSizeRecord& entry)
{
    return ReadScalar(data, size, cursor, entry.SizePx) && ReadScalar(data, size, cursor, entry.TolerantOverlap) &&
           ReadScalar(data, size, cursor, entry.TolerantOverlapDirection) &&
           ReadScalar(data, size, cursor, entry.Overlap) && ReadScalar(data, size, cursor, entry.OverlapDirection) &&
           ReadScalar(data, size, cursor, entry.Luminance) && ReadScalar(data, size, cursor, entry.LuminanceDirection) &&
           ReadScalar(data, size, cursor, entry.Unscored) && ReadScalar(data, size, cursor, entry.Density) &&
           ReadScalar(data, size, cursor, entry.DensityDirection) &&
           ReadScalar(data, size, cursor, entry.ThinPartsKept) &&
           ReadScalar(data, size, cursor, entry.ThinPartsKeptDirection);
}

bool ReadMatchRecord(const uint8* data, std::size_t size, std::size_t& cursor, FarMatchRecord& record)
{
    uint32 count = 0;
    if (!ReadScalar(data, size, cursor, record.SwitchSizePx) || !ReadScalar(data, size, cursor, record.StepsPerOctave) ||
        !ReadScalar(data, size, cursor, record.FloorPx) || !ReadScalar(data, size, cursor, record.NormalResponse) ||
        !ReadScalar(data, size, cursor, record.NormalResponseDirection) || !ReadScalar(data, size, cursor, count) ||
        count > kFarMatchMaxSizes)
        return false;
    record.Sizes.resize(count);
    for (FarMatchSizeRecord& entry : record.Sizes)
        if (!ReadMatchSize(data, size, cursor, entry))
            return false;
    return IsValidMatchRecord(record);
}

} // namespace

uint32 FarFormMipCount(uint32 frameSize)
{
    if (frameSize < kFarFormSmallestFrameSize || !std::has_single_bit(frameSize))
        return 0u;
    return static_cast<uint32>(std::countr_zero(frameSize / kFarFormSmallestFrameSize)) + 1u;
}

uint64 FarFormAtlasLevelBytes(const FarFormLayout& layout, uint32 level)
{
    const uint64 side = static_cast<uint64>(layout.FrameCount) * (layout.FrameSize >> level);
    const uint64 blocks = side / kBlockTexels;
    return blocks * blocks * kWideBlockBytes;
}

uint64 FarFormTransmissionLevelBytes(const FarFormLayout& layout, uint32 level)
{
    const uint64 side = static_cast<uint64>(layout.FrameCount) * (layout.FrameSize >> level);
    const uint64 blocks = side / kBlockTexels;
    return blocks * blocks * kBc4BytesPerBlock;
}

FarFormSwitch MeasureFarFormSwitch(const ModelAsset& model, const FarCombination& combination)
{
    FarFormSwitch measured;
    const Vector<Mesh>& meshes = model.GetMeshes();
    for (uint32 submesh = 0; submesh < meshes.size() && submesh < combination.Materials.size(); ++submesh)
    {
        if (combination.Materials[submesh].IsNull())
            continue;
        const Mesh& mesh = meshes[submesh];
        const MeshLODGeometry geometry = ResolveMeshLODGeometry(mesh);
        if (geometry.LevelCount == 0u)
            continue;
        const uint64 nodes = 1u + mesh.ExtraPlacements.size();
        measured.Triangles += nodes * (mesh.LODIndices(geometry.LevelCount - 1u).size() / 3u);
    }
    measured.SizePx = Rendering::LodDensityDiameterPx(measured.Triangles, Rendering::kLodDensityBudgetHigh);
    const uint32 atLeast = static_cast<uint32>(std::clamp(std::ceil(measured.SizePx), 1.0f,
                                                          static_cast<float>(kFarFormLargestFrameSize)));
    measured.FrameSize = std::clamp(std::bit_ceil(atLeast), kFarFormSmallestSwitchFrameSize, kFarFormLargestFrameSize);
    return measured;
}

Vector<FarFormPartReach> MeasureFarFormPartReach(const ModelAsset& model, const FarCombination& combination)
{
    Vector<FarFormPartReach> parts;
    const Vector<Mesh>& meshes = model.GetMeshes();
    for (uint32 submesh = 0; submesh < meshes.size() && submesh < combination.Materials.size(); ++submesh)
    {
        if (combination.Materials[submesh].IsNull() || meshes[submesh].Vertices.empty())
            continue;
        FarFormPartReach part;
        part.Submesh = submesh;
        std::array<float, kFarFormReachPointCount> farthest;
        farthest.fill(-std::numeric_limits<float>::infinity());
        for (const Vertex& vertex : meshes[submesh].Vertices)
        {
            const Mathematics::Vector3 position(vertex.Position[0], vertex.Position[1], vertex.Position[2]);
            for (uint32 direction = 0; direction < kFarFormReachPointCount; ++direction)
            {
                const float along = Mathematics::Vector3::Dot(position, kFarFormReachAxes[direction]);
                if (along > farthest[direction])
                {
                    farthest[direction] = along;
                    part.Points[direction] = position;
                }
            }
        }
        parts.push_back(part);
    }
    return parts;
}

bool IsValidFarFormLayout(const FarFormLayout& layout)
{
    const bool finiteSphere = std::isfinite(layout.SphereCenter.x) && std::isfinite(layout.SphereCenter.y) &&
                              std::isfinite(layout.SphereCenter.z) && std::isfinite(layout.SphereRadius);
    return layout.FrameCount >= 2u && layout.FrameCount <= kFarFormFrameCount &&
           layout.FrameSize >= kFarFormSmallestFrameSize && layout.FrameSize <= kFarFormLargestFrameSize &&
           std::has_single_bit(layout.FrameSize) && layout.MipCount == FarFormMipCount(layout.FrameSize) &&
           finiteSphere && layout.SphereRadius > 0.0f;
}

uint64 ComputeFarIdentityHash(const GUID& model, const FarCombination& combination)
{
    uint64 hash = Hashing::Fnv1a64(model.GetData().data(), GUID::kSize);
    hash = Hashing::Fnv1a64Value(hash, static_cast<uint32>(combination.Materials.size()));
    for (const GUID& material : combination.Materials)
        hash = Hashing::Fnv1a64(material.GetData().data(), GUID::kSize, hash);
    return hash;
}

uint64 ComputeFarSourceHash(uint64 modelSourceHash, std::span<const FarSourceInput> inputs)
{
    Vector<FarSourceInput> sorted(inputs.begin(), inputs.end());
    std::sort(sorted.begin(), sorted.end(),
              [](const FarSourceInput& a, const FarSourceInput& b) { return a.Asset < b.Asset; });
    uint64 hash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, modelSourceHash);
    for (const FarSourceInput& input : sorted)
    {
        hash = Hashing::Fnv1a64(input.Asset.GetData().data(), GUID::kSize, hash);
        hash = Hashing::Fnv1a64Value(hash, input.ContentHash);
        hash = Hashing::Fnv1a64Value(hash, input.SettingsHash);
    }
    return hash;
}

uint64 ComputeFarShaderHash(std::span<const std::string> programKeys, const std::string& impostorProgramKey)
{
    uint64 hash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, static_cast<uint32>(programKeys.size()));
    for (const std::string& key : programKeys)
    {
        hash = Hashing::Fnv1a64Value(hash, static_cast<uint32>(key.size()));
        hash = Hashing::Fnv1a64(key.data(), key.size(), hash);
    }
    hash = Hashing::Fnv1a64Value(hash, static_cast<uint32>(impostorProgramKey.size()));
    return Hashing::Fnv1a64(impostorProgramKey.data(), impostorProgramKey.size(), hash);
}

uint64 ComputeFarConfigHash(const FarFormLayout& layout, uint64 parseOptionsHash, uint64 levelChainHash,
                            const FarMatchLadderSpec& ladder, const FarLevelReference& levels)
{
    uint64 hash = Hashing::kFnv1a64OffsetBasis;
    hash = Hashing::Fnv1a64Value(hash, layout.FrameCount);
    hash = Hashing::Fnv1a64Value(hash, layout.FrameSize);
    hash = Hashing::Fnv1a64Value(hash, kFarAtlasFullSphere);
    hash = Hashing::Fnv1a64Value(hash, kFarBakeVersion);
    hash = Hashing::Fnv1a64Value(hash, ladder.DensityBudget);
    hash = Hashing::Fnv1a64Value(hash, ladder.TopStep);
    hash = Hashing::Fnv1a64Value(hash, ladder.StepsPerOctave);
    hash = Hashing::Fnv1a64Value(hash, ladder.FloorPx);
    hash = Hashing::Fnv1a64Value(hash, ladder.DirectionSetVersion);
    hash = Hashing::Fnv1a64Value(hash, static_cast<uint32>(levels.Mode));
    hash = Hashing::Fnv1a64Value(hash, levels.SseToCoverage);
    hash = Hashing::Fnv1a64Value(hash, levels.SseToCoverageTight);
    hash = Hashing::Fnv1a64Value(hash, levels.DensityBudget);
    hash = Hashing::Fnv1a64Value(hash, levelChainHash);
    if (parseOptionsHash != 0)
        hash = Hashing::Fnv1a64Value(hash, parseOptionsHash);
    return hash;
}

uint64 ComputeFarLevelChainHash(const ModelAsset& model, const FarCombination& combination)
{
    uint64 hash = Hashing::kFnv1a64OffsetBasis;
    const Vector<Mesh>& meshes = model.GetMeshes();
    for (uint32 submesh = 0; submesh < meshes.size() && submesh < combination.Materials.size(); ++submesh)
        if (!combination.Materials[submesh].IsNull())
            hash = Hashing::Fnv1a64Value(hash, ComputeMeshContentHash(meshes[submesh]));
    return hash;
}

Vector<GUID> CollectFarDependencyClosure(std::span<const GUID> roots,
                                         const std::function<Vector<GUID>(const GUID&)>& dependencies)
{
    Vector<GUID> visited(roots.begin(), roots.end());
    Vector<GUID> pending(roots.begin(), roots.end());
    Vector<GUID> closure;
    while (!pending.empty())
    {
        const GUID current = pending.back();
        pending.pop_back();
        for (const GUID& next : dependencies(current))
        {
            if (next.IsNull() || std::find(visited.begin(), visited.end(), next) != visited.end())
                continue;
            visited.push_back(next);
            closure.push_back(next);
            pending.push_back(next);
        }
    }
    std::sort(closure.begin(), closure.end());
    return closure;
}

Vector<GUID> CollectFarSourceAssets(const GUID& model, const FarCombination& combination,
                                    const std::function<bool(const GUID&)>& isRegistered,
                                    const std::function<Vector<GUID>(const GUID&)>& dependencies)
{
    Vector<GUID> materials;
    for (const GUID& material : combination.Materials)
    {
        if (!material.IsNull() && material != model && isRegistered(material) &&
            std::find(materials.begin(), materials.end(), material) == materials.end())
            materials.push_back(material);
    }
    // The model is a root of the closure and not an input: the Source row folds the model's bytes apart.
    Vector<GUID> roots = materials;
    if (isRegistered(model))
        roots.push_back(model);
    const Vector<GUID> closure = CollectFarDependencyClosure(roots, dependencies);
    Vector<GUID> assets = materials;
    assets.insert(assets.end(), closure.begin(), closure.end());
    return assets;
}

bool CollectFarSourceInputs(AssetRegistry& registry, const GUID& model, const FarCombination& combination,
                            Vector<FarSourceInput>& inputs, std::string& error)
{
    inputs.clear();
    const Vector<GUID> assets = CollectFarSourceAssets(
        model, combination, [&registry](const GUID& asset) { return registry.IsAssetRegistered(asset); },
        [&registry](const GUID& asset) { return registry.RefreshDependencies(asset); });
    for (const GUID& asset : assets)
    {
        AssetMetadata metadata;
        if (!registry.TryGetAssetMetadata(asset, metadata))
            continue;
        const std::optional<uint64_t> contentHash = registry.TryGetWholeFileHash(metadata.Path);
        if (!contentHash)
        {
            error = std::format("cannot read '{}', which the impostor depends on", metadata.Path.generic_string());
            return false;
        }
        const uint64 settingsHash =
            metadata.Type == AssetType::Texture ? TextureSettingsHash(registry, metadata.Path) : 0u;
        inputs.push_back({asset, *contentHash, settingsHash});
    }
    return true;
}

namespace
{

// True when `parts` name submeshes that `combination` draws, each once and in increasing order, with finite points.
bool AreValidFarFormParts(const Vector<FarFormPartReach>& parts, const FarCombination& combination)
{
    for (std::size_t index = 0; index < parts.size(); ++index)
    {
        const FarFormPartReach& part = parts[index];
        if (part.Submesh >= combination.Materials.size() || combination.Materials[part.Submesh].IsNull() ||
            (index > 0 && part.Submesh <= parts[index - 1].Submesh))
            return false;
        for (const Mathematics::Vector3& point : part.Points)
            if (!std::isfinite(point.x) || !std::isfinite(point.y) || !std::isfinite(point.z))
                return false;
    }
    return true;
}

void WriteParts(std::ostream& os, const Vector<FarFormPartReach>& parts)
{
    WriteScalar(os, static_cast<uint32>(parts.size()));
    for (const FarFormPartReach& part : parts)
    {
        WriteScalar(os, part.Submesh);
        for (const Mathematics::Vector3& point : part.Points)
        {
            WriteScalar(os, point.x);
            WriteScalar(os, point.y);
            WriteScalar(os, point.z);
        }
    }
}

bool ReadParts(const uint8* data, std::size_t size, std::size_t& cursor, const FarCombination& combination,
               Vector<FarFormPartReach>& parts)
{
    uint32 count = 0;
    if (!ReadScalar(data, size, cursor, count) || count > combination.Materials.size() ||
        count > (size - cursor) / kFarFormPartBytes)
        return false;
    parts.resize(count);
    for (FarFormPartReach& part : parts)
    {
        ReadScalar(data, size, cursor, part.Submesh);
        for (Mathematics::Vector3& point : part.Points)
        {
            ReadScalar(data, size, cursor, point.x);
            ReadScalar(data, size, cursor, point.y);
            ReadScalar(data, size, cursor, point.z);
        }
    }
    return AreValidFarFormParts(parts, combination);
}

} // namespace

bool WriteFarFormFile(const std::filesystem::path& path, const FarFormFile& file)
{
    if (!IsValidFarFormLayout(file.Layout) || !AreValidFarFormParts(file.Layout.Parts, file.Combination) ||
        !IsValidMatchRecord(file.Match) ||
        file.Maps.Map0.size() != file.Layout.MipCount || file.Maps.Map1.size() != file.Layout.MipCount ||
        file.Maps.Map2.size() != file.Layout.MipCount ||
        (!file.Maps.Map3.empty() && file.Maps.Map3.size() != file.Layout.MipCount))
        return false;
    for (uint32 level = 0; level < file.Layout.MipCount; ++level)
    {
        const uint64 bytes = FarFormAtlasLevelBytes(file.Layout, level);
        if (file.Maps.Map0[level].size() != bytes || file.Maps.Map1[level].size() != bytes ||
            file.Maps.Map2[level].size() != bytes ||
            (!file.Maps.Map3.empty() &&
             file.Maps.Map3[level].size() != FarFormTransmissionLevelBytes(file.Layout, level)))
            return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const std::filesystem::path temp = FileSystem::MakeTemporarySiblingPath(path);
    {
        std::ofstream os(temp, std::ios::binary | std::ios::trunc);
        if (!os)
            return false;
        WriteScalar(os, kFarFormMagic);
        WriteScalar(os, kFarFormFormatVersion);
        WriteGuid(os, file.Model);
        WriteScalar(os, static_cast<uint32>(file.Combination.Materials.size()));
        for (const GUID& material : file.Combination.Materials)
            WriteGuid(os, material);
        WriteScalar(os, file.Key.Identity);
        WriteScalar(os, file.Key.Source);
        WriteScalar(os, file.Key.Shader);
        WriteScalar(os, file.Key.Config);
        WriteScalar(os, file.Layout.FrameCount);
        WriteScalar(os, file.Layout.FrameSize);
        WriteScalar(os, file.Layout.MipCount);
        WriteScalar(os, file.Layout.SphereCenter.x);
        WriteScalar(os, file.Layout.SphereCenter.y);
        WriteScalar(os, file.Layout.SphereCenter.z);
        WriteScalar(os, file.Layout.SphereRadius);
        WriteMatchRecord(os, file.Match);
        WriteMaps(os, file.Maps.Map0);
        WriteMaps(os, file.Maps.Map1);
        WriteMaps(os, file.Maps.Map2);
        // Map 3's level count: the layout's, or 0 for a form whose materials let no light through.
        WriteScalar(os, static_cast<uint32>(file.Maps.Map3.size()));
        WriteMaps(os, file.Maps.Map3);
        WriteParts(os, file.Layout.Parts);
        os.flush();
        if (!os.good())
        {
            os.close();
            std::filesystem::remove(temp, ec);
            return false;
        }
    }
    return FileSystem::PublishFile(temp, path);
}

namespace
{

// The header: magic, version, model, combination, key and layout. Hit leaves `cursor` at the first map.
FarFormStatus ParseFarFormHeader(const uint8* data, std::size_t size, std::size_t& cursor, const GUID& model,
                                 const FarCombination& combination, const FarFormKey* expectKey, FarFormFile& file)
{
    uint32 magic = 0;
    uint32 version = 0;
    if (!ReadScalar(data, size, cursor, magic) || magic != kFarFormMagic ||
        !ReadScalar(data, size, cursor, version) || version != kFarFormFormatVersion)
        return FarFormStatus::FormatMismatch;

    uint32 materialCount = 0;
    if (!ReadGuid(data, size, cursor, file.Model) || !ReadScalar(data, size, cursor, materialCount) ||
        materialCount > (size - cursor) / GUID::kSize)
        return FarFormStatus::Corrupt;
    file.Combination.Materials.resize(materialCount);
    for (GUID& material : file.Combination.Materials)
        ReadGuid(data, size, cursor, material);
    if (file.Model != model || file.Combination != combination)
        return FarFormStatus::CombinationMismatch;

    if (!ReadScalar(data, size, cursor, file.Key.Identity) || !ReadScalar(data, size, cursor, file.Key.Source) ||
        !ReadScalar(data, size, cursor, file.Key.Shader) ||
        !ReadScalar(data, size, cursor, file.Key.Config))
        return FarFormStatus::Corrupt;
    if (expectKey && !(file.Key == *expectKey))
        return FarFormStatus::KeyMismatch;

    if (!ReadScalar(data, size, cursor, file.Layout.FrameCount) ||
        !ReadScalar(data, size, cursor, file.Layout.FrameSize) || !ReadScalar(data, size, cursor, file.Layout.MipCount) ||
        !ReadScalar(data, size, cursor, file.Layout.SphereCenter.x) ||
        !ReadScalar(data, size, cursor, file.Layout.SphereCenter.y) ||
        !ReadScalar(data, size, cursor, file.Layout.SphereCenter.z) ||
        !ReadScalar(data, size, cursor, file.Layout.SphereRadius) || !IsValidFarFormLayout(file.Layout) ||
        !ReadMatchRecord(data, size, cursor, file.Match))
        return FarFormStatus::Corrupt;
    return FarFormStatus::Hit;
}

// The most bytes of a header: the fixed fields, the combination's materials, the key and the layout, then the
// match record with its largest ladder.
constexpr std::size_t kFarFormHeadBytes = 2 * sizeof(uint32) + GUID::kSize + sizeof(uint32);
constexpr std::size_t kFarFormTailBytes = 4 * sizeof(uint64) + 3 * sizeof(uint32) + 4 * sizeof(float);
constexpr std::size_t kFarMatchRecordBytes =
    3 * sizeof(float) + 3 * sizeof(uint32) + kFarMatchMaxSizes * (4 * sizeof(float) + 4 * sizeof(uint32));

} // namespace

FarFormStatus ReadFarFormHeader(const std::filesystem::path& path, const GUID& model, const FarCombination& combination,
                                const FarFormKey* expectKey, FarMatchRecord& match)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return FarFormStatus::Missing;
    const std::size_t headerBytes = kFarFormHeadBytes + combination.Materials.size() * GUID::kSize +
                                    kFarFormTailBytes + kFarMatchRecordBytes;
    Vector<uint8> header(headerBytes);
    in.read(reinterpret_cast<char*>(header.data()), static_cast<std::streamsize>(headerBytes));
    std::size_t cursor = 0;
    FarFormFile file;
    const FarFormStatus status = ParseFarFormHeader(header.data(), static_cast<std::size_t>(in.gcount()), cursor,
                                                    model, combination, expectKey, file);
    if (status == FarFormStatus::Hit)
        match = std::move(file.Match);
    return status;
}

FarFormFileCheck CheckFarFormFile(const std::filesystem::path& path, const GUID& model, const FarCombination& combination,
                                  const FarFormKey* expectKey)
{
    FarFormFileCheck check;
    std::ifstream in(path, std::ios::binary);
    std::error_code sizeError;
    const std::uintmax_t fileBytes = std::filesystem::file_size(path, sizeError);
    if (!in || sizeError)
        return check;
    const std::size_t headerBytes = kFarFormHeadBytes + combination.Materials.size() * GUID::kSize +
                                    kFarFormTailBytes + kFarMatchRecordBytes;
    Vector<uint8> header(headerBytes);
    in.read(reinterpret_cast<char*>(header.data()), static_cast<std::streamsize>(headerBytes));
    std::size_t cursor = 0;
    FarFormFile file;
    check.Status = ParseFarFormHeader(header.data(), static_cast<std::size_t>(in.gcount()), cursor, model, combination,
                                      expectKey, file);
    if (check.Status != FarFormStatus::Hit)
        return check;
    // Each map level is its byte count, then its bytes (WriteMaps).
    uint64 wholeBytes = cursor;
    for (uint32 level = 0; level < file.Layout.MipCount; ++level)
        wholeBytes += kWideBlockMapCount * (sizeof(uint64) + FarFormAtlasLevelBytes(file.Layout, level));
    // Map 3 follows its level count, the layout's or 0.
    uint32 transmissionLevels = 0;
    in.clear();
    in.seekg(static_cast<std::streamoff>(wholeBytes));
    in.read(reinterpret_cast<char*>(&transmissionLevels), sizeof(transmissionLevels));
    wholeBytes += sizeof(uint32);
    if (transmissionLevels == file.Layout.MipCount)
        for (uint32 level = 0; level < file.Layout.MipCount; ++level)
            wholeBytes += sizeof(uint64) + FarFormTransmissionLevelBytes(file.Layout, level);
    // The parts follow the maps: their count, then a fixed size each (WriteParts).
    uint32 partCount = 0;
    in.seekg(static_cast<std::streamoff>(wholeBytes));
    in.read(reinterpret_cast<char*>(&partCount), sizeof(partCount));
    wholeBytes += sizeof(uint32) + static_cast<uint64>(partCount) * kFarFormPartBytes;
    if (!in || (transmissionLevels != 0u && transmissionLevels != file.Layout.MipCount) ||
        partCount > combination.Materials.size() || wholeBytes != fileBytes)
    {
        check.Status = FarFormStatus::Corrupt;
        return check;
    }
    check.Key = file.Key;
    check.Match = std::move(file.Match);
    return check;
}

FarFormStatus ReadFarFormFile(const std::filesystem::path& path, const GUID& model, const FarCombination& combination,
                              const FarFormKey* expectKey, FarFormFile& out)
{
    ByteBuffer buffer;
    if (!ReadFileBytesShared(path, buffer))
        return FarFormStatus::Missing;
    const uint8* data = reinterpret_cast<const uint8*>(buffer.Data());
    const std::size_t size = buffer.Size();
    std::size_t cursor = 0;
    FarFormFile file;
    const FarFormStatus header = ParseFarFormHeader(data, size, cursor, model, combination, expectKey, file);
    if (header != FarFormStatus::Hit)
        return header;
    uint32 transmissionLevels = 0;
    if (!ReadMaps(data, size, cursor, file.Layout, FarFormAtlasLevelBytes, file.Maps.Map0) ||
        !ReadMaps(data, size, cursor, file.Layout, FarFormAtlasLevelBytes, file.Maps.Map1) ||
        !ReadMaps(data, size, cursor, file.Layout, FarFormAtlasLevelBytes, file.Maps.Map2) ||
        !ReadScalar(data, size, cursor, transmissionLevels) ||
        (transmissionLevels != 0u && transmissionLevels != file.Layout.MipCount) ||
        (transmissionLevels != 0u &&
         !ReadMaps(data, size, cursor, file.Layout, FarFormTransmissionLevelBytes, file.Maps.Map3)) ||
        !ReadParts(data, size, cursor, file.Combination, file.Layout.Parts) || cursor != size)
        return FarFormStatus::Corrupt;

    out = std::move(file);
    return FarFormStatus::Hit;
}

std::optional<std::filesystem::path> EditorFarFormFile(AssetManager& assetManager, const GUID& model,
                                                       const FarFormKey& key)
{
    AssetRegistry& registry = assetManager.GetRegistry();
    if (!registry.GetDerivedArtifactPolicy(model).CooksOnMiss)
        return std::nullopt;
    const std::optional<std::filesystem::path> cacheRoot = registry.TryGetCacheRoot(model);
    if (!cacheRoot)
        return std::nullopt;
    return *cacheRoot / "Far" /
           (FarFormFilePrefix(model, key.Identity) + std::format("{:016x}-{:016x}{}", key.Source, key.Config,
                                                                 kFarFormFileExtension));
}

std::string FarFormFilePrefix(const GUID& model, uint64 identity)
{
    return std::format("{}-{:016x}-", model.ToString(), identity);
}

void RemoveSupersededFarFormFiles(const std::filesystem::path& kept, const GUID& model, uint64 identity,
                                  const std::atomic<uint64>& generation, uint64 keptGeneration)
{
    std::error_code existsError;
    if (!std::filesystem::is_regular_file(kept, existsError))
        return;
    const std::filesystem::path keptFiles[] = {kept};
    FileSystem::RemoveSupersededSiblings(keptFiles, FarFormFilePrefix(model, identity), kFarFormFileExtension,
                                         [&generation, keptGeneration]
                                         { return generation.load(std::memory_order_acquire) == keptGeneration; });
}

namespace
{

// The folder of a packaged game's far forms and its list, under the asset root.
constexpr std::string_view kFarFormPackageFolder = ".far";
// "GEFL": GameEngine far list, so a hex dump reads G-E-F-L.
constexpr uint32 kFarFormBuildListMagic = 0x4745464Cu;
constexpr uint32 kFarFormBuildListVersion = 2u;
// The fewest bytes of an entry: the model, the material count, the four key rows, the placements and the state.
constexpr std::size_t kSmallestBuildEntryBytes = GUID::kSize + sizeof(uint32) + 4 * sizeof(uint64) + sizeof(uint32) + 1;

bool ReadBuildEntry(const uint8* data, std::size_t size, std::size_t& cursor, FarFormBuildEntry& entry)
{
    uint32 materialCount = 0;
    if (!ReadGuid(data, size, cursor, entry.Model) || !ReadScalar(data, size, cursor, materialCount) ||
        materialCount > (size - cursor) / GUID::kSize)
        return false;
    entry.Combination.Materials.resize(materialCount);
    for (GUID& material : entry.Combination.Materials)
        ReadGuid(data, size, cursor, material);
    uint8 state = 0;
    if (!ReadScalar(data, size, cursor, entry.Key.Identity) || !ReadScalar(data, size, cursor, entry.Key.Source) ||
        !ReadScalar(data, size, cursor, entry.Key.Shader) || !ReadScalar(data, size, cursor, entry.Key.Config) ||
        !ReadScalar(data, size, cursor, entry.Placements) || !ReadScalar(data, size, cursor, state) ||
        state > static_cast<uint8>(FarFormBuildState::NotFar))
        return false;
    entry.State = static_cast<FarFormBuildState>(state);
    return true;
}

} // namespace

std::string DescribeFarForm(const AssetRegistry& registry, const GUID& model, const FarCombination& combination)
{
    const auto fileName = [&registry](const GUID& asset)
    {
        AssetMetadata metadata{};
        return registry.TryGetAssetMetadata(asset, metadata) && !metadata.Path.empty()
                   ? metadata.Path.filename().string()
                   : asset.ToString();
    };
    Vector<std::string> materials;
    for (const GUID& material : combination.Materials)
        if (!material.IsNull() && std::find(materials.begin(), materials.end(), fileName(material)) == materials.end())
            materials.push_back(fileName(material));
    if (materials.empty())
        return fileName(model);
    return std::format("{} with {}", fileName(model), Join(materials, ", ", " and "));
}

std::string_view FarFormStatusWords(FarFormStatus status)
{
    switch (status)
    {
    case FarFormStatus::Hit: return "it reads";
    case FarFormStatus::Missing: return "it is missing";
    case FarFormStatus::FormatMismatch: return "it is of another format";
    case FarFormStatus::KeyMismatch: return "its key differs";
    case FarFormStatus::CombinationMismatch: return "it holds another model or other materials";
    case FarFormStatus::Corrupt: return "it is damaged";
    }
    return "it does not read";
}

std::filesystem::path PackagedFarFormFile(const std::filesystem::path& assetRoot, const GUID& model, uint64 identity)
{
    return assetRoot / kFarFormPackageFolder /
           std::format("{}-{:016x}{}", model.ToString(), identity, kFarFormFileExtension);
}

std::filesystem::path FarFormBuildListFile(const std::filesystem::path& assetRoot)
{
    return assetRoot / kFarFormPackageFolder / "built.gefarlist";
}

bool WriteFarFormBuildList(const std::filesystem::path& path, std::span<const FarFormBuildEntry> entries)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const std::filesystem::path temp = FileSystem::MakeTemporarySiblingPath(path);
    {
        std::ofstream os(temp, std::ios::binary | std::ios::trunc);
        if (!os)
            return false;
        WriteScalar(os, kFarFormBuildListMagic);
        WriteScalar(os, kFarFormBuildListVersion);
        WriteScalar(os, static_cast<uint32>(entries.size()));
        for (const FarFormBuildEntry& entry : entries)
        {
            WriteGuid(os, entry.Model);
            WriteScalar(os, static_cast<uint32>(entry.Combination.Materials.size()));
            for (const GUID& material : entry.Combination.Materials)
                WriteGuid(os, material);
            WriteScalar(os, entry.Key.Identity);
            WriteScalar(os, entry.Key.Source);
            WriteScalar(os, entry.Key.Shader);
            WriteScalar(os, entry.Key.Config);
            WriteScalar(os, entry.Placements);
            WriteScalar(os, static_cast<uint8>(entry.State));
        }
        os.flush();
        if (!os.good())
        {
            os.close();
            std::filesystem::remove(temp, ec);
            return false;
        }
    }
    return FileSystem::PublishFile(temp, path);
}

FarFormBuildListStatus ReadFarFormBuildList(const std::filesystem::path& path, Vector<FarFormBuildEntry>& entries)
{
    std::error_code existsError;
    if (!std::filesystem::exists(path, existsError))
        return FarFormBuildListStatus::Missing;
    ByteBuffer buffer;
    if (!ReadFileBytesShared(path, buffer))
        return FarFormBuildListStatus::Damaged;
    const uint8* data = reinterpret_cast<const uint8*>(buffer.Data());
    const std::size_t size = buffer.Size();
    std::size_t cursor = 0;
    uint32 magic = 0;
    uint32 version = 0;
    uint32 count = 0;
    if (!ReadScalar(data, size, cursor, magic) || magic != kFarFormBuildListMagic ||
        !ReadScalar(data, size, cursor, version) || version != kFarFormBuildListVersion ||
        !ReadScalar(data, size, cursor, count) || count > (size - cursor) / kSmallestBuildEntryBytes)
        return FarFormBuildListStatus::Damaged;
    Vector<FarFormBuildEntry> read(count);
    for (FarFormBuildEntry& entry : read)
        if (!ReadBuildEntry(data, size, cursor, entry))
            return FarFormBuildListStatus::Damaged;
    if (cursor != size)
        return FarFormBuildListStatus::Damaged;
    entries = std::move(read);
    return FarFormBuildListStatus::Read;
}

} // namespace GameEngine
