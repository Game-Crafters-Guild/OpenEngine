// The ForestBench content: the same bytes on every platform, the tree's triangle counts, the leaf
// textures' alpha coverage, a forest scene that loads every tree at its place, the swaying forest, the
// prop and building scenes, and the camera poses.

#include "BenchMesh.h"
#include "ForestBenchContent.h"
#include "ForestLayout.h"
#include "PropContent.h"
#include "PropLayout.h"
#include "PropModels.h"
#include "TreeLevel.h"
#include "TreeTextures.h"

#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FbxLoaderOptions.h"
#include "Assets/ModelAsset.h"
#include "Assets/TextureAsset.h"
#include "Assets/TextureCook.h"
#include "Image/Decode.h"
#include "Components/Hierarchy.h"
#include "Components/Rendering/FarRepresentation.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Vector3.h"
#include "ModelAssetFbxTestAccess.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/SceneIO.h"
#include "Scripting/ScriptsConfig.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"
#include "TextureAlphaCoverageOracle.h"
#include "Types/Fnv1a.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

namespace GameEngine::ForestBench
{
namespace
{

// FNV-1a 64 of every file of the default content. The generator draws from the engine's own
// UnitDraw, Sin and Cos, so another platform that gives another hash has another generator output.
const std::vector<std::pair<std::string, std::uint64_t>> kPinnedHashes = {
    {"AssetDatabase.assetdb", 0x98b7300001993212ull},
    {"Assets/Trees/tree_v0.glb", 0x3f4ab028d500eaa3ull},
    {"Assets/Trees/tree_v1.glb", 0x9ea5498b15cd68c9ull},
    {"Assets/Trees/tree_v2.glb", 0xce89247d996173dbull},
    {"Assets/Trees/tree_v3.glb", 0x316fbad29153abf5ull},
    {"Assets/Trees/tree_v4.glb", 0x8838705649974606ull},
    {"Assets/Trees/tree_v5.glb", 0xd4fef7e0cdcac4b4ull},
    {"Assets/Trees/tree_authored.glb", 0xe5bf9ee945067f65ull},
    {"Assets/Trees/bark.png", 0x3d43c7d5233aa744ull},
    {"Assets/Trees/leaf_dense.png", 0x0224aa89d2dd8fa1ull},
    {"Assets/Trees/leaf_sparse.png", 0x0da5303b6883c021ull},
    {"Assets/Materials/Bark.material", 0x252247143ce4d1aaull},
    {"Assets/Materials/Leaves.material", 0xf51dbc90077d362dull},
    {"Assets/Materials/LeavesSparse.material", 0x2bb58436ad7c055bull},
    {"Assets/Prefabs/tree_v0.prefab", 0xf957ef4718a9dfceull},
    {"Assets/Prefabs/tree_v1.prefab", 0x63d71fc9c1bdf6b9ull},
    {"Assets/Prefabs/tree_v2.prefab", 0x24578e624ef2666dull},
    {"Assets/Prefabs/tree_v3.prefab", 0xd4130892f427bb9eull},
    {"Assets/Prefabs/tree_v4.prefab", 0xd0a0ab93697fd282ull},
    {"Assets/Prefabs/tree_v5.prefab", 0x3939189e020ae071ull},
    {"Assets/Prefabs/tree_authored.prefab", 0x283da829e63a51d2ull},
    {"Assets/Prefabs/tree_v0_sparse.prefab", 0xa82e904694428d59ull},
    {"Assets/Scenes/forest_one_1000.scene", 0x174655ed6581e331ull},
    {"Assets/Scenes/forest_mixed_1000.scene", 0xf602440c33cbe2d3ull},
    {"Assets/Scenes/forest_sparse_1000.scene", 0xab611d608bb2b332ull},
    {"Assets/Scenes/forest_one_10000.scene", 0x5f8173b472041f90ull},
    {"Assets/Scenes/forest_mixed_10000.scene", 0x39b6267ea0dcbff5ull},
    {"Assets/Scenes/forest_sparse_10000.scene", 0x5844eac322a684f7ull},
    {"Assets/Scenes/forest_one_100000.scene", 0xfb8d4ef8d54a99fdull},
    {"Assets/Scenes/forest_mixed_100000.scene", 0x41cb09d8a625a9f7ull},
    {"Assets/Props/pole.glb", 0x03fe57e200f9f03dull},
    {"Assets/Props/crate.glb", 0xee9583aecdb961eeull},
    {"Assets/Props/lamp.glb", 0xd2f5e4f63867d72cull},
    {"Assets/Props/building.glb", 0xa157cd7e98a661f7ull},
    {"Assets/Materials/Prop.material", 0x4c8f8f1117ef7be1ull},
    {"Assets/Materials/Lamp.material", 0xb4dbe325c4156fd7ull},
    {"Assets/Materials/Building.material", 0x3c04717cf84fed1aull},
    {"Assets/Scenes/props_size_cull.scene", 0x782fbd3ebd672a34ull},
    {"Assets/Scenes/building_cascades.scene", 0x6b06f3a4abf9b710ull},
    {"Assets/Materials/LeavesSwaying.glsl", 0x619f91f37f1fd98cull},
    {"Assets/Materials/LeavesSwaying.material", 0x1ba0072127eb236cull},
    {"Assets/Prefabs/tree_v0_swaying.prefab", 0x18bc37950f7e01c2ull},
    {"Assets/Scenes/forest_swaying_10000.scene", 0xcde00702a0a32760ull},
};

// The pairs (path, FNV-1a 64) of `files`, and the same as source lines for a failure message.
std::vector<std::pair<std::string, std::uint64_t>> FileHashes(const std::vector<GeneratedFile>& files, std::string& outLines)
{
    std::vector<std::pair<std::string, std::uint64_t>> hashes;
    for (const GeneratedFile& file : files)
        hashes.emplace_back(file.Path, Hashing::Fnv1a64(file.Bytes.data(), file.Bytes.size()));
    for (const auto& [path, hash] : hashes)
        outLines += std::format("    {{\"{}\", 0x{:016x}ull}},\n", path, hash);
    return hashes;
}

TEST(ForestBenchContent, EveryGeneratedFileKeepsItsPinnedHash)
{
    std::string actual;
    const auto hashes = FileHashes(GenerateForestBench(SceneSet::Default), actual);
    EXPECT_EQ(hashes, kPinnedHashes) << "generated hashes:\n" << actual;
}

// The 400,000 tree scene of StageForestBench400k, which the default set does not write.
TEST(ForestBenchContent, TheLargestSceneKeepsItsPinnedHash)
{
    constexpr std::string_view kLargestScene = "Assets/Scenes/forest_one_400000.scene";
    constexpr std::uint64_t kLargestSceneHash = 0xf3801b13e0bb40aeull;
    std::vector<GeneratedFile> files = GenerateForestBench(SceneSet::Largest);
    std::erase_if(files, [kLargestScene](const GeneratedFile& file) { return file.Path != kLargestScene; });
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(Hashing::Fnv1a64(files[0].Bytes.data(), files[0].Bytes.size()), kLargestSceneHash)
        << std::format("generated 0x{:016x}", Hashing::Fnv1a64(files[0].Bytes.data(), files[0].Bytes.size()));
}

// The text of the generated file at `path`, or an empty string when `files` has no such file.
std::string GeneratedText(const std::vector<GeneratedFile>& files, std::string_view path)
{
    const auto file = std::find_if(files.begin(), files.end(), [path](const GeneratedFile& entry) { return entry.Path == path; });
    return file == files.end() ? std::string() : std::string(file->Bytes.begin(), file->Bytes.end());
}

// The swaying scene holds the trees of forest_one_10000 at the same places. It differs only in its name, in the
// prefab of its trees, and in one global Wind Volume at 8 m/s before the first tree.
TEST(ForestBenchContent, TheSwayingSceneHoldsTheTenThousandTreesUnderOneGlobalWind)
{
    const std::vector<GeneratedFile> files = GenerateForestBench(SceneSet::Default);
    const std::string swaying = GeneratedText(files, "Assets/Scenes/forest_swaying_10000.scene");
    ASSERT_FALSE(swaying.empty()) << "no forest_swaying_10000.scene";
    // Each replaced text occurs once in forest_one_10000.
    std::string expected = GeneratedText(files, "Assets/Scenes/forest_one_10000.scene");
    expected = ReplaceAll(std::move(expected), "name=\"forest_one_10000\"", "name=\"forest_swaying_10000\"");
    expected = ReplaceAll(std::move(expected), "\"Prefabs/tree_v0.prefab\"", "\"Prefabs/tree_v0_swaying.prefab\"");
    expected = ReplaceAll(std::move(expected), "\n[prefab id=\"t0\"",
                          "\n[entity id=\"wind\"]\nName.value = \"Wind\"\nTransform.position = (0, 0, 0)\n"
                          "WindVolume.isGlobal = true\nWindVolume.speed = 8\n\n[prefab id=\"t0\"");
    EXPECT_TRUE(swaying == expected) << "the swaying scene differs from forest_one_10000 in more than its name, its "
                                        "prefab and its wind";
}

// The seeds of the seven tree models.
constexpr std::array<std::uint64_t, 7> kTreeSeeds = {1000, 1001, 1002, 1003, 1004, 1005, 2000};

TEST(ForestBenchContent, EveryTreeHasTheMeasuredTriangleCountAndFewerAtEachCoarserLevel)
{
    constexpr std::uint32_t kBarkTriangles = 3144;
    constexpr std::uint32_t kLeafTriangles = 15600;
    for (const std::uint64_t seed : kTreeSeeds)
    {
        const TreeLevel full = BuildTreeLevel(seed, 0);
        EXPECT_EQ(full.Bark.TriangleCount(), kBarkTriangles) << "seed " << seed;
        EXPECT_EQ(full.Leaves.TriangleCount(), kLeafTriangles) << "seed " << seed;
        std::uint32_t previous = full.Bark.TriangleCount() + full.Leaves.TriangleCount();
        for (std::uint32_t level = 1; level < kTreeLevelCount; ++level)
        {
            const TreeLevel coarse = BuildTreeLevel(seed, level);
            const std::uint32_t triangles = coarse.Bark.TriangleCount() + coarse.Leaves.TriangleCount();
            EXPECT_LT(triangles, previous) << "seed " << seed << " level " << level;
            previous = triangles;
        }
    }
}

// The normal of triangle `triangle` from its index order: glTF makes the counter-clockwise side the
// front, so (p1 - p0) x (p2 - p0) in its right-handed axes points out of the front.
Mathematics::Vector3 IndexOrderNormal(const BenchMesh& mesh, std::size_t triangle)
{
    const std::vector<Mathematics::Vector3>& positions = mesh.Positions();
    const std::uint32_t* indices = mesh.Indices().data() + triangle * 3;
    return Mathematics::Vector3::Cross(positions[indices[1]] - positions[indices[0]],
                                       positions[indices[2]] - positions[indices[0]]);
}

// A tube facet's normal is at most half a side step (60 degrees at 3 sides) from its vertex normals, and
// the sum of a triangle's three normals is nearer still; the taper tilts it by less than 15 degrees.
// A reversed triangle gives a cosine near -1.
constexpr float kMinimumFacingCosine = 0.5f;

// The triangles of `mesh` whose index-order normal is more than 60 degrees from the sum of their three
// stored normals. A zero-area triangle counts too.
std::uint32_t TrianglesNotFacingTheirNormals(const BenchMesh& mesh)
{
    const std::vector<Mathematics::Vector3>& normals = mesh.Normals();
    const std::vector<std::uint32_t>& indices = mesh.Indices();
    std::uint32_t misfacing = 0;
    for (std::size_t triangle = 0; triangle < mesh.TriangleCount(); ++triangle)
    {
        const Mathematics::Vector3 face = IndexOrderNormal(mesh, triangle);
        const Mathematics::Vector3 stored =
            normals[indices[triangle * 3]] + normals[indices[triangle * 3 + 1]] + normals[indices[triangle * 3 + 2]];
        const float cosine = Mathematics::Vector3::Dot(face, stored) / (face.Length() * stored.Length());
        if (!(cosine >= kMinimumFacingCosine))
            ++misfacing;
    }
    return misfacing;
}

// The bark is single-sided, so a triangle whose front is not its normals' side draws the inside of the tube.
TEST(ForestBenchContent, EveryTriangleOfEveryTreeAndLevelFacesItsStoredNormals)
{
    for (const std::uint64_t seed : kTreeSeeds)
    {
        for (std::uint32_t level = 0; level < kTreeLevelCount; ++level)
        {
            const TreeLevel tree = BuildTreeLevel(seed, level);
            EXPECT_EQ(TrianglesNotFacingTheirNormals(tree.Bark), 0u)
                << "bark of " << tree.Bark.TriangleCount() << " triangles, seed " << seed << " level " << level;
            EXPECT_EQ(TrianglesNotFacingTheirNormals(tree.Leaves), 0u)
                << "leaves of " << tree.Leaves.TriangleCount() << " triangles, seed " << seed << " level " << level;
        }
    }
}

// The facing of an open tube in closed form: each triangle's index-order normal points away from the axis,
// for axes that take either reference axis of the tube's basis.
TEST(ForestBenchContent, EveryTubeTriangleFacesAwayFromItsAxis)
{
    const Mathematics::Vector3 start(1.0f, 2.0f, 3.0f);
    const std::array<Mathematics::Vector3, 4> directions = {
        Mathematics::Vector3(0.0f, 1.0f, 0.0f), Mathematics::Vector3(0.0f, -1.0f, 0.0f),
        Mathematics::Vector3(1.0f, 0.0f, 0.0f), Mathematics::Vector3(0.3f, 0.5f, -0.8f).Normalize()};
    for (std::size_t axis = 0; axis < directions.size(); ++axis)
    {
        const Mathematics::Vector3& direction = directions[axis];
        BenchMesh tube;
        tube.AddTube(start, start + direction * 2.0f, 0.4f, 0.1f, 5, 3);
        const std::vector<Mathematics::Vector3>& positions = tube.Positions();
        const std::vector<std::uint32_t>& indices = tube.Indices();
        std::uint32_t inward = 0;
        for (std::size_t triangle = 0; triangle < tube.TriangleCount(); ++triangle)
        {
            const Mathematics::Vector3 centroid =
                (positions[indices[triangle * 3]] + positions[indices[triangle * 3 + 1]] + positions[indices[triangle * 3 + 2]]) *
                (1.0f / 3.0f);
            const Mathematics::Vector3 alongAxis = direction * Mathematics::Vector3::Dot(centroid - start, direction);
            const Mathematics::Vector3 fromAxis = centroid - (start + alongAxis);
            if (Mathematics::Vector3::Dot(IndexOrderNormal(tube, triangle), fromAxis) <= 0.0f)
                ++inward;
        }
        EXPECT_EQ(tube.TriangleCount(), 5u * 3u * 2u) << "axis " << axis;
        EXPECT_EQ(inward, 0u) << "axis " << axis;
    }
}

// The props and every building level are single-sided and opaque: a reversed triangle draws a hole.
TEST(ForestBenchContent, EveryTriangleOfEveryPropAndBuildingLevelFacesItsStoredNormals)
{
    EXPECT_EQ(TrianglesNotFacingTheirNormals(MakeCrateMesh()), 0u);
    EXPECT_EQ(TrianglesNotFacingTheirNormals(MakePoleMesh()), 0u);
    EXPECT_EQ(TrianglesNotFacingTheirNormals(MakeLampMesh()), 0u);
    for (std::uint32_t level = 0; level < kBuildingLevelCount; ++level)
        EXPECT_EQ(TrianglesNotFacingTheirNormals(MakeBuildingLevel(level)), 0u) << "level " << level;
}

// Each coarser building level drops fine detail and keeps the block, so its shadow loses the fins first.
TEST(ForestBenchContent, EveryCoarserBuildingLevelHasFewerTrianglesAndTheSameBlock)
{
    // The block and the two ledges: three boxes of 24 vertices, first in every level.
    constexpr std::size_t kBlockVertices = 3u * 24u;
    const BenchMesh full = MakeBuildingLevel(0);
    EXPECT_EQ(full.TriangleCount(), 1620u) << "block 12, ledges 24, fins 96 x 12, mast legs 48, braces 32 x 12";
    const std::vector<Mathematics::Vector3> block(full.Positions().begin(), full.Positions().begin() + kBlockVertices);
    std::uint32_t previous = full.TriangleCount();
    for (std::uint32_t level = 1; level < kBuildingLevelCount; ++level)
    {
        const BenchMesh coarse = MakeBuildingLevel(level);
        EXPECT_LT(coarse.TriangleCount(), previous) << "level " << level;
        previous = coarse.TriangleCount();
        ASSERT_GE(coarse.Positions().size(), kBlockVertices) << "level " << level;
        for (std::size_t vertex = 0; vertex < kBlockVertices; ++vertex)
        {
            const Mathematics::Vector3& point = coarse.Positions()[vertex];
            EXPECT_TRUE(point.x == block[vertex].x && point.y == block[vertex].y && point.z == block[vertex].z)
                << "level " << level << " vertex " << vertex;
        }
    }
    EXPECT_EQ(previous, 36u) << "the coarsest level is the block and the ledges";
}

TEST(ForestBenchContent, LeafTexturesCoverTheirShareOfPixels)
{
    const float dense = MakeLeafTexture(7, 0.60f).Coverage;
    const float sparse = MakeLeafTexture(13, 0.13f).Coverage;
    EXPECT_GE(dense, 0.60f);
    EXPECT_LT(dense, 0.65f);
    EXPECT_GE(sparse, 0.13f);
    EXPECT_LT(sparse, 0.16f);
}

// The bytes of the generated file at `path`.
const std::vector<std::uint8_t>& GeneratedBytes(const std::vector<GeneratedFile>& files, std::string_view path)
{
    const auto found = std::find_if(files.begin(), files.end(), [path](const GeneratedFile& file) { return file.Path == path; });
    EXPECT_NE(found, files.end()) << path;
    static const std::vector<std::uint8_t> kNone;
    return found == files.end() ? kNone : found->Bytes;
}

// The bench tree's impostor check compares against its coarsest level, so the engine's glTF loader reads tree_v0
// as two submeshes, each an authored chain of the generator's four levels: level n of each chain is level n of
// the generator.
TEST(ForestBenchContent, TheEngineReadsTheBenchTreeAsTheGeneratorsFourLevels)
{
    const std::vector<GeneratedFile> files = GenerateForestBench(SceneSet::Default);
    const std::vector<std::uint8_t>& glb = GeneratedBytes(files, "Assets/Trees/tree_v0.glb");
    ModelAsset model(GUID::Generate(), "tree_v0.glb");
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(model, Vector<uint8>(glb.begin(), glb.end()), FbxLoaderOptions{}));
    // kTreeSeeds[0] is tree_v0's seed.
    std::vector<TreeLevel> levels;
    for (std::uint32_t level = 0; level < kTreeLevelCount; ++level)
        levels.push_back(BuildTreeLevel(kTreeSeeds[0], level));
    ASSERT_EQ(model.GetMeshes().size(), 2u);
    for (const Mesh& mesh : model.GetMeshes())
    {
        SCOPED_TRACE(mesh.Name);
        ASSERT_TRUE(mesh.Name == "Bark" || mesh.Name == "Leaves");
        const bool leaves = mesh.Name == "Leaves";
        EXPECT_TRUE(mesh.HasAuthoredLODs());
        EXPECT_EQ(mesh.Indices.size(), (leaves ? levels[0].Leaves : levels[0].Bark).Indices().size());
        ASSERT_EQ(mesh.ExtraLODs.size(), kTreeLevelCount - 1u);
        for (std::uint32_t level = 1; level < kTreeLevelCount; ++level)
            EXPECT_EQ(mesh.ExtraLODs[level - 1].size(),
                      (leaves ? levels[level].Leaves : levels[level].Bark).Indices().size())
                << "level " << level;
    }
}

// The levels of a cooked RGBA8 or BC7 texture, decoded to RGBA8.
std::vector<TextureCookMipLevel> DecodedLevels(const TextureAsset& cooked)
{
    std::vector<TextureCookMipLevel> levels;
    for (const TextureMipDesc& level : cooked.GetMipChain())
    {
        TextureCookMipLevel decoded;
        decoded.Width = level.Width;
        decoded.Height = level.Height;
        decoded.Bytes.assign(cooked.GetPixelData() + level.Offset, cooked.GetPixelData() + level.Offset + level.Size);
        if (cooked.GetFormat() == TextureFormat::BC7)
        {
            std::vector<std::uint8_t> rgba;
            EXPECT_TRUE(DecodeBlockPayloadRGBA8(cooked.GetFormat(), level.Width, level.Height, decoded.Bytes.data(),
                                                decoded.Bytes.size(), rgba));
            decoded.Bytes = std::move(rgba);
        }
        levels.push_back(std::move(decoded));
    }
    return levels;
}

// The share of texels of `level` with alpha at or above `cutoff`.
double TexelShare(const TextureCookMipLevel& level, float cutoff)
{
    std::size_t passing = 0;
    for (std::size_t alpha = 3; alpha < level.Bytes.size(); alpha += 4)
        passing += static_cast<float>(level.Bytes[alpha]) / 255.0f >= cutoff ? 1 : 0;
    return level.Bytes.empty() ? 0.0 : static_cast<double>(passing) / static_cast<double>(level.Bytes.size() / 4);
}

// The mip chain the cook builds from `png` under `settings`, before block compression.
std::vector<TextureCookMipLevel> ChainBeforeCompression(const std::vector<std::uint8_t>& png,
                                                        const TextureCookSettings& settings)
{
    const Image::Image8 decoded = Image::Decode8(png, "leaf.png", Image::DecodeChannels::Rgba);
    EXPECT_TRUE(decoded.Valid);
    std::vector<TextureCookMipLevel> chain(1);
    chain[0].Width = decoded.Width;
    chain[0].Height = decoded.Height;
    chain[0].Bytes.assign(decoded.Pixels.begin(), decoded.Pixels.end());
    EXPECT_TRUE(BuildTextureCookMipChain(chain, ComputeTextureCookMipCount(decoded.Width, decoded.Height, settings),
                                         false, true, settings));
    return chain;
}

// The cook of `png` under `inputs`, as the editor's import cook writes it.
std::unique_ptr<TextureAsset> Cook(const std::vector<std::uint8_t>& png, const TextureCookInputs& inputs)
{
    const TextureCookOutput output =
        IsTextureCookEncoderAvailable() ? TextureCookOutput::BC7 : TextureCookOutput::Uncompressed;
    std::vector<std::uint8_t> ktx2;
    std::string error;
    if (!CookTexture(png.data(), png.size(), "leaf.png", ".png", inputs, output, ktx2, error))
    {
        ADD_FAILURE() << error;
        return nullptr;
    }
    auto cooked = std::make_unique<TextureAsset>(GUID::Null(), "leaf.ktx2");
    if (!cooked->LoadFromData(ktx2))
    {
        ADD_FAILURE() << "the cooked leaf texture does not load";
        return nullptr;
    }
    return cooked;
}

// Puts the process-wide GPU transcode target back when the test leaves, also through a failed ASSERT.
struct ScopedTranscodeTarget
{
    TextureGpuTranscodeTarget Previous = TextureAsset::GetGpuTranscodeTarget();
    explicit ScopedTranscodeTarget(TextureGpuTranscodeTarget target) { TextureAsset::SetGpuTranscodeTarget(target); }
    ~ScopedTranscodeTarget() { TextureAsset::SetGpuTranscodeTarget(Previous); }
    ScopedTranscodeTarget(const ScopedTranscodeTarget&) = delete;
    ScopedTranscodeTarget& operator=(const ScopedTranscodeTarget&) = delete;
};

// A leaf texture's Mask material turns on alpha coverage (#7783), so its chain ends at 4 x 4. The
// 4 x 4 level holds the rule's value before BC7 and to one sample after it; larger levels hold it
// through BC7 to one texel, or 1% of the share.
TEST(ForestBenchContent, LeafTexturesKeepTheirSampledCoverageInEveryCookedMipUnderTheMaskDefault)
{
    constexpr double kBlockTexels = 16.0;        // one BC7 block, the smallest corrected level
    constexpr double kBlockSample = 1.0 / 64.0;  // one sample of the 4 x 4 level
    constexpr double kRecordedRuleTexels = 256.0; // the oracle's scan is slow on larger levels
    constexpr double kShareTolerance = 0.1;      // larger levels before BC7, relative to level 0's share
    constexpr double kCompressionShare = 0.01;   // larger levels after BC7, relative to level 0's share
    const ScopedTranscodeTarget transcode(TextureGpuTranscodeTarget::BC7);
    const std::vector<GeneratedFile> files = GenerateForestBench(SceneSet::Default);
    const std::pair<std::string_view, std::string_view> leaves[] = {
        {"Assets/Trees/leaf_sparse.png", "Assets/Materials/LeavesSparse.material"},
        {"Assets/Trees/leaf_dense.png", "Assets/Materials/Leaves.material"}};
    for (const auto& [texturePath, materialPath] : leaves)
    {
        SCOPED_TRACE(texturePath);
        const std::vector<std::uint8_t>& materialBytes = GeneratedBytes(files, materialPath);
        const nlohmann::json material = nlohmann::json::parse(materialBytes.begin(), materialBytes.end());
        ASSERT_EQ(material.at("alphaMode"), "Mask");
        const float cutoff = material.at("properties").at("alphaCutoff").get<float>();
        // The texture's metadata once the material's albedoMap bind has tagged its usage.
        const auto readMetadata = [](const char* key, std::string& value) {
            if (std::string_view(key) != kTextureUsageMetaKey)
                return false;
            value = "color";
            return true;
        };
        TextureCookInputs ordinary;
        std::string error;
        ASSERT_TRUE(ResolveTextureCookInputs(".png", readMetadata, ordinary, error)) << error;
        const std::optional<float> coverageCutoff = MaskedTextureCoverageCutoff(".png", readMetadata, cutoff);
        ASSERT_TRUE(coverageCutoff.has_value());
        TextureCookInputs masked = ordinary;
        masked.Settings.PreserveAlphaCoverage = true;
        masked.Settings.AlphaCoverageCutoff = *coverageCutoff;

        const std::vector<std::uint8_t>& png = GeneratedBytes(files, texturePath);
        const auto ordinaryStart = std::chrono::steady_clock::now();
        const std::unique_ptr<TextureAsset> ordinaryCook = Cook(png, ordinary);
        const auto maskedStart = std::chrono::steady_clock::now();
        const std::unique_ptr<TextureAsset> maskedCook = Cook(png, masked);
        const auto maskedEnd = std::chrono::steady_clock::now();
        ASSERT_TRUE(ordinaryCook && maskedCook);
        RecordProperty(std::format("LeafCook {}", texturePath),
                       std::format("ordinaryMs={} maskDefaultMs={}",
                                   std::chrono::duration<double, std::milli>(maskedStart - ordinaryStart).count(),
                                   std::chrono::duration<double, std::milli>(maskedEnd - maskedStart).count()));
        const std::vector<TextureCookMipLevel> before = DecodedLevels(*ordinaryCook);
        const std::vector<TextureCookMipLevel> after = DecodedLevels(*maskedCook);
        ASSERT_FALSE(after.empty());
        ASSERT_GT(before.size(), after.size());
        EXPECT_EQ(static_cast<double>(after.back().Width) * after.back().Height, kBlockTexels) << "the kept chain ends at one block";
        EXPECT_EQ(after[0].Bytes, before[0].Bytes) << "mip 0 is the source";
        const std::vector<TextureCookMipLevel> uncompressed = ChainBeforeCompression(png, masked.Settings);
        const std::vector<TextureCookMipLevel> plain = ChainBeforeCompression(png, ordinary.Settings);
        ASSERT_EQ(uncompressed.size(), after.size());
        ASSERT_EQ(plain.size(), before.size());
        const double share = TestOracle::SampledAlphaCoverage(after[0], cutoff);
        for (std::size_t level = 0; level < after.size(); ++level)
        {
            const double kept = TestOracle::SampledAlphaCoverage(after[level], cutoff);
            const double beforeBc7 = TestOracle::SampledAlphaCoverage(uncompressed[level], cutoff);
            const double texels = static_cast<double>(after[level].Width) * after[level].Height;
            // The rule's value, recorded down from 16 x 16 for the levels table.
            const double rule =
                texels <= kRecordedRuleTexels ? TestOracle::NearestReachableCoverage(plain[level], cutoff, share) : -1.0;
            RecordProperty(std::format("LeafCoverage {} level {}", texturePath, level),
                           std::format("size={} texelOrdinary={} texelMaskDefault={} sampledOrdinary={} rule={} "
                                       "sampledBeforeBc7={} sampledMaskDefault={}",
                                       after[level].Width, TexelShare(before[level], cutoff),
                                       TexelShare(after[level], cutoff),
                                       TestOracle::SampledAlphaCoverage(before[level], cutoff), rule, beforeBc7, kept));
            if (texels == kBlockTexels)
            {
                EXPECT_EQ(beforeBc7, rule) << "level " << level << " before BC7";
                EXPECT_LE(std::abs(kept - rule), kBlockSample) << "level " << level << " after BC7";
                continue;
            }
            EXPECT_LE(std::abs(beforeBc7 - share), kShareTolerance * share) << "level " << level;
            EXPECT_LE(std::abs(kept - beforeBc7), std::max(1.0 / texels, kCompressionShare * share))
                << "level " << level;
        }
    }
}

// The committed camera poses of every forest layout, staged beside the test executable.
nlohmann::json ReadPoses()
{
    std::ifstream stream(TestPaths::ExecutableDirectory() / "Fixtures" / "ForestBench" / "Poses.json");
    return nlohmann::json::parse(stream, nullptr, false);
}

TEST(ForestBenchPoses, EveryLayoutHasItsPosesAndFlightsAtTheGeneratedExtent)
{
    const nlohmann::json poses = ReadPoses();
    ASSERT_FALSE(poses.is_discarded()) << "Poses.json is missing or is not JSON";
    ASSERT_TRUE(poses.contains("layouts"));
    for (const std::uint32_t treeCount : {1000u, 10000u, 100000u, 400000u})
    {
        SCOPED_TRACE(treeCount);
        const nlohmann::json& layout = poses["layouts"][std::to_string(treeCount)];
        const float halfExtent = LayoutForest(treeCount).HalfExtent;
        EXPECT_EQ(layout["halfExtent"].get<float>(), halfExtent);
        for (const char* name : {"inside", "edge", "overview", "away"})
            ASSERT_EQ(layout["poses"][name]["position"].size(), 3u) << name;
        for (const char* name : {"walk", "over"})
            ASSERT_GT(layout["flights"][name]["steps"].get<int>(), 1) << name;
        // The ground poses stand between two grid columns: half a spacing off the nearest column.
        const float insideX = layout["poses"]["inside"]["position"][0].get<float>();
        EXPECT_EQ(std::fmod(insideX + halfExtent, kTreeSpacing), kTreeSpacing * 0.5f);
        EXPECT_EQ(layout["poses"]["edge"]["position"][2].get<float>(), -halfExtent - 20.0f);
        EXPECT_EQ(layout["poses"]["away"]["position"][2].get<float>(), -halfExtent + 3.0f);
    }
}

// The eye and the unit view direction of a pose: yaw 0 looks along +X and yaw 90 along +Z; a negative
// pitch looks down.
struct PoseView
{
    Mathematics::Vector3 Eye;
    Mathematics::Vector3 Forward;
};

PoseView ReadPoseView(const nlohmann::json& pose)
{
    const float yaw = Mathematics::ToRadians(pose.at("yawDeg").get<float>());
    const float pitch = Mathematics::ToRadians(pose.at("pitchDeg").get<float>());
    const nlohmann::json& position = pose.at("position");
    return {Mathematics::Vector3(position[0].get<float>(), position[1].get<float>(), position[2].get<float>()),
            Mathematics::Vector3(std::cos(pitch) * std::cos(yaw), std::sin(pitch), std::cos(pitch) * std::sin(yaw))};
}

// The Scene View's default far clip (SceneViewSettings::kDefaultFarClip; this target does not link the
// editor), in meters: every object of a pose stands nearer.
constexpr float kSceneViewFarClip = 3000.0f;

// The bounding spheres of the prop scene's kinds, in the order of PropKind, built here from the meshes:
// the saplings are tree_v0 (seed 1000) at kSaplingScale.
std::array<PropSphere, kPropKindCount> PropSpheres()
{
    const PropSphere leaves = MeshSphere(BuildTreeLevel(1000, 0).Leaves);
    return {PropSphere{leaves.Radius * kSaplingScale, leaves.CenterHeight * kSaplingScale}, MeshSphere(MakePoleMesh()),
            MeshSphere(MakeCrateMesh()), MeshSphere(MakeLampMesh())};
}

// The projected diameter, in pixels of the reference view, of `object`'s sphere seen from `eye`,
// measured with std::tan.
float ReferenceSizePx(const PropPlacement& object, const PropSphere& sphere, const Mathematics::Vector3& eye)
{
    const float halfFovTangent = std::tan(Mathematics::ToRadians(kReferenceVerticalFovDegrees * 0.5f));
    const Mathematics::Vector3 center = object.Position + Mathematics::Vector3(0.0f, sphere.CenterHeight, 0.0f);
    return sphere.Radius * kReferenceViewHeightPx / ((center - eye).Length() * halfFovTangent);
}

// Each row of the prop scene spans its stated pixels of the reference view from the `sizes` pose,
// measured here with std::tan on the sphere the renderer bounds each placed object with.
TEST(ForestBenchPoses, EachPropRowSpansItsPixelsFromTheSizesPose)
{
    const nlohmann::json poses = ReadPoses();
    ASSERT_FALSE(poses.is_discarded()) << "Poses.json is missing or is not JSON";
    const PoseView view = ReadPoseView(poses["layouts"]["props_size_cull"]["poses"]["sizes"]);
    EXPECT_EQ(view.Eye.y, kSizesPoseEyeHeight);
    EXPECT_NEAR(view.Forward.z, 1.0f, 1e-6f) << "the sizes pose looks along +Z";

    const std::array<PropSphere, kPropKindCount> spheres = PropSpheres();
    // The radii of the README's table. A sphere that is not the sphere around the vertex box fails here.
    constexpr std::array<float, kPropKindCount> kReadmeRadii = {1.30f, 1.25f, 0.43f, 0.26f};
    constexpr float kReadmeRounding = 0.005f; // the table gives centimeters
    for (std::size_t kind = 0; kind < kPropKindCount; ++kind)
        EXPECT_NEAR(spheres[kind].Radius, kReadmeRadii[kind], kReadmeRounding) << "kind " << kind;
    const PropLayout layout = LayoutProps(spheres);
    ASSERT_EQ(layout.Objects.size(), kPropKindCount * kPropRowSizesPx.size() * kPropObjectsPerRow);
    // A 16:9 view sees 45.7 degrees to each side of its axis at a vertical field of view of 60 degrees.
    constexpr float kHalfWidthDegrees = 45.0f;
    for (std::size_t index = 0; index < layout.Objects.size(); ++index)
    {
        const PropPlacement& object = layout.Objects[index];
        const PropSphere& sphere = spheres[static_cast<std::size_t>(object.Kind)];
        SCOPED_TRACE(std::format("object {} kind {} size {}", index, static_cast<int>(object.Kind), object.SizePx));
        EXPECT_EQ(object.SizePx, kPropRowSizesPx[(index / kPropObjectsPerRow) % kPropRowSizesPx.size()]);
        EXPECT_NEAR(ReferenceSizePx(object, sphere, view.Eye), object.SizePx, 1e-3f * object.SizePx);
        EXPECT_LT((object.Position - view.Eye).Length(), kSceneViewFarClip);
        EXPECT_LT(Mathematics::ToDegrees(std::abs(std::atan2(object.Position.x, object.Position.z))), kHalfWidthDegrees);
    }
}

// A size cull of 1.5 px keeps two rows of each kind, meets one on its edge, and drops two that stand at
// least 0.3 px under it, so a pair of frames with and without the cull differs in whole rows.
TEST(ForestBenchPoses, ThePropRowsStraddleASizeCullOfOneAndAHalfPixels)
{
    constexpr float kCullPx = 1.5f;
    constexpr float kClearMarginPx = 0.3f;
    std::uint32_t above = 0;
    std::uint32_t on = 0;
    std::uint32_t clearlyBelow = 0;
    for (const float sizePx : kPropRowSizesPx)
    {
        above += sizePx > kCullPx ? 1u : 0u;
        on += sizePx == kCullPx ? 1u : 0u;
        clearlyBelow += sizePx <= kCullPx - kClearMarginPx ? 1u : 0u;
    }
    EXPECT_GE(above, 2u);
    EXPECT_EQ(on, 1u);
    EXPECT_GE(clearlyBelow, 2u);
}

// The `retreat` flight moves the eye back along -Z: at its end every row is smaller than its size from
// the `sizes` pose, every 1.5 px row has crossed under 1.5 px, and every object stays inside the far clip.
TEST(ForestBenchPoses, TheRetreatTakesEveryRowUnderItsSizeInsideTheFarClip)
{
    const nlohmann::json poses = ReadPoses();
    ASSERT_FALSE(poses.is_discarded()) << "Poses.json is missing or is not JSON";
    const nlohmann::json& layout = poses["layouts"]["props_size_cull"];
    const nlohmann::json& flight = layout["flights"]["retreat"];
    ASSERT_GT(flight["steps"].get<int>(), 1);
    const PoseView from = ReadPoseView(flight["from"]);
    const PoseView to = ReadPoseView(flight["to"]);
    const PoseView sizes = ReadPoseView(layout["poses"]["sizes"]);
    EXPECT_TRUE(from.Eye.x == sizes.Eye.x && from.Eye.y == sizes.Eye.y && from.Eye.z == sizes.Eye.z)
        << "the retreat starts at the sizes pose";
    EXPECT_NEAR(Mathematics::Vector3::Dot(to.Forward, sizes.Forward), 1.0f, 1e-6f) << "the retreat keeps the view";

    const std::array<PropSphere, kPropKindCount> spheres = PropSpheres();
    for (const PropPlacement& object : LayoutProps(spheres).Objects)
    {
        SCOPED_TRACE(std::format("kind {} size {}", static_cast<int>(object.Kind), object.SizePx));
        const float endPx = ReferenceSizePx(object, spheres[static_cast<std::size_t>(object.Kind)], to.Eye);
        EXPECT_LT(endPx, object.SizePx);
        if (object.SizePx == 1.5f)
            EXPECT_LT(endPx, 1.5f);
        EXPECT_LT((object.Position - to.Eye).Length(), kSceneViewFarClip);
    }
}

// The building scene's poses look at the building's middle; the cascade poses stand farther away for
// each cascade, `boundary01` between the first two; every pose stands inside the scene's half extent.
TEST(ForestBenchPoses, EachCascadePoseLooksAtTheBuildingFromFartherAway)
{
    const nlohmann::json poses = ReadPoses();
    ASSERT_FALSE(poses.is_discarded()) << "Poses.json is missing or is not JSON";
    const nlohmann::json& layout = poses["layouts"]["building_cascades"];
    EXPECT_EQ(layout["halfExtent"].get<float>(), kBuildingSceneHalfExtent);
    // The middle of the building with its mast, 23 m tall.
    const Mathematics::Vector3 aim(0.0f, 8.0f, 0.0f);
    // The pose's direction is written to 0.01 degrees.
    constexpr float kMinimumAimCosine = 0.99999f;
    std::vector<float> distances;
    for (const char* name : {"cascade0", "boundary01", "cascade1", "cascade2", "cascade3"})
    {
        SCOPED_TRACE(name);
        const PoseView view = ReadPoseView(layout["poses"][name]);
        const Mathematics::Vector3 toAim = aim - view.Eye;
        const float distance = toAim.Length();
        EXPECT_GT(Mathematics::Vector3::Dot(toAim * (1.0f / distance), view.Forward), kMinimumAimCosine);
        EXPECT_LT(std::max(std::abs(view.Eye.x), std::abs(view.Eye.z)), kBuildingSceneHalfExtent);
        if (!distances.empty())
            EXPECT_GT(distance, distances.back());
        distances.push_back(distance);
    }
}

// The horizontal direction the sun's shadows fall in: the +Z axis of kSunRotation (BenchFiles.cpp) on
// the ground. That sun is 50 degrees high.
const Mathematics::Vector3 kShadowDirection = Mathematics::Vector3(-0.5f, 0.0f, 0.866025f);

// Each cascade has three small casters whose spheres are 0.5, 1 and 2 of its texels across. In every
// pose each caster stands at the building's depth, clear of its ledges and of the other casters, on the
// side away from its shadow.
TEST(ForestBenchPoses, EachCascadeHasCastersOfHalfOneAndTwoTexels)
{
    const nlohmann::json poses = ReadPoses();
    ASSERT_FALSE(poses.is_discarded()) << "Poses.json is missing or is not JSON";
    const PropSphere crate = MeshSphere(MakeCrateMesh());
    const std::vector<CasterPlacement> casters = LayoutCascadeCasters(crate);
    ASSERT_EQ(casters.size(), kCascadeTexelWidths.size() * kCasterSizesInTexels.size());
    // The ledges reach 6.6 m from the center along each axis: their corners 9.33 m.
    constexpr float kLedgeCornerReach = 9.34f;
    constexpr float kDepthTolerance = 0.01f;
    for (std::size_t index = 0; index < casters.size(); ++index)
    {
        const CasterPlacement& caster = casters[index];
        SCOPED_TRACE(std::format("caster {} cascade {}", index, caster.Cascade));
        EXPECT_EQ(caster.Cascade, index / kCasterSizesInTexels.size());
        EXPECT_EQ(caster.SizeInTexels, kCasterSizesInTexels[index % kCasterSizesInTexels.size()]);
        const float diameter = 2.0f * crate.Radius * caster.Scale;
        EXPECT_NEAR(diameter, caster.SizeInTexels * kCascadeTexelWidths[caster.Cascade], 1e-6f);
        EXPECT_GT(caster.Position.Length(), kLedgeCornerReach);
        EXPECT_LT(Mathematics::Vector3::Dot(caster.Position, kShadowDirection), 0.0f);
        for (const auto& [name, pose] : poses["layouts"]["building_cascades"]["poses"].items())
        {
            const PoseView view = ReadPoseView(pose);
            const Mathematics::Vector3 level = Mathematics::Vector3(view.Forward.x, 0.0f, view.Forward.z).Normalize();
            const Mathematics::Vector3 eye(view.Eye.x, 0.0f, view.Eye.z);
            EXPECT_NEAR(Mathematics::Vector3::Dot(caster.Position - eye, level), Mathematics::Vector3::Dot(eye * -1.0f, level),
                        kDepthTolerance)
                << name;
        }
        // Centers more than both diameters apart keep each shadow off the other caster: under a sun 50
        // degrees high, a crate's shadow is shorter than its sphere's radius.
        for (std::size_t other = index + 1; other < casters.size(); ++other)
        {
            const float diameters = 2.0f * crate.Radius * (caster.Scale + casters[other].Scale);
            EXPECT_GT((caster.Position - casters[other].Position).Length(), diameters) << "caster " << other;
        }
    }
}

class ForestBenchSceneTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Workspace = TestUtils::MakeUniqueTempDirectory("ForestBenchSceneTests");
        ApplicationConfig config{};
        config.WorkspaceDirectory = m_Workspace.string();
        config.AssetDirectory = "Assets";
        ScriptsConfig scriptsConfig{};
        scriptsConfig.disableClr = true;
        scriptsConfig.enableHotReload = false;
        scriptsConfig.enableAutoProjectGeneration = false;
        EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);
        ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
        m_Resolver.emplace(EngineCore::GetInstance().GetAssetManager(), EngineCore::GetInstance().GetResolvedAssetRoot(),
                           Scene::AssetManagerSceneResolver::UnknownFile::Register);
    }

    void TearDown() override
    {
        m_Resolver.reset();
        EngineCore::GetInstance().Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(m_Workspace, ec);
    }

    std::filesystem::path m_Workspace;
    std::optional<Scene::AssetManagerSceneResolver> m_Resolver;
};

// The scene the load test reads: all seven models.
constexpr std::string_view kThousandTreeScene = "Assets/Scenes/forest_mixed_1000.scene";

// True when `part` has a world transform at the world position of `tree`.
bool HasWorldPositionOf(ECS::World& world, ECS::EntityHandle part, ECS::EntityHandle tree)
{
    const Components::WorldTransform* partWorld = world.GetComponent<Components::WorldTransform>(part);
    const Components::WorldTransform* treeWorld = world.GetComponent<Components::WorldTransform>(tree);
    return partWorld != nullptr && treeWorld != nullptr && partWorld->Position.X == treeWorld->Position.X &&
           partWorld->Position.Y == treeWorld->Position.Y && partWorld->Position.Z == treeWorld->Position.Z;
}

// A material's texture GUID that the project does not give its texture binds the white default with no
// log line, and white leaves pass the alpha cutoff on every texel.
TEST_F(ForestBenchSceneTests, EveryMaterialNamesItsTextureByTheGuidTheMountedProjectGivesIt)
{
    std::vector<GeneratedFile> files = GenerateForestBench(SceneSet::Default);
    std::erase_if(files, [](const GeneratedFile& file) { return file.Path.starts_with("Assets/Scenes/"); });
    std::string error;
    ASSERT_TRUE(WriteGeneratedFiles(m_Workspace, files, error)) << error;
    AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    std::uint32_t textured = 0;
    std::uint32_t untextured = 0;
    for (const GeneratedFile& file : files)
    {
        if (!file.Path.ends_with(".material"))
            continue;
        const nlohmann::json material = nlohmann::json::parse(file.Bytes.begin(), file.Bytes.end());
        // The prop, lamp and building materials draw a plain color and name no texture.
        if (material.at("textures").empty())
        {
            ++untextured;
            continue;
        }
        ++textured;
        const nlohmann::json& albedo = material.at("textures").at("albedoMap");
        const auto texture = registry.RegisterAssetByPath(m_Resolver->GetAssetRoot() / albedo["path"].get<std::string>());
        ASSERT_TRUE(texture.IsOk()) << file.Path;
        EXPECT_EQ(albedo["guid"].get<std::string>(), texture.Value().ToString()) << file.Path;
    }
    EXPECT_EQ(textured, 4u);
    EXPECT_EQ(untextured, 3u);
}

constexpr std::string_view kPropScene = "Assets/Scenes/props_size_cull.scene";
constexpr std::string_view kBuildingScene = "Assets/Scenes/building_cascades.scene";

// The prop scene and the building scene load with every object; the saplings are tree prefabs.
TEST_F(ForestBenchSceneTests, ThePropAndBuildingScenesLoadEveryObject)
{
    std::vector<GeneratedFile> files = GenerateForestBench(SceneSet::Default);
    std::erase_if(files, [](const GeneratedFile& file)
                  { return file.Path.starts_with("Assets/Scenes/") && file.Path != kPropScene && file.Path != kBuildingScene; });
    std::string error;
    ASSERT_TRUE(WriteGeneratedFiles(m_Workspace, files, error)) << error;
    Scene::SceneReadOptions options{};
    options.AssetResolver = &*m_Resolver;
    options.AssetRootOverride = m_Resolver->GetAssetRoot();

    constexpr std::size_t kRows = kPropKindCount * kPropRowSizesPx.size();
    constexpr std::size_t kSaplings = kPropRowSizesPx.size() * kPropObjectsPerRow;
    constexpr std::size_t kProps = kRows * kPropObjectsPerRow - kSaplings;
    const std::pair<std::string_view, std::size_t> scenes[] = {
        {kPropScene, 3u + kProps + 3u * kSaplings},
        {kBuildingScene, 3u + 1u + kCascadeTexelWidths.size() * kCasterSizesInTexels.size()},
    };
    for (const auto& [scene, entities] : scenes)
    {
        SCOPED_TRACE(scene);
        ECS::World world;
        const auto read = Scene::ReadSceneInto(world, m_Workspace / scene, options);
        ASSERT_TRUE(read) << read.Error->message;
        EXPECT_EQ(world.GetEntityCount(), entities) << "the sun, the sky, the ground, each prop, and a root, a bark and "
                                                        "a leaves entity per sapling";
    }
}

// The generated prefabs give each child its own Transform line, so each tree's bark and leaves are at
// their root's world position.
TEST_F(ForestBenchSceneTests, TheThousandTreeSceneLoadsEveryTreePartAtItsTree)
{
    std::vector<GeneratedFile> files = GenerateForestBench(SceneSet::Default);
    std::erase_if(files, [](const GeneratedFile& file)
                  { return file.Path.starts_with("Assets/Scenes/") && file.Path != kThousandTreeScene; });
    std::string error;
    ASSERT_TRUE(WriteGeneratedFiles(m_Workspace, files, error)) << error;

    ECS::World world;
    Scene::SceneReadOptions options{};
    options.AssetResolver = &*m_Resolver;
    options.AssetRootOverride = m_Resolver->GetAssetRoot();
    const auto read = Scene::ReadSceneInto(world, m_Workspace / kThousandTreeScene, options);
    ASSERT_TRUE(read) << read.Error->message;
    EXPECT_EQ(world.GetEntityCount(), 3u * 1000u + 3u) << "a root, a bark and a leaves entity per tree; the sun, the sky, the ground";

    Engine::Renderer::TransformHierarchySystem hierarchy;
    hierarchy.Update(world, 0.0f);
    std::uint32_t parts = 0;
    std::uint32_t partsAwayFromTheirTree = 0;
    world.Query<ECS::Read<Components::Parent>, ECS::Read<Components::MeshRenderer>>().Each(
        [&world, &parts, &partsAwayFromTheirTree](ECS::EntityHandle part, const Components::Parent& parent,
                                                  const Components::MeshRenderer&)
        {
            ++parts;
            if (!HasWorldPositionOf(world, part, parent.Entity))
                ++partsAwayFromTheirTree;
        });
    EXPECT_EQ(parts, 2u * 1000u);
    EXPECT_EQ(partsAwayFromTheirTree, 0u);
}

// The generated asset database turns the Impostor switch on for each of the seven tree models.
TEST(ForestBenchContent, TheAssetDatabaseTurnsImpostorOnForEveryTreeModel)
{
    const std::vector<GeneratedFile> files = GenerateForestBench(SceneSet::Default);
    const auto database = std::find_if(files.begin(), files.end(),
                                       [](const GeneratedFile& file) { return file.Path == "AssetDatabase.assetdb"; });
    ASSERT_NE(database, files.end());
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("ForestBenchAssetDatabase")};
    const std::filesystem::path path = folder.Path() / "AssetDatabase.assetdb";
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(database->Bytes.data()),
                                                static_cast<std::streamsize>(database->Bytes.size()));
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    std::string error;
    ASSERT_TRUE(store.LoadFromFile(path, &error)) << error;
    std::uint32_t switchedOn = 0;
    for (const GeneratedFile& file : files)
    {
        // The props and the building ask for no impostor, so the database holds no record of them.
        if (!file.Path.starts_with("Assets/Trees/") || !file.Path.ends_with(".glb"))
            continue;
        const std::optional<GUID> model = store.LookupGuidByPath(file.Path.substr(std::string_view("Assets/").size()));
        ASSERT_TRUE(model.has_value()) << file.Path;
        std::string impostor;
        EXPECT_TRUE(store.TryGetKeyValue(*model, "assets.lod.impostor", impostor)) << file.Path;
        switchedOn += impostor == "1" ? 1u : 0u;
    }
    EXPECT_EQ(switchedOn, 7u);
}

// Every tree of a generated scene carries on its root the far mark of the model its parts draw, as a model
// dragged into a scene does.
TEST_F(ForestBenchSceneTests, EveryTreeRootCarriesTheFarMarkOfItsModel)
{
    std::vector<GeneratedFile> files = GenerateForestBench(SceneSet::Default);
    std::erase_if(files, [](const GeneratedFile& file)
                  { return file.Path.starts_with("Assets/Scenes/") && file.Path != kThousandTreeScene; });
    std::string error;
    ASSERT_TRUE(WriteGeneratedFiles(m_Workspace, files, error)) << error;
    ECS::World world;
    Scene::SceneReadOptions options{};
    options.AssetResolver = &*m_Resolver;
    options.AssetRootOverride = m_Resolver->GetAssetRoot();
    const auto read = Scene::ReadSceneInto(world, m_Workspace / kThousandTreeScene, options);
    ASSERT_TRUE(read) << read.Error->message;

    std::uint32_t parts = 0;
    std::uint32_t partsUnderTheirMark = 0;
    world.Query<ECS::Read<Components::Parent>, ECS::Read<Components::MeshRenderer>>().Each(
        [&world, &parts, &partsUnderTheirMark](ECS::EntityHandle, const Components::Parent& parent,
                                               const Components::MeshRenderer& renderer)
        {
            ++parts;
            const auto* mark = world.GetComponent<Components::FarRepresentation>(parent.Entity);
            if (mark && mark->Model.ToGuid() == renderer.modelAssetGuid.ToGuid())
                ++partsUnderTheirMark;
        });
    EXPECT_EQ(parts, 2u * 1000u);
    EXPECT_EQ(partsUnderTheirMark, parts);
}

} // namespace
} // namespace GameEngine::ForestBench
