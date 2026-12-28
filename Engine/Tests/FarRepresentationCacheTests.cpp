// The far form cache (.gefar), its key and its default combination, and the CPU finish of a bake
// (designs/rendering/far-representation.md, 3c, 3d, 3h).

#include "Assets/AssetDecodeGate.h"
#include "Assets/FarRepresentationCache.h"
#include "Assets/ModelAsset.h"
#include "Assets/TextureCook.h"
#include "Assets/TextureCookWorkers.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationBaker.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelMaterialBridge.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "FileSystem/FileSystem.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/HalfFloat.h"
#include "Mathematics/VectorOps.h"
#include "../Source/Assets/FarRepresentationCacheDetail.h"
#include "../Source/Engine/Rendering/FarRepresentation/FarFormFinish.h"
#include "ScopedDeepTempDir.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <random>

using namespace GameEngine;
using GameEngine::Engine::Renderer::ConvertedModelMaterial;
using GameEngine::Engine::Renderer::DefaultFarCombination;
using GameEngine::Engine::Renderer::FarFormFinish;
using GameEngine::Engine::Renderer::ModelRenderResources;
namespace fs = std::filesystem;

namespace
{

const GUID kModel = GUID::Derive(GUID{}, "far-cache-test/model");
const GUID kBark = GUID::Derive(GUID{}, "far-cache-test/bark");
const GUID kLeaves = GUID::Derive(GUID{}, "far-cache-test/leaves");
const GUID kLeavesSparse = GUID::Derive(GUID{}, "far-cache-test/leaves-sparse");
const GUID kGraph = GUID::Derive(GUID{}, "far-cache-test/graph");
const GUID kTexture = GUID::Derive(GUID{}, "far-cache-test/texture");
const GUID kOtherTexture = GUID::Derive(GUID{}, "far-cache-test/other-texture");
const GUID kUnrelated = GUID::Derive(GUID{}, "far-cache-test/unrelated");

FarFormLayout SmallLayout()
{
    FarFormLayout layout;
    layout.FrameCount = 2;
    layout.FrameSize = 8;
    layout.MipCount = FarFormMipCount(layout.FrameSize);
    layout.SphereCenter = Mathematics::Vector3(0.0f, 1.0f, 0.0f);
    layout.SphereRadius = 2.0f;
    return layout;
}

FarFormFile SampleFile()
{
    FarFormFile file;
    file.Model = kModel;
    file.Combination.Materials = {kBark, kLeaves};
    file.Layout = SmallLayout();
    for (uint32 submesh = 0; submesh < 2u; ++submesh)
    {
        FarFormPartReach part;
        part.Submesh = submesh;
        for (uint32 point = 0; point < kFarFormReachPointCount; ++point)
            part.Points[point] = Mathematics::Vector3(0.5f * point, -0.25f * point, static_cast<float>(submesh));
        file.Layout.Parts.push_back(part);
    }
    file.Key = {ComputeFarIdentityHash(file.Model, file.Combination), 0x1234u, 0x5678u,
                ComputeFarConfigHash(file.Layout, 0u, 0u, kFarMatchLadder, FarLevelReference{})};
    for (uint32 level = 0; level < file.Layout.MipCount; ++level)
    {
        const uint32 side = file.Layout.FrameCount * (file.Layout.FrameSize >> level);
        const std::size_t bytes = static_cast<std::size_t>(side / 4u) * (side / 4u) * 16u;
        file.Maps.Map0.emplace_back(bytes, static_cast<uint8>(level + 1));
        file.Maps.Map1.emplace_back(bytes, static_cast<uint8>(level + 7));
        file.Maps.Map2.emplace_back(bytes, static_cast<uint8>(level + 13));
        file.Maps.Map3.emplace_back(bytes / 2u, static_cast<uint8>(level + 19));
    }
    return file;
}

// A dependency graph for the closure: each asset's direct edges.
std::function<Vector<GUID>(const GUID&)> Edges(const std::map<GUID, Vector<GUID>>& graph)
{
    return [graph](const GUID& asset)
    {
        const auto it = graph.find(asset);
        return it == graph.end() ? Vector<GUID>{} : it->second;
    };
}

// The Source row of kModel drawn with `materials` over `graph`, each asset's bytes from `bytes`; every
// asset is registered.
uint64 SourceHash(const std::map<GUID, Vector<GUID>>& graph, const std::map<GUID, uint64>& bytes,
                  const Vector<GUID>& materials)
{
    Vector<FarSourceInput> inputs;
    const Vector<GUID> assets =
        CollectFarSourceAssets(kModel, FarCombination{materials}, [](const GUID&) { return true; }, Edges(graph));
    for (const GUID& asset : assets)
        inputs.push_back({asset, bytes.at(asset), 0u});
    return ComputeFarSourceHash(0xABCDu, inputs);
}

// The bytes of `file` with its FrameCount field set to `frameCount` and every map level empty.
std::string WithFrameCountAndNoMaps(const fs::path& file, uint32 frameCount, uint32 mipCount)
{
    std::ifstream in(file, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    // Magic, version, model, material count, two materials, four key rows: FrameCount follows.
    constexpr std::size_t kFrameCountOffset = 4 + 4 + 16 + 4 + 2 * 16 + 4 * 8;
    // FrameCount, FrameSize, MipCount, the sphere's center and radius, then a match record with no size.
    constexpr std::size_t kLayoutEnd = kFrameCountOffset + 3 * 4 + 4 * 4;
    constexpr std::size_t kEmptyMatchRecordBytes = 6 * 4;
    bytes.resize(kLayoutEnd + kEmptyMatchRecordBytes);
    std::memcpy(bytes.data() + kFrameCountOffset, &frameCount, sizeof(frameCount));
    const uint64 noBytes = 0;
    for (uint32 level = 0; level < 2 * mipCount; ++level)
        bytes.append(reinterpret_cast<const char*>(&noBytes), sizeof(noBytes));
    return bytes;
}

// A record of two ladder sizes, every field distinct.
FarMatchRecord SampleMatch()
{
    FarMatchRecord record;
    record.SwitchSizePx = 97.7f;
    record.StepsPerOctave = 4u;
    record.FloorPx = 24.0f;
    record.NormalResponse = -0.031f;
    record.NormalResponseDirection = 80u;
    record.Sizes.push_back({138.2f, 0.95f, 3u, 0.88f, 4u, -0.012f, 5u, 0u, -0.034f, 9u, 0.91f, 10u});
    record.Sizes.push_back({116.2f, 0.91f, 6u, 0.86f, 7u, 0.021f, 8u, 2u, 0.027f, 11u, 0.83f, 12u});
    return record;
}

// A model of two submeshes of one quad, each with `lastLevel` as its one coarser level.
std::unique_ptr<ModelAsset> ModelWithLastLevel(const Vector<uint32>& lastLevel)
{
    Vector<Mesh> meshes(2);
    for (Mesh& mesh : meshes)
    {
        mesh.Vertices.resize(4);
        mesh.Indices = {0u, 1u, 2u, 0u, 2u, 3u};
        mesh.ExtraLODs = {lastLevel};
    }
    auto model = std::make_unique<ModelAsset>(kModel, "synthetic://tree.glb");
    model->SetMeshesForTest(std::move(meshes));
    return model;
}

void WriteBytes(const fs::path& path, const std::string& bytes)
{
    std::ofstream(path, std::ios::binary | std::ios::trunc).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// A file in `dir` named as EditorFarFormFile names the far form of `model` and `identity` with Source `source` and
// Config 0, with `tail` in place of the extension.
fs::path FarFileIn(const fs::path& dir, const GUID& model, uint64 identity, uint64 source, const char* tail)
{
    return dir / std::format("{}-{:016x}-{:016x}-{:016x}{}", model.ToString(), identity, source, 0u, tail);
}

} // namespace

// Map 2 (BC5) takes one byte for each texel of each level and map 3 (BC4) half a byte, and both round-trip through the
// file. A file without map 3 reads back without it. The layout is the bench tree's far form: 16 frames of 64 texels,
// five levels. The test records the file's bytes with map 3 and without it.
TEST(FarFormCache, MapThreeTakesHalfAByteForEachTexelAndAFormWithoutTransmissionStoresNone)
{
    TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("ge-far-cache"));
    FarFormFile written = SampleFile();
    written.Layout.FrameCount = kFarFormFrameCount;
    written.Layout.FrameSize = 64u;
    written.Layout.MipCount = FarFormMipCount(written.Layout.FrameSize);
    written.Key.Config = ComputeFarConfigHash(written.Layout, 0u, 0u, kFarMatchLadder, FarLevelReference{});
    written.Maps = {};
    uint64 mapThreeBytes = 0;
    for (uint32 level = 0; level < written.Layout.MipCount; ++level)
    {
        const std::size_t side = (static_cast<std::size_t>(written.Layout.FrameCount) * written.Layout.FrameSize) >> level;
        EXPECT_EQ(FarFormAtlasLevelBytes(written.Layout, level), side * side) << "level " << level;
        written.Maps.Map0.emplace_back(side * side, uint8(1));
        written.Maps.Map1.emplace_back(side * side, uint8(2));
        written.Maps.Map2.emplace_back(side * side, uint8(3));
        written.Maps.Map3.emplace_back(side * side / 2u, uint8(4));
        mapThreeBytes += sizeof(uint64) + side * side / 2u;
    }
    const fs::path path = dir.Path() / "bench.gefar";
    ASSERT_TRUE(WriteFarFormFile(path, written));
    FarFormFile read;
    ASSERT_EQ(ReadFarFormFile(path, written.Model, written.Combination, &written.Key, read), FarFormStatus::Hit);
    EXPECT_EQ(read.Maps.Map2, written.Maps.Map2);
    EXPECT_EQ(read.Maps.Map3, written.Maps.Map3);
    const uint64 fileBytes = fs::file_size(path);
    EXPECT_EQ(CheckFarFormFile(path, written.Model, written.Combination, &written.Key).Status, FarFormStatus::Hit);

    FarFormFile opaque = written;
    opaque.Maps.Map3.clear();
    const fs::path opaquePath = dir.Path() / "opaque.gefar";
    ASSERT_TRUE(WriteFarFormFile(opaquePath, opaque));
    FarFormFile readOpaque;
    ASSERT_EQ(ReadFarFormFile(opaquePath, opaque.Model, opaque.Combination, &opaque.Key, readOpaque),
              FarFormStatus::Hit);
    EXPECT_TRUE(readOpaque.Maps.Map3.empty());
    EXPECT_EQ(readOpaque.Maps.Map2, written.Maps.Map2);
    EXPECT_EQ(fs::file_size(opaquePath), fileBytes - mapThreeBytes);
    EXPECT_EQ(CheckFarFormFile(opaquePath, opaque.Model, opaque.Combination, &opaque.Key).Status, FarFormStatus::Hit);
    RecordProperty("BenchFileBytes", std::to_string(fileBytes));
    RecordProperty("BenchFileBytesWithoutMapThree", std::to_string(fs::file_size(opaquePath)));
}

TEST(FarFormCache, AFileReadsBackAsItWasWritten)
{
    TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("ge-far-cache"));
    const FarFormFile written = SampleFile();
    const fs::path path = dir.Path() / "far.gefar";
    ASSERT_TRUE(WriteFarFormFile(path, written));

    FarFormFile read;
    ASSERT_EQ(ReadFarFormFile(path, written.Model, written.Combination, &written.Key, read), FarFormStatus::Hit);
    EXPECT_EQ(read.Model, written.Model);
    EXPECT_EQ(read.Combination, written.Combination);
    EXPECT_EQ(read.Key, written.Key);
    EXPECT_EQ(read.Layout.FrameCount, written.Layout.FrameCount);
    EXPECT_EQ(read.Layout.FrameSize, written.Layout.FrameSize);
    EXPECT_EQ(read.Layout.SphereRadius, written.Layout.SphereRadius);
    EXPECT_EQ(read.Maps.Map0, written.Maps.Map0);
    EXPECT_EQ(read.Maps.Map1, written.Maps.Map1);
    EXPECT_EQ(read.Maps.Map2, written.Maps.Map2);
    EXPECT_EQ(read.Maps.Map3, written.Maps.Map3);
    ASSERT_EQ(read.Layout.Parts.size(), written.Layout.Parts.size());
    for (std::size_t part = 0; part < read.Layout.Parts.size(); ++part)
    {
        EXPECT_EQ(read.Layout.Parts[part].Submesh, written.Layout.Parts[part].Submesh);
        for (uint32 point = 0; point < kFarFormReachPointCount; ++point)
        {
            EXPECT_EQ(read.Layout.Parts[part].Points[point].x, written.Layout.Parts[part].Points[point].x);
            EXPECT_EQ(read.Layout.Parts[part].Points[point].y, written.Layout.Parts[part].Points[point].y);
            EXPECT_EQ(read.Layout.Parts[part].Points[point].z, written.Layout.Parts[part].Points[point].z);
        }
    }
    EXPECT_EQ(CheckFarFormFile(path, written.Model, written.Combination, &written.Key).Status, FarFormStatus::Hit);
    // A packaged Player trusts the file's own key.
    EXPECT_EQ(ReadFarFormFile(path, written.Model, written.Combination, nullptr, read), FarFormStatus::Hit);
}

// The parts follow the maps: the size check of a shipped file counts them, so a file cut inside them is Corrupt.
TEST(FarFormCache, TheFileCheckCountsThePartsAfterTheMaps)
{
    TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("ge-far-cache"));
    const FarFormFile written = SampleFile();
    const fs::path path = dir.Path() / "far.gefar";
    ASSERT_TRUE(WriteFarFormFile(path, written));
    std::ifstream in(path, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    const fs::path cut = dir.Path() / "cut.gefar";
    WriteBytes(cut, bytes.substr(0, bytes.size() - 12u));
    EXPECT_EQ(CheckFarFormFile(cut, written.Model, written.Combination, &written.Key).Status, FarFormStatus::Corrupt);
}

// The read checks the stored parts as the write does: a point that is not finite makes the file Corrupt.
TEST(FarFormCache, AFileWithAPartPointThatIsNotFiniteIsCorrupt)
{
    TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("ge-far-cache"));
    const FarFormFile written = SampleFile();
    const fs::path path = dir.Path() / "far.gefar";
    ASSERT_TRUE(WriteFarFormFile(path, written));
    std::ifstream in(path, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    // The last value of the file is the z of the last part's last point.
    const float notFinite = std::numeric_limits<float>::quiet_NaN();
    std::memcpy(bytes.data() + bytes.size() - sizeof(float), &notFinite, sizeof(notFinite));
    WriteBytes(path, bytes);
    FarFormFile read;
    EXPECT_EQ(ReadFarFormFile(path, written.Model, written.Combination, &written.Key, read), FarFormStatus::Corrupt);
}

// A part may name only a submesh that the combination draws, once and in order.
TEST(FarFormCache, PartsOfAnUndrawnOrRepeatedSubmeshAreNotWritten)
{
    TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("ge-far-cache"));
    FarFormFile undrawn = SampleFile();
    undrawn.Combination.Materials[1] = GUID{};
    EXPECT_FALSE(WriteFarFormFile(dir.Path() / "undrawn.gefar", undrawn));
    FarFormFile repeated = SampleFile();
    repeated.Layout.Parts[1].Submesh = 0u;
    EXPECT_FALSE(WriteFarFormFile(dir.Path() / "repeated.gefar", repeated));
}

// A file of format version 6 or 7 holds an octahedral normal in map 1, not the mean normal as a vector: it is
// refused, and the table's Log line says to bake again (FarFormTableTests).
TEST(FarFormCache, AFileOfAFormerFormatIsRefused)
{
    TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("ge-far-cache"));
    const FarFormFile written = SampleFile();
    const fs::path path = dir.Path() / "far.gefar";
    ASSERT_TRUE(WriteFarFormFile(path, written));
    std::ifstream in(path, std::ios::binary);
    const std::string current((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    for (const uint32 formerVersion : {6u, 7u})
    {
        std::string bytes = current;
        std::memcpy(bytes.data() + sizeof(uint32), &formerVersion, sizeof(formerVersion));
        WriteBytes(path, bytes);
        FarFormFile read;
        EXPECT_EQ(ReadFarFormFile(path, written.Model, written.Combination, &written.Key, read),
                  FarFormStatus::FormatMismatch)
            << "version " << formerVersion;
    }
}

// Each stored point is a vertex of LOD0, the one farthest along its direction; a submesh that the combination does not
// draw, or that has no vertex, stores none.
TEST(FarFormPartReach, EachStoredPointIsTheLevel0VertexFarthestAlongItsDirection)
{
    Vector<Mesh> meshes(3);
    const Mathematics::Vector3 corners[] = {{-1.0f, -2.0f, -3.0f}, {4.0f, 5.0f, 6.0f}, {0.5f, 0.25f, -0.5f},
                                            {-1.0f, 5.0f, 0.0f},  {4.0f, -2.0f, 1.0f}};
    for (const Mathematics::Vector3& corner : corners)
    {
        Vertex vertex{};
        vertex.Position[0] = corner.x;
        vertex.Position[1] = corner.y;
        vertex.Position[2] = corner.z;
        meshes[0].Vertices.push_back(vertex);
    }
    meshes[1].Vertices = meshes[0].Vertices;
    ModelAsset model(kModel, "synthetic://tree.glb");
    model.SetMeshesForTest(std::move(meshes));

    const Vector<FarFormPartReach> parts = MeasureFarFormPartReach(model, FarCombination{{kBark, GUID{}, kLeaves}});
    ASSERT_EQ(parts.size(), 1u) << "an undrawn submesh or one with no vertex stores points";
    EXPECT_EQ(parts[0].Submesh, 0u);
    uint32 direction = 0;
    for (int x = -1; x <= 1; ++x)
        for (int y = -1; y <= 1; ++y)
            for (int z = -1; z <= 1; ++z)
            {
                if (x == 0 && y == 0 && z == 0)
                    continue;
                const auto along = [x, y, z](const Mathematics::Vector3& point)
                { return x * point.x + y * point.y + z * point.z; };
                float best = -1.0e30f;
                for (const Mathematics::Vector3& corner : corners)
                    best = std::max(best, along(corner));
                const Mathematics::Vector3& stored = parts[0].Points[direction];
                EXPECT_EQ(along(stored), best) << "direction " << x << " " << y << " " << z;
                EXPECT_TRUE(std::any_of(std::begin(corners), std::end(corners),
                                        [&stored](const Mathematics::Vector3& corner)
                                        { return corner.x == stored.x && corner.y == stored.y && corner.z == stored.z; }))
                    << "a stored point is not a vertex";
                ++direction;
            }
}

TEST(FarFormCache, ATruncatedFileIsRefusedAtEveryLength)
{
    TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("ge-far-cache"));
    const FarFormFile written = SampleFile();
    const fs::path path = dir.Path() / "far.gefar";
    ASSERT_TRUE(WriteFarFormFile(path, written));
    std::ifstream in(path, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    const fs::path cut = dir.Path() / "cut.gefar";
    for (std::size_t length = 0; length < bytes.size(); length += 7)
    {
        std::ofstream(cut, std::ios::binary | std::ios::trunc).write(bytes.data(), static_cast<std::streamsize>(length));
        FarFormFile read;
        const FarFormStatus status = ReadFarFormFile(cut, written.Model, written.Combination, &written.Key, read);
        EXPECT_NE(status, FarFormStatus::Hit) << "a file cut at " << length << " of " << bytes.size() << " bytes";
    }
}

// A far form file in a folder whose path passes the 260 characters of a plain Windows path is written, and each of
// its three reads reads it.
TEST(FarFormCache, AFileUnderALongPathIsWrittenAndEachReadReadsIt)
{
    const TestUtils::ScopedDeepTempDir dir("ge-far-cache");
    const FarFormFile written = SampleFile();
    const fs::path path = dir.Path() / TestUtils::LongRelativeFolder(300) / "far.gefar";
    ASSERT_TRUE(WriteFarFormFile(path, written));

    FarFormFile read;
    EXPECT_EQ(ReadFarFormFile(path, written.Model, written.Combination, &written.Key, read), FarFormStatus::Hit);
    EXPECT_EQ(read.Maps.Map0, written.Maps.Map0);
    EXPECT_EQ(CheckFarFormFile(path, written.Model, written.Combination, &written.Key).Status, FarFormStatus::Hit);
    FarMatchRecord match;
    EXPECT_EQ(ReadFarFormHeader(path, written.Model, written.Combination, &written.Key, match), FarFormStatus::Hit);
}

// The hit test reads the header alone: a file cut just past its header is a hit for the header read, and its
// whole read refuses it, so the header read cannot have read a map.
TEST(FarFormCache, TheHeaderReadReadsNoMap)
{
    TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("ge-far-cache"));
    const FarFormFile written = SampleFile();
    const fs::path path = dir.Path() / "far.gefar";
    ASSERT_TRUE(WriteFarFormFile(path, written));
    std::ifstream in(path, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    constexpr std::size_t kHeaderBytes = 28 + 60 + 24;
    const std::size_t length = kHeaderBytes + written.Combination.Materials.size() * GUID::kSize;
    ASSERT_LT(length, bytes.size());
    const fs::path cut = dir.Path() / "header.gefar";
    std::ofstream(cut, std::ios::binary | std::ios::trunc).write(bytes.data(), static_cast<std::streamsize>(length));

    FarMatchRecord match;
    EXPECT_EQ(ReadFarFormHeader(path, written.Model, written.Combination, &written.Key, match), FarFormStatus::Hit);
    EXPECT_EQ(ReadFarFormHeader(cut, written.Model, written.Combination, &written.Key, match), FarFormStatus::Hit);
    FarFormFile read;
    EXPECT_EQ(ReadFarFormFile(cut, written.Model, written.Combination, &written.Key, read), FarFormStatus::Corrupt);
    FarFormKey other = written.Key;
    ++other.Source;
    EXPECT_EQ(ReadFarFormHeader(path, written.Model, written.Combination, &other, match), FarFormStatus::KeyMismatch);
}

TEST(FarFormCache, TheReaderRefusesAFileWhoseKeyDiffersInAnyRow)
{
    TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("ge-far-cache"));
    const FarFormFile written = SampleFile();
    const fs::path path = dir.Path() / "far.gefar";
    ASSERT_TRUE(WriteFarFormFile(path, written));
    FarFormFile read;
    constexpr uint64 FarFormKey::*kRows[] = {&FarFormKey::Identity, &FarFormKey::Source, &FarFormKey::Shader,
                                             &FarFormKey::Config};
    for (int row = 0; row < 4; ++row)
    {
        FarFormKey expected = written.Key;
        expected.*kRows[row] ^= 1u;
        EXPECT_EQ(ReadFarFormFile(path, written.Model, written.Combination, &expected, read), FarFormStatus::KeyMismatch)
            << "row " << row;
    }
    FarCombination other = written.Combination;
    other.Materials[1] = kLeavesSparse;
    EXPECT_EQ(ReadFarFormFile(path, written.Model, other, &written.Key, read), FarFormStatus::CombinationMismatch);
}

TEST(FarFormCache, AnOversizedLayoutIsRefused)
{
    TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("ge-far-cache"));
    FarFormFile written = SampleFile();
    written.Layout.FrameSize = 16;
    written.Layout.MipCount = FarFormMipCount(written.Layout.FrameSize);
    written.Key.Config = ComputeFarConfigHash(written.Layout, 0u, 0u, kFarMatchLadder, FarLevelReference{});
    written.Maps = {};
    for (uint32 level = 0; level < written.Layout.MipCount; ++level)
    {
        const uint32 side = written.Layout.FrameCount * (written.Layout.FrameSize >> level);
        written.Maps.Map0.emplace_back(static_cast<std::size_t>(side / 4u) * (side / 4u) * 16u, uint8(1));
        written.Maps.Map1.emplace_back(static_cast<std::size_t>(side / 4u) * (side / 4u) * 16u, uint8(2));
        written.Maps.Map2.emplace_back(static_cast<std::size_t>(side / 4u) * (side / 4u) * 16u, uint8(3));
        written.Maps.Map3.emplace_back(static_cast<std::size_t>(side / 4u) * (side / 4u) * 8u, uint8(4));
    }
    const fs::path path = dir.Path() / "far.gefar";
    ASSERT_TRUE(WriteFarFormFile(path, written));

    // 2^30 frames of 16 texels: every level's byte count wraps to 0 in 64 bits, so empty levels would match.
    const fs::path oversized = dir.Path() / "oversized.gefar";
    const std::string bytes = WithFrameCountAndNoMaps(path, 1u << 30, written.Layout.MipCount);
    std::ofstream(oversized, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    FarFormFile read;
    EXPECT_EQ(ReadFarFormFile(oversized, written.Model, written.Combination, &written.Key, read), FarFormStatus::Corrupt);

    FarFormLayout layout = written.Layout;
    EXPECT_TRUE(IsValidFarFormLayout(layout));
    layout.FrameCount = kFarFormFrameCount + 1;
    EXPECT_FALSE(IsValidFarFormLayout(layout)) << "more frames than the full sphere";
    layout = written.Layout;
    layout.FrameSize = kFarFormLargestFrameSize * 2;
    layout.MipCount = FarFormMipCount(layout.FrameSize);
    EXPECT_FALSE(IsValidFarFormLayout(layout)) << "a frame larger than the largest";
    layout = written.Layout;
    layout.SphereRadius = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(IsValidFarFormLayout(layout)) << "a sphere that is not finite";
}

// A new file of a far form removes the far form's files under another source or config, and no other file: the files
// of a second model and of another combination, the temporary file of a write and a file of another kind stay.
TEST(FarFormCache, ANewFileRemovesOnlyTheFilesOfItsFarFormThatItSupersedes)
{
    TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("ge-far-cache"));
    const uint64 identity = ComputeFarIdentityHash(kModel, FarCombination{{kBark, kLeaves}});
    const fs::path kept = FarFileIn(dir.Path(), kModel, identity, 2u, ".gefar");
    const fs::path superseded = FarFileIn(dir.Path(), kModel, identity, 1u, ".gefar");
    const fs::path secondModel = FarFileIn(dir.Path(), kUnrelated,
                                           ComputeFarIdentityHash(kUnrelated, FarCombination{{kBark, kLeaves}}), 1u,
                                           ".gefar");
    const fs::path otherCombination = FarFileIn(
        dir.Path(), kModel, ComputeFarIdentityHash(kModel, FarCombination{{kBark, kLeavesSparse}}), 1u, ".gefar");
    const fs::path temporary = FarFileIn(dir.Path(), kModel, identity, 3u, ".gefar.ge-1-2-0.tmp");
    const fs::path otherKind = FarFileIn(dir.Path(), kModel, identity, 1u, ".txt");
    for (const fs::path& file : {superseded, secondModel, otherCombination, temporary, otherKind})
        std::ofstream(file) << "far";

    const std::atomic<uint64> generation{1u};
    RemoveSupersededFarFormFiles(kept, kModel, identity, generation, 1u);
    EXPECT_TRUE(fs::exists(superseded)) << "a file that is not on disk supersedes nothing";

    std::ofstream(kept) << "far";
    RemoveSupersededFarFormFiles(kept, kModel, identity, generation, 1u);
    EXPECT_TRUE(fs::exists(kept));
    EXPECT_FALSE(fs::exists(superseded));
    EXPECT_TRUE(fs::exists(secondModel));
    EXPECT_TRUE(fs::exists(otherCombination));
    EXPECT_TRUE(fs::exists(temporary));
    EXPECT_TRUE(fs::exists(otherKind));
    EXPECT_EQ(kept.filename().string().find(FarFormFilePrefix(kModel, identity)), 0u);
}

// In a folder whose path passes the 260 characters of a plain Windows path, a new file of a far form removes the file
// that it supersedes.
TEST(FarFormCache, ANewFileUnderALongPathRemovesTheFileThatItSupersedes)
{
    const TestUtils::ScopedDeepTempDir dir("ge-far-cache");
    const fs::path deep = dir.Path() / TestUtils::LongRelativeFolder(300);
    const FarFormFile written = SampleFile();
    const uint64 identity = written.Key.Identity;
    const fs::path superseded = FarFileIn(deep, written.Model, identity, 1u, ".gefar");
    const fs::path kept = FarFileIn(deep, written.Model, identity, 2u, ".gefar");
    ASSERT_TRUE(WriteFarFormFile(superseded, written));
    ASSERT_TRUE(WriteFarFormFile(kept, written));

    const std::atomic<uint64> generation{1u};
    RemoveSupersededFarFormFiles(kept, written.Model, identity, generation, 1u);
    std::error_code ec;
    EXPECT_FALSE(fs::exists(FileSystem::ExtendedLengthPath(superseded), ec)) << "the superseded file stays";
    EXPECT_TRUE(fs::exists(FileSystem::ExtendedLengthPath(kept), ec));
}

// A removal sent for a file that a newer file of the same far form has replaced since removes nothing: the newer file,
// which is current now, stays. The removal runs here by hand, after the newer file settled.
TEST(FarFormCache, ARemovalForAFileThatIsNoLongerCurrentRemovesNothing)
{
    TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("ge-far-cache"));
    const uint64 identity = ComputeFarIdentityHash(kModel, FarCombination{{kBark, kLeaves}});
    const fs::path older = FarFileIn(dir.Path(), kModel, identity, 1u, ".gefar");
    const fs::path newer = FarFileIn(dir.Path(), kModel, identity, 2u, ".gefar");
    std::ofstream(older) << "far";
    std::ofstream(newer) << "far";
    std::atomic<uint64> generation{1u};
    generation.store(2u);

    RemoveSupersededFarFormFiles(older, kModel, identity, generation, 1u);
    EXPECT_TRUE(fs::exists(newer)) << "the removal of an older generation removed the current file";

    RemoveSupersededFarFormFiles(newer, kModel, identity, generation, 2u);
    EXPECT_FALSE(fs::exists(older));
    EXPECT_TRUE(fs::exists(newer));
}

TEST(FarFormKey, TwoCombinationsOfOneModelGiveTwoIdentities)
{
    const FarCombination dense{{kBark, kLeaves}};
    const FarCombination sparse{{kBark, kLeavesSparse}};
    EXPECT_NE(ComputeFarIdentityHash(kModel, dense), ComputeFarIdentityHash(kModel, sparse));
    EXPECT_EQ(ComputeFarIdentityHash(kModel, dense), ComputeFarIdentityHash(kModel, FarCombination{{kBark, kLeaves}}));
}

// A model whose slot table assigns a material to its second slot, and whose submeshes use the slots in the
// order 1, 0, 1: the far form is drawn with what each part draws, so its default combination names, per
// submesh, the assigned material and not the file's.
TEST(FarFormCombination, TheDefaultCombinationNamesTheMaterialAssignedToASlot)
{
    const GUID assigned = GUID::Derive(GUID{}, "far-cache-test/assigned");
    ModelAsset model(kModel, "synthetic://tree.glb");
    Vector<Mesh> meshes(3);
    meshes[0].MaterialIndex = 1;
    meshes[1].MaterialIndex = 0;
    meshes[2].MaterialIndex = 1;
    model.SetMeshesForTest(std::move(meshes));
    auto converted = std::make_shared<std::vector<ConvertedModelMaterial>>(2);
    (*converted)[0].derivedGuid = kBark;
    (*converted)[1].derivedGuid = kLeaves;
    (*converted)[1].materialIndex = 1;
    auto state = std::make_shared<Rendering::ModelMaterialState>();
    state->Converted = converted;
    state->SlotMaterials = {kBark, assigned};
    state->FollowMaterials = {assigned, kBark, assigned};
    ModelRenderResources resources{};
    resources.modelGuid = kModel;
    resources.modelAsset = &model;
    resources.materialState = state;

    const FarCombination combination = DefaultFarCombination(resources);
    EXPECT_EQ(combination, (FarCombination{{assigned, kBark, assigned}})) << "one material per submesh, not per slot";
    const FarCombination fileMaterials{{kLeaves, kBark, kLeaves}};
    EXPECT_NE(ComputeFarIdentityHash(kModel, combination), ComputeFarIdentityHash(kModel, fileMaterials))
        << "the far form of the file's materials is a different file";
}

TEST(FarFormKey, ASubmeshTheCombinationDoesNotDrawChangesTheIdentity)
{
    EXPECT_NE(ComputeFarIdentityHash(kModel, FarCombination{{kBark, kLeaves}}),
              ComputeFarIdentityHash(kModel, FarCombination{{kBark, GUID{}}}));
}

TEST(FarFormKey, TheShaderRowFollowsEachCaptureProgramInOrder)
{
    const std::string bark = "0123456789abcdef";
    const std::string leaves = "fedcba9876543210";
    const std::string editedLeaves = "fedcba9876543211";
    const std::string impostor = "0011223344556677";
    const uint64 base = ComputeFarShaderHash(std::vector<std::string>{bark, leaves}, impostor);
    EXPECT_NE(ComputeFarShaderHash(std::vector<std::string>{bark, editedLeaves}, impostor), base);
    EXPECT_NE(ComputeFarShaderHash(std::vector<std::string>{leaves, bark}, impostor), base)
        << "the order is the submeshes'";
    EXPECT_EQ(ComputeFarShaderHash(std::vector<std::string>{bark, leaves}, impostor), base);
}

// The match check draws the far card through the impostor surface, so an edit of that surface is a new key.
TEST(FarFormKey, TheImpostorProgramChangesTheKey)
{
    const std::vector<std::string> materials{"0123456789abcdef", "fedcba9876543210"};
    EXPECT_NE(ComputeFarShaderHash(materials, "0011223344556677"), ComputeFarShaderHash(materials, "0011223344556678"));
    EXPECT_NE(ComputeFarShaderHash(materials, ""), ComputeFarShaderHash(materials, "0011223344556677"));
}

// Every input of the ladder is in the Config row: the anchor's density budget, the top step, the steps per octave,
// the floor and the version of the direction set.
TEST(FarFormKey, TheLadderInputsChangeTheKey)
{
    const FarFormLayout layout = SmallLayout();
    const uint64 base = ComputeFarConfigHash(layout, 0u, 0u, kFarMatchLadder, FarLevelReference{});
    Vector<FarMatchLadderSpec> ladders(5, kFarMatchLadder);
    ladders[0].DensityBudget *= 0.5f;
    ladders[1].TopStep += 1;
    ladders[2].StepsPerOctave += 1u;
    ladders[3].FloorPx += 1.0f;
    ladders[4].DirectionSetVersion += 1u;
    for (std::size_t input = 0; input < ladders.size(); ++input)
        EXPECT_NE(ComputeFarConfigHash(layout, 0u, 0u, ladders[input], FarLevelReference{}), base) << "input " << input;
    EXPECT_EQ(ComputeFarConfigHash(layout, 0u, 0u, kFarMatchLadder, FarLevelReference{}), base);
}

// The level inputs of the switch are in the Config row: a far form baked under another selection mode, error budget or
// Triangle Density Limit draws other levels, so it is another far form.
TEST(FarFormKey, TheLevelInputsOfTheSwitchChangeTheKey)
{
    const FarFormLayout layout = SmallLayout();
    const uint64 base = ComputeFarConfigHash(layout, 0u, 0u, kFarMatchLadder, FarLevelReference{});
    Vector<FarLevelReference> references(4);
    references[0].Mode = Rendering::LodSelectionMode::Coverage;
    references[1].SseToCoverage *= 2.0f;
    references[2].SseToCoverageTight *= 2.0f;
    references[3].DensityBudget *= 0.25f;
    for (std::size_t input = 0; input < references.size(); ++input)
        EXPECT_NE(ComputeFarConfigHash(layout, 0u, 0u, kFarMatchLadder, references[input]), base) << "input " << input;
}

// The check compares against the coarsest level, which the model's level settings change with the same source
// bytes: a new last level of a drawn submesh is a new Config row; a submesh the combination does not draw is not.
TEST(FarFormKey, TheLevelChainSettingsChangeTheKey)
{
    const std::unique_ptr<ModelAsset> coarse = ModelWithLastLevel({0u, 1u, 2u});
    const std::unique_ptr<ModelAsset> other = ModelWithLastLevel({0u, 2u, 3u});
    const FarCombination both{{kBark, kLeaves}};
    const FarCombination first{{kBark, GUID{}}};
    EXPECT_NE(ComputeFarLevelChainHash(*coarse, both), ComputeFarLevelChainHash(*other, both));
    EXPECT_EQ(ComputeFarLevelChainHash(*coarse, both), ComputeFarLevelChainHash(*ModelWithLastLevel({0u, 1u, 2u}), both));
    EXPECT_NE(ComputeFarLevelChainHash(*coarse, both), ComputeFarLevelChainHash(*coarse, first));

    const FarFormLayout layout = SmallLayout();
    EXPECT_NE(
        ComputeFarConfigHash(layout, 0u, ComputeFarLevelChainHash(*coarse, both), kFarMatchLadder, FarLevelReference{}),
        ComputeFarConfigHash(layout, 0u, ComputeFarLevelChainHash(*other, both), kFarMatchLadder, FarLevelReference{}));
}

TEST(FarFormCache, TheMatchRecordRoundTripsThroughTheFile)
{
    TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("ge-far-cache"));
    FarFormFile written = SampleFile();
    written.Match = SampleMatch();
    const fs::path path = dir.Path() / "far.gefar";
    ASSERT_TRUE(WriteFarFormFile(path, written));

    FarFormFile read;
    ASSERT_EQ(ReadFarFormFile(path, written.Model, written.Combination, &written.Key, read), FarFormStatus::Hit);
    EXPECT_EQ(read.Match, written.Match);
    FarMatchRecord header;
    ASSERT_EQ(ReadFarFormHeader(path, written.Model, written.Combination, &written.Key, header), FarFormStatus::Hit);
    EXPECT_EQ(header, written.Match) << "the editor's hit test reads the record from the header";
}

// A file cut inside its match record, a record that claims more sizes than a record holds, and a record that names
// a direction outside the set are corrupt.
TEST(FarFormCache, ATruncatedMatchRecordIsCorrupt)
{
    TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("ge-far-cache"));
    FarFormFile written = SampleFile();
    written.Match = SampleMatch();
    const fs::path path = dir.Path() / "far.gefar";
    ASSERT_TRUE(WriteFarFormFile(path, written));
    std::ifstream in(path, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    // Magic, version, model, material count, two materials, four key rows, the layout: the record follows, with
    // five fields before its size count and 32 bytes per size.
    constexpr std::size_t kRecordOffset = 4 + 4 + 16 + 4 + 2 * 16 + 4 * 8 + 3 * 4 + 4 * 4;
    constexpr std::size_t kSizeCountOffset = kRecordOffset + 5 * 4;
    constexpr std::size_t kRecordEnd = kSizeCountOffset + 4 + 2 * 32;
    ASSERT_LT(kRecordEnd, bytes.size());

    const fs::path cut = dir.Path() / "cut.gefar";
    FarMatchRecord header;
    for (std::size_t length = kRecordOffset; length < kRecordEnd; ++length)
    {
        WriteBytes(cut, bytes.substr(0, length));
        EXPECT_EQ(ReadFarFormHeader(cut, written.Model, written.Combination, &written.Key, header),
                  FarFormStatus::Corrupt)
            << "a record cut at " << length;
    }
    FarFormFile read;
    std::string oversized = bytes;
    const uint32 tooMany = kFarMatchMaxSizes + 1u;
    std::memcpy(oversized.data() + kSizeCountOffset, &tooMany, sizeof(tooMany));
    WriteBytes(cut, oversized);
    EXPECT_EQ(ReadFarFormFile(cut, written.Model, written.Combination, &written.Key, read), FarFormStatus::Corrupt);
    std::string outside = bytes;
    const uint32 direction = kFarMatchDirectionCount;
    // The first size: its size, then M1 and the direction of M1.
    std::memcpy(outside.data() + kSizeCountOffset + 4 + 2 * 4, &direction, sizeof(direction));
    WriteBytes(cut, outside);
    EXPECT_EQ(ReadFarFormFile(cut, written.Model, written.Combination, &written.Key, read), FarFormStatus::Corrupt)
        << "a direction outside the set";
}

TEST(FarFormKey, AParseOptionChangesTheConfigAndNoParseOptionsLeavesItAsIs)
{
    const FarFormLayout layout = SmallLayout();
    EXPECT_NE(ComputeFarConfigHash(layout, 0u, 0u, kFarMatchLadder, FarLevelReference{}),
              ComputeFarConfigHash(layout, 0x55u, 0u, kFarMatchLadder, FarLevelReference{}));
    EXPECT_NE(ComputeFarConfigHash(layout, 0x55u, 0u, kFarMatchLadder, FarLevelReference{}),
              ComputeFarConfigHash(layout, 0x56u, 0u, kFarMatchLadder, FarLevelReference{}));
    FarFormLayout larger = layout;
    larger.FrameSize = 16;
    EXPECT_NE(ComputeFarConfigHash(layout, 0u, 0u, kFarMatchLadder, FarLevelReference{}),
              ComputeFarConfigHash(larger, 0u, 0u, kFarMatchLadder, FarLevelReference{}));
}

TEST(FarFormKey, TheSourceFollowsEveryAssetOnTheMaterialsClosureAndNoOther)
{
    // Leaves -> Graph -> Texture: the texture is reached through another asset.
    std::map<GUID, Vector<GUID>> graph{{kLeaves, {kGraph}}, {kGraph, {kTexture}}, {kUnrelated, {kOtherTexture}}};
    std::map<GUID, uint64> bytes{{kBark, 1u}, {kLeaves, 2u}, {kGraph, 3u}, {kTexture, 4u}, {kOtherTexture, 5u},
                                 {kUnrelated, 6u}};
    const Vector<GUID> materials{kBark, kLeaves};
    const uint64 base = SourceHash(graph, bytes, materials);

    std::map<GUID, uint64> textureEdited = bytes;
    textureEdited[kTexture] = 40u;
    EXPECT_NE(SourceHash(graph, textureEdited, materials), base) << "a texture's bytes behind another asset";

    std::map<GUID, Vector<GUID>> rebound = graph;
    rebound[kBark] = {kOtherTexture};
    EXPECT_NE(SourceHash(rebound, bytes, materials), base) << "a material that binds a new texture";

    std::map<GUID, uint64> unrelatedEdited = bytes;
    unrelatedEdited[kUnrelated] = 60u;
    unrelatedEdited[kOtherTexture] = 50u;
    EXPECT_EQ(SourceHash(graph, unrelatedEdited, materials), base) << "an asset no material reaches";
}

TEST(FarFormKey, ATextureOnTheModelsClosureChangesTheSource)
{
    // A glTF model names its external images as its own edges; its embedded materials are not files.
    const std::map<GUID, Vector<GUID>> graph{{kModel, {kTexture}}, {kLeaves, {kGraph}}};
    const std::map<GUID, uint64> bytes{{kBark, 1u}, {kLeaves, 2u}, {kGraph, 3u}, {kTexture, 4u}};
    const Vector<GUID> materials{kBark, kLeaves};
    const uint64 base = SourceHash(graph, bytes, materials);

    std::map<GUID, uint64> textureEdited = bytes;
    textureEdited[kTexture] = 40u;
    EXPECT_NE(SourceHash(graph, textureEdited, materials), base) << "an image the model's material reads";
}

TEST(FarFormKey, TheClosureVisitsEachAssetOnceThroughACycle)
{
    const std::map<GUID, Vector<GUID>> graph{{kLeaves, {kGraph}}, {kGraph, {kTexture, kLeaves}}, {kTexture, {kGraph}}};
    const Vector<GUID> roots{kLeaves};
    const Vector<GUID> closure = CollectFarDependencyClosure(roots, Edges(graph));
    ASSERT_EQ(closure.size(), 2u);
    EXPECT_NE(std::find(closure.begin(), closure.end(), kGraph), closure.end());
    EXPECT_NE(std::find(closure.begin(), closure.end(), kTexture), closure.end());
}

TEST(FarFormKey, TheMipChainStopsAtFourTexelsPerFrame)
{
    EXPECT_EQ(FarFormMipCount(128u), 6u); // 128, 64, 32, 16, 8, 4
    EXPECT_EQ(FarFormMipCount(4u), 1u);
    EXPECT_EQ(FarFormMipCount(96u), 0u) << "not a power of two";
}

namespace
{

// The indices of `triangles` triangles over the three vertices of LevelMesh.
Vector<uint32> Triangles(uint32 triangles)
{
    Vector<uint32> indices;
    for (uint32 triangle = 0; triangle < triangles; ++triangle)
        indices.insert(indices.end(), {0u, 1u, 2u});
    return indices;
}

// A submesh whose level k has levels[k] triangles; a level of 0 triangles is an empty level.
Mesh LevelMesh(std::initializer_list<uint32> levels)
{
    Mesh mesh;
    mesh.Vertices.resize(3);
    mesh.Vertices[1].Position[0] = 1.0f;
    mesh.Vertices[2].Position[1] = 1.0f;
    mesh.MaxBounds[0] = 1.0f;
    mesh.MaxBounds[1] = 1.0f;
    for (uint32 triangles : levels)
    {
        if (mesh.Indices.empty())
            mesh.Indices = Triangles(triangles);
        else
            mesh.ExtraLODs.push_back(Triangles(triangles));
    }
    return mesh;
}

FarFormSwitch SwitchOf(Vector<Mesh> meshes, const FarCombination& combination)
{
    ModelAsset model(kModel, "synthetic://tree.glb");
    model.SetMeshesForTest(std::move(meshes));
    return MeasureFarFormSwitch(model, combination);
}

} // namespace

// The switch counts what the GPU draws last: the coarsest level of each drawn submesh, once per node that places
// it. A submesh no part draws counts nothing.
TEST(FarFormSwitch, TheSwitchCountsTheCoarsestLevelOfEachDrawnSubmeshAtEachNode)
{
    Vector<Mesh> meshes;
    meshes.push_back(LevelMesh({300u, 100u, 40u}));
    meshes.push_back(LevelMesh({20u}));
    meshes.back().ExtraPlacements.resize(1);
    meshes.push_back(LevelMesh({500u, 250u}));
    const FarFormSwitch measured = SwitchOf(std::move(meshes), FarCombination{{kBark, kLeaves, GUID{}}});
    EXPECT_EQ(measured.Triangles, 40u + 2u * 20u);
}

// An empty level ends the chain that the GPU uploads, so the level before it is the coarsest.
TEST(FarFormSwitch, AnEmptyLevelEndsTheChainTheSwitchCounts)
{
    Vector<Mesh> meshes;
    meshes.push_back(LevelMesh({300u, 100u, 0u, 10u}));
    EXPECT_EQ(SwitchOf(std::move(meshes), FarCombination{{kBark}}).Triangles, 100u);
}

// No density need reaches a continuation level, so the budget that the switch stands for is measured at the last
// configured level: a chain that continues switches where the same chain without its continuation levels does.
TEST(FarFormSwitch, AContinuationLevelDoesNotMoveTheSwitch)
{
    Vector<Mesh> configured;
    configured.push_back(LevelMesh({15600u, 7800u, 3900u, 1560u}));
    const FarFormSwitch expected = SwitchOf(std::move(configured), FarCombination{{kBark}});

    Vector<Mesh> continued;
    continued.push_back(LevelMesh({15600u, 7800u, 3900u, 1560u, 624u, 250u}));
    continued.back().ContinuationLODCount = 2u;
    const FarFormSwitch measured = SwitchOf(std::move(continued), FarCombination{{kBark}});
    EXPECT_EQ(measured.Triangles, 1560u);
    EXPECT_EQ(measured.SizePx, expected.SizePx);
    EXPECT_EQ(measured.FrameSize, expected.FrameSize);
}

// The bench tree's coarsest level, 1,874 triangles, reaches the High tier's budget at 98 px and bakes 128 px views;
// a floor of 500 triangles switches at 50 px with 64 px views.
TEST(FarFormSwitch, TheFrameSizeIsTheNextPowerOfTwoAtTheSwitchSize)
{
    Vector<Mesh> bench;
    bench.push_back(LevelMesh({1874u}));
    const FarFormSwitch tree = SwitchOf(std::move(bench), FarCombination{{kBark}});
    EXPECT_NEAR(tree.SizePx, 97.7f, 0.05f);
    EXPECT_EQ(tree.FrameSize, 128u);

    Vector<Mesh> rock;
    rock.push_back(LevelMesh({500u}));
    const FarFormSwitch small = SwitchOf(std::move(rock), FarCombination{{kBark}});
    EXPECT_NEAR(small.SizePx, 50.5f, 0.05f);
    EXPECT_EQ(small.FrameSize, 64u);
}

TEST(FarFormSwitch, TheFrameSizeStaysFrom32To256Texels)
{
    Vector<Mesh> tiny;
    tiny.push_back(LevelMesh({1u}));
    EXPECT_EQ(SwitchOf(std::move(tiny), FarCombination{{kBark}}).FrameSize, kFarFormSmallestSwitchFrameSize);

    Vector<Mesh> dense;
    dense.push_back(LevelMesh({100000u}));
    const FarFormSwitch measured = SwitchOf(std::move(dense), FarCombination{{kBark}});
    EXPECT_GT(measured.SizePx, static_cast<float>(kFarFormLargestFrameSize));
    EXPECT_EQ(measured.FrameSize, kFarFormLargestFrameSize);
}

namespace
{

// Strips of a FrameCount x FrameCount grid where every frame shows a disc of `radius` samples (0 = an
// empty frame) and, when `barHalfWidth` is above 0, a vertical bar of that half width in samples at four fifths of the
// frame's width, with a flat normal facing the eye, mid depth and roughness.
struct Captures
{
    Vector<uint8> Color, NormalDepth, Surface;
};

Captures DiscStrip(const FarFormLayout& layout, float radius, float barHalfWidth = 0.0f)
{
    const uint32 side = layout.FrameSize * FarFormFinish::kSupersample;
    const uint32 width = layout.FrameCount * side;
    Captures captures;
    captures.Color.assign(static_cast<std::size_t>(width) * side * 4u, 0);
    captures.NormalDepth.assign(static_cast<std::size_t>(width) * side * 8u, 0);
    captures.Surface.assign(static_cast<std::size_t>(width) * side * 4u, 0);
    constexpr uint16_t minusOne = 0xBC00u; // -1.0 as a half float
    constexpr uint16_t half = 0x3800u; // 0.5 as a half float
    for (uint32 y = 0; y < side; ++y)
        for (uint32 x = 0; x < width; ++x)
        {
            const float dx = static_cast<float>(x % side) + 0.5f - static_cast<float>(side) * 0.5f;
            const float dy = static_cast<float>(y) + 0.5f - static_cast<float>(side) * 0.5f;
            const float barX = static_cast<float>(x % side) + 0.5f - static_cast<float>(side) * 0.8f;
            if (std::sqrt(dx * dx + dy * dy) >= radius && std::abs(barX) >= barHalfWidth)
                continue;
            const std::size_t sample = static_cast<std::size_t>(y) * width + x;
            captures.Color[sample * 4 + 0] = 60;
            captures.Color[sample * 4 + 1] = 140;
            captures.Color[sample * 4 + 2] = 40;
            captures.Color[sample * 4 + 3] = 255;
            std::memcpy(&captures.NormalDepth[sample * 8 + 4], &minusOne, 2); // z: toward the eye
            std::memcpy(&captures.NormalDepth[sample * 8 + 6], &half, 2);
            captures.Surface[sample * 4 + 0] = 200;
        }
    return captures;
}

bool FinishAll(const FarFormLayout& layout, float radius, FarFormMaps& maps, Vector<uint32>& empty, std::string& error,
               TextureCookWorkers* workers = nullptr, float barHalfWidth = 0.0f)
{
    FarFormFinish finish(layout);
    const Captures strip = DiscStrip(layout, radius, barHalfWidth);
    for (uint32 row = 0; row < layout.FrameCount; ++row)
        if (!finish.AddStrip(row, strip.Color, strip.NormalDepth, strip.Surface))
            return false;
    std::chrono::steady_clock::duration encodeTime{};
    return finish.Finish(workers, maps, empty, encodeTime, error);
}

// A layout whose level 0 atlas (512 texels, 16,384 blocks) holds 32 bands of the cook's default size, so a
// helper has bands to take while the calling thread encodes.
FarFormLayout WideLayout()
{
    FarFormLayout layout = SmallLayout();
    layout.FrameCount = 16;
    layout.FrameSize = 32;
    layout.MipCount = FarFormMipCount(layout.FrameSize);
    return layout;
}

} // namespace

TEST(FarFormFinish, TheSameCapturesFinishToTheSameBytes)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    const FarFormLayout layout = SmallLayout();
    FarFormMaps first, second;
    Vector<uint32> empty;
    std::string error;
    ASSERT_TRUE(FinishAll(layout, 6.0f, first, empty, error)) << error;
    ASSERT_TRUE(FinishAll(layout, 6.0f, second, empty, error)) << error;
    EXPECT_EQ(first.Map0, second.Map0);
    EXPECT_EQ(first.Map1, second.Map1);
    EXPECT_EQ(first.Map2, second.Map2);
    EXPECT_EQ(first.Map3, second.Map3);
    ASSERT_EQ(first.Map0.size(), layout.MipCount);
    EXPECT_EQ(first.Map0[0].size(), static_cast<std::size_t>(4u * 4u * 16u)) << "a 16-texel atlas is 4 x 4 blocks";
}

namespace
{

// The mean alpha of map 0's level `level`, over the whole atlas, in [0, 1].
double MeanMapZeroAlpha(const FarFormLayout& layout, const FarFormMaps& maps, uint32 level)
{
    const uint32 side = (layout.FrameCount * layout.FrameSize) >> level;
    std::vector<uint8> rgba;
    if (!DecodeBlockPayloadRGBA8(::GameEngine::TextureFormat::BC7, side, side, maps.Map0[level].data(),
                                 maps.Map0[level].size(), rgba))
        return -1.0;
    double sum = 0.0;
    for (std::size_t texel = 0; texel < static_cast<std::size_t>(side) * side; ++texel)
        sum += rgba[texel * 4u + 3u] / 255.0;
    return sum / (static_cast<double>(side) * side);
}

// The mean alpha of a coarser level may differ from the base level's covered share by this much: the resample
// filter, the 8-bit steps and the block encode.
constexpr double kMeanCoverageBound = 0.01;

} // namespace

// A far quad keeps a pixel when its coverage is above the pixel's threshold, uniform in [0, 1), so each level of map 0
// keeps the base level's mean coverage: the frames show a disc and a bar one texel wide, and the mean alpha of every
// level is the base level's within kMeanCoverageBound.
TEST(FarFormFinish, EachLevelOfMapZeroKeepsTheMeanCoverageOfTheBaseLevel)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    const FarFormLayout layout = WideLayout();
    FarFormMaps maps;
    Vector<uint32> empty;
    std::string error;
    ASSERT_TRUE(FinishAll(layout, 20.0f, maps, empty, error, nullptr, 1.0f)) << error;
    ASSERT_EQ(maps.Map0.size(), layout.MipCount);
    const double base = MeanMapZeroAlpha(layout, maps, 0u);
    ASSERT_GT(base, 0.0);
    for (uint32 level = 1; level < layout.MipCount; ++level)
    {
        const double mean = MeanMapZeroAlpha(layout, maps, level);
        RecordProperty(std::format("Level{}MeanMinusBase", level), std::format("{:+.4f}", mean - base));
        EXPECT_NEAR(mean, base, kMeanCoverageBound) << "level " << level << " of map 0 moves the mean coverage";
    }
    RecordProperty("BaseMean", std::format("{:.4f}", base));
}

// The finish hands its encode to the texture cook's workers: a helper takes a band (each helper band takes
// and gives back one texture slot of the gate, which the gate reports), and the maps are the one-thread maps.
TEST(FarFormFinish, TheEncodeRunsOnTheCookWorkersAndGivesTheOneThreadBytes)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    constexpr size_t kPoolWorkers = 8;
    // Each helper band takes and gives back one texture slot of the gate before the finish returns.
    std::atomic<uint32> helperBands{0};
    JobSystem::WorkStealingThreadPool pool(kPoolWorkers);
    auto gate = std::make_shared<AssetDecodeGate>(kPoolWorkers, 0, [&helperBands] { helperBands.fetch_add(1); });
    TextureCookWorkers workers(pool, gate);

    const FarFormLayout layout = WideLayout();
    FarFormMaps oneThread, spread;
    Vector<uint32> empty;
    std::string error;
    ASSERT_TRUE(FinishAll(layout, 20.0f, oneThread, empty, error)) << error;
    ASSERT_EQ(helperBands.load(), 0u) << "the one-thread finish took a gate slot";
    ASSERT_TRUE(FinishAll(layout, 20.0f, spread, empty, error, &workers)) << error;

    EXPECT_GT(helperBands.load(), 0u) << "no band of the finish's encode left the calling thread";
    EXPECT_EQ(spread.Map0, oneThread.Map0);
    EXPECT_EQ(spread.Map1, oneThread.Map1);
    EXPECT_EQ(spread.Map2, oneThread.Map2);
    EXPECT_EQ(spread.Map3, oneThread.Map3);
}

TEST(FarFormFinish, AModelThatDrawsNothingIsRefusedWithItsReason)
{
    const FarFormLayout layout = SmallLayout();
    FarFormMaps maps;
    Vector<uint32> empty;
    std::string error;
    EXPECT_FALSE(FinishAll(layout, 0.0f, maps, empty, error));
    EXPECT_NE(error.find("drew nothing"), std::string::npos) << error;
}

TEST(FarFormFinish, AnIncompleteBakeIsNotFinished)
{
    const FarFormLayout layout = SmallLayout();
    FarFormFinish finish(layout);
    const Captures strip = DiscStrip(layout, 6.0f);
    ASSERT_TRUE(finish.AddStrip(0, strip.Color, strip.NormalDepth, strip.Surface));
    EXPECT_FALSE(finish.IsComplete());
    EXPECT_FALSE(finish.AddStrip(0, std::span<const uint8>(strip.Color).first(4), strip.NormalDepth, strip.Surface))
        << "a capture of the wrong size";
    FarFormMaps maps;
    Vector<uint32> empty;
    std::chrono::steady_clock::duration encodeTime{};
    std::string error;
    EXPECT_FALSE(finish.Finish(nullptr, maps, empty, encodeTime, error));
}

namespace
{

// The largest tilt of a noisy sample's normal from the direction to the eye.
constexpr float kNoisyTiltRadians = 1.4f;
// The 8-bit steps that a BC4 or BC5 channel (occlusion, z of the mean normal, transmission) may move at a texel: half
// a level step of a full-range block, 255 / 14, plus rounding. The tests hold the BC7 x and y of the mean normal to
// it too, where it is a measured bound, not a derived one.
constexpr int kMapBoundSteps = 19;
// Each component of the stored mean normal may differ from the samples' mean by kMapBoundSteps steps of its signed
// encode, so its length may differ by sqrt(3) times that, rounded up.
constexpr int kMeanLengthBoundSteps = 33;

// Two frames of 32 texels: four levels, down to frames of 4 texels.
FarFormLayout NoisyLayout()
{
    FarFormLayout layout = SmallLayout();
    layout.FrameSize = 32;
    layout.MipCount = FarFormMipCount(layout.FrameSize);
    return layout;
}

// A uniform value in [0, 1) from `random`.
float UnitFrom(std::mt19937& random)
{
    return static_cast<float>(static_cast<double>(random()) / (static_cast<double>(std::mt19937::max()) + 1.0));
}

// Strips whose frames are fully covered. Each sample has a normal tilted from the eye by up to kNoisyTiltRadians in any
// azimuth, so the normals of a texel spread; an occlusion of 0 or 1, so the mean under any texel of any level is exact
// in float; and a transmission share in [0, 1], or 0 everywhere without `transmits`. The three do not correlate. The
// same seed gives the same strips.
Captures NoisyStrip(const FarFormLayout& layout, bool transmits = true)
{
    constexpr uint32 kSeed = 1234u;
    std::mt19937 random(kSeed);
    const uint32 side = layout.FrameSize * FarFormFinish::kSupersample;
    const uint32 width = layout.FrameCount * side;
    const std::size_t samples = static_cast<std::size_t>(width) * side;
    Captures captures;
    captures.Color.assign(samples * 4u, 255);
    captures.NormalDepth.assign(samples * 8u, 0);
    captures.Surface.assign(samples * 4u, 0);
    for (std::size_t sample = 0; sample < samples; ++sample)
    {
        const float tilt = UnitFrom(random) * kNoisyTiltRadians;
        const float azimuth = UnitFrom(random) * 2.0f * Mathematics::Pi;
        const uint16_t halves[4] = {Mathematics::FloatToHalf(std::sin(tilt) * std::cos(azimuth)),
                                    Mathematics::FloatToHalf(std::sin(tilt) * std::sin(azimuth)),
                                    Mathematics::FloatToHalf(-std::cos(tilt)), Mathematics::FloatToHalf(0.5f)};
        std::memcpy(&captures.NormalDepth[sample * 8u], halves, sizeof(halves));
        captures.Surface[sample * 4u + 0] = 200;
        captures.Surface[sample * 4u + 2] = UnitFrom(random) < 0.5f ? uint8(0) : uint8(255);
        const float share = UnitFrom(random);
        captures.Surface[sample * 4u + 3] = transmits ? static_cast<uint8>(std::lround(share * 255.0f)) : uint8(0);
    }
    return captures;
}

// The finish of `strip` in every row.
bool FinishNoisy(const FarFormLayout& layout, const Captures& strip, FarFormMaps& maps, std::string& error)
{
    FarFormFinish finish(layout);
    for (uint32 row = 0; row < layout.FrameCount; ++row)
        if (!finish.AddStrip(row, strip.Color, strip.NormalDepth, strip.Surface))
            return false;
    Vector<uint32> empty;
    std::chrono::steady_clock::duration encodeTime{};
    return finish.Finish(nullptr, maps, empty, encodeTime, error);
}

// What a texel of a level holds, computed from the samples under it, apart from the finish: every sample is kept,
// so each value is the plain mean over the texel's footprint of samples.
struct FootprintMeans
{
    float NormalLength = 0.0f;
    float Occlusion = 0.0f;
    float Transmission = 0.0f;
    /// The mean of the samples' unit normals in the frame's own axes (right, up, toward the eye), not normalized.
    Mathematics::Vector3 FrameMean;
};

// The means of texel (x, y) of frame `column` at level `level` in `strip`; each strip row shows the same frames.
FootprintMeans MeansUnder(const FarFormLayout& layout, const Captures& strip, uint32 column, uint32 level, uint32 x,
                          uint32 y)
{
    const uint32 side = layout.FrameSize * FarFormFinish::kSupersample;
    const uint32 width = layout.FrameCount * side;
    const uint32 footprint = FarFormFinish::kSupersample << level;
    Mathematics::Vector3 normal;
    double occlusion = 0.0, transmission = 0.0;
    for (uint32 sy = y * footprint; sy < (y + 1u) * footprint; ++sy)
        for (uint32 sx = column * side + x * footprint; sx < column * side + (x + 1u) * footprint; ++sx)
        {
            const std::size_t sample = static_cast<std::size_t>(sy) * width + sx;
            uint16_t halves[3] = {};
            std::memcpy(halves, &strip.NormalDepth[sample * 8u], sizeof(halves));
            normal = normal + Mathematics::Vector3(Mathematics::HalfToFloat(halves[0]), Mathematics::HalfToFloat(halves[1]),
                                                   Mathematics::HalfToFloat(halves[2]))
                                  .Normalize();
            occlusion += strip.Surface[sample * 4u + 2] / 255.0;
            transmission += strip.Surface[sample * 4u + 3] / 255.0;
        }
    const double count = static_cast<double>(footprint) * footprint;
    const Mathematics::Vector3 mean = normal * static_cast<float>(1.0 / count);
    // A capture's z points from the eye into the frame, so toward the eye is -z.
    return {mean.Length(), static_cast<float>(occlusion / count), static_cast<float>(transmission / count),
            Mathematics::Vector3(mean.x, mean.y, -mean.z)};
}

// A signed value in [-1, 1] from its 8-bit byte, 0.5 as zero.
float SignedOf(uint8 stored)
{
    return static_cast<float>(stored) / 127.5f - 1.0f;
}

// The stored mean normal of an atlas texel in the frame's own axes: x and y from map 1 R and G, z from map 2 G.
Mathematics::Vector3 StoredMean(const std::vector<uint8>& map1, const std::vector<uint8>& map2, std::size_t texel)
{
    return Mathematics::Vector3(SignedOf(map1[texel]), SignedOf(map1[texel + 1u]), SignedOf(map2[texel + 1u]));
}

// The steps of the signed 8-bit encode (2 / 255 each) between two values in [-1, 1].
int SignedStepsApart(float stored, float value)
{
    return static_cast<int>(std::lround(std::fabs(stored - value) * 127.5f));
}

// The 8-bit steps between a stored byte and a value in [0, 1].
int StepsApart(uint8 stored, float value)
{
    return static_cast<int>(std::lround(std::fabs(static_cast<float>(stored) - value * 255.0f)));
}

// The byte offset of texel (x, y) of frame (column, row) in an RGBA8 atlas level of frames of `frameSide` texels.
std::size_t AtlasTexel(const FarFormLayout& layout, uint32 frameSide, uint32 column, uint32 row, uint32 x, uint32 y)
{
    const uint32 side = layout.FrameCount * frameSide;
    return (static_cast<std::size_t>(row * frameSide + y) * side + column * frameSide + x) * 4u;
}

} // namespace

// The far form keeps, for each texel of each level, the mean occlusion (R of map 2) and the mean transmission share
// (R of map 3), each within kMapBoundSteps, and a stored mean normal whose length is the length Lm of the mean of the
// unit normals under it within kMeanLengthBoundSteps. The normals spread, so Lm falls below 1 and further at coarser
// levels.
TEST(FarFormFinish, TheMapsHoldTheOcclusionTheMeanNormalLengthAndTheTransmissionShareAtEachLevel)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    const FarFormLayout layout = NoisyLayout();
    const Captures strip = NoisyStrip(layout);
    FarFormMaps maps;
    std::string error;
    ASSERT_TRUE(FinishNoisy(layout, strip, maps, error)) << error;
    ASSERT_EQ(maps.Map2.size(), layout.MipCount) << "the finish wrote no map 2";
    ASSERT_EQ(maps.Map3.size(), layout.MipCount) << "the finish wrote no map 3 for leaves that let light through";
    for (uint32 level = 0; level < layout.MipCount; ++level)
    {
        const uint32 frameSide = layout.FrameSize >> level;
        const uint32 side = layout.FrameCount * frameSide;
        std::vector<uint8> normals, occlusionLength, share;
        ASSERT_TRUE(DecodeBlockPayloadRGBA8(TextureFormat::BC7, side, side, maps.Map1[level].data(),
                                            maps.Map1[level].size(), normals));
        ASSERT_TRUE(DecodeBlockPayloadRGBA8(TextureFormat::BC5, side, side, maps.Map2[level].data(),
                                            maps.Map2[level].size(), occlusionLength))
            << "level " << level << " of map 2 does not decode as BC5";
        ASSERT_TRUE(DecodeBlockPayloadRGBA8(TextureFormat::BC4, side, side, maps.Map3[level].data(),
                                            maps.Map3[level].size(), share))
            << "level " << level << " of map 3 does not decode as BC4";
        int worstOcclusion = 0, worstLength = 0, worstShare = 0;
        float lowestLength = 1.0f;
        for (uint32 row = 0; row < layout.FrameCount; ++row)
            for (uint32 column = 0; column < layout.FrameCount; ++column)
                for (uint32 y = 0; y < frameSide; ++y)
                    for (uint32 x = 0; x < frameSide; ++x)
                    {
                        const FootprintMeans expected = MeansUnder(layout, strip, column, level, x, y);
                        const std::size_t texel = AtlasTexel(layout, frameSide, column, row, x, y);
                        worstOcclusion =
                            std::max(worstOcclusion, StepsApart(occlusionLength[texel], expected.Occlusion));
                        worstLength = std::max(
                            worstLength, SignedStepsApart(StoredMean(normals, occlusionLength, texel).Length(),
                                                          expected.NormalLength));
                        worstShare = std::max(worstShare, StepsApart(share[texel], expected.Transmission));
                        lowestLength = std::min(lowestLength, expected.NormalLength);
                    }
        RecordProperty(std::format("Level{}OcclusionErrorSteps", level), worstOcclusion);
        RecordProperty(std::format("Level{}LengthErrorSteps", level), worstLength);
        RecordProperty(std::format("Level{}ShareErrorSteps", level), worstShare);
        RecordProperty(std::format("Level{}LowestLength", level), std::format("{:.3f}", lowestLength));
        EXPECT_LE(worstOcclusion, kMapBoundSteps) << "level " << level << " lost the occlusion";
        EXPECT_LE(worstLength, kMeanLengthBoundSteps) << "level " << level << " lost the mean normal length";
        EXPECT_LE(worstShare, kMapBoundSteps) << "level " << level << " lost the transmission share";
        EXPECT_LT(lowestLength, 0.9f) << "level " << level << " has normals that barely spread: the test checks too little";
    }
}

// A form whose materials let no light through stores no map 3: no all-zero map on disk or on the GPU.
TEST(FarFormFinish, AFormThatLetsNoLightThroughStoresNoMapThree)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    const FarFormLayout layout = NoisyLayout();
    FarFormMaps maps;
    std::string error;
    ASSERT_TRUE(FinishNoisy(layout, NoisyStrip(layout, false), maps, error)) << error;
    EXPECT_EQ(maps.Map2.size(), layout.MipCount);
    EXPECT_TRUE(maps.Map3.empty()) << "a form with no transmission stored map 3";
}

namespace
{

// The normals of the strongly spread strip, in the capture's axes (toward the eye is -z): four directions 70 degrees
// apart from the view axis, one in each sample of a texel. Frame 0 turns them toward the eye, frame 1 away from it,
// so the mean of frame 1's texels has z below 0 in the frame's axes.
Mathematics::Vector3 SpreadSampleNormal(uint32 sampleX, uint32 sampleY, bool away)
{
    constexpr float kAcross = 0.94f;
    constexpr float kAlong = 0.34f;
    const uint32 corner = (sampleX % 2u) + 2u * (sampleY % 2u);
    const float along = away ? kAlong : -kAlong;
    switch (corner)
    {
    case 0u: return Mathematics::Vector3(kAcross, 0.0f, along);
    case 1u: return Mathematics::Vector3(-kAcross, 0.0f, along);
    case 2u: return Mathematics::Vector3(0.0f, kAcross, along);
    default: return Mathematics::Vector3(0.0f, -kAcross, along);
    }
}

// Strips whose frames are fully covered, every texel with the four normals of SpreadSampleNormal under it.
Captures SpreadStrip(const FarFormLayout& layout)
{
    const uint32 side = layout.FrameSize * FarFormFinish::kSupersample;
    const uint32 width = layout.FrameCount * side;
    Captures captures;
    captures.Color.assign(static_cast<std::size_t>(width) * side * 4u, 255);
    captures.NormalDepth.assign(static_cast<std::size_t>(width) * side * 8u, 0);
    captures.Surface.assign(static_cast<std::size_t>(width) * side * 4u, 200);
    for (uint32 y = 0; y < side; ++y)
        for (uint32 x = 0; x < width; ++x)
        {
            const Mathematics::Vector3 normal = SpreadSampleNormal(x, y, x >= side).Normalize();
            const uint16_t halves[4] = {Mathematics::FloatToHalf(normal.x), Mathematics::FloatToHalf(normal.y),
                                        Mathematics::FloatToHalf(normal.z), Mathematics::FloatToHalf(0.5f)};
            std::memcpy(&captures.NormalDepth[(static_cast<std::size_t>(y) * width + x) * 8u], halves, sizeof(halves));
        }
    return captures;
}

} // namespace

// Each level stores the unnormalized mean of its samples' unit normals in the frame's axes, component by component
// within kMapBoundSteps of the signed encode, for texels whose normals differ by 140 degrees: an encoded direction
// with a separate length cannot hold that. The mean of frame 1, whose normals face away from the eye, keeps z below 0
// through the encode and the read.
TEST(FarFormFinish, AStoredLevelIsTheMeanOfItsSamplesNormalsAndKeepsTheSignOfZ)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    const FarFormLayout layout = NoisyLayout();
    const Captures strip = SpreadStrip(layout);
    FarFormMaps maps;
    std::string error;
    ASSERT_TRUE(FinishNoisy(layout, strip, maps, error)) << error;
    for (uint32 level = 0; level < layout.MipCount; ++level)
    {
        const uint32 frameSide = layout.FrameSize >> level;
        const uint32 side = layout.FrameCount * frameSide;
        std::vector<uint8> normals, occlusionMeanZ;
        ASSERT_TRUE(DecodeBlockPayloadRGBA8(TextureFormat::BC7, side, side, maps.Map1[level].data(),
                                            maps.Map1[level].size(), normals));
        ASSERT_TRUE(DecodeBlockPayloadRGBA8(TextureFormat::BC5, side, side, maps.Map2[level].data(),
                                            maps.Map2[level].size(), occlusionMeanZ));
        int worst = 0;
        uint32 signLost = 0;
        for (uint32 row = 0; row < layout.FrameCount; ++row)
            for (uint32 column = 0; column < layout.FrameCount; ++column)
                for (uint32 y = 0; y < frameSide; ++y)
                    for (uint32 x = 0; x < frameSide; ++x)
                    {
                        const Mathematics::Vector3 expected = MeansUnder(layout, strip, column, level, x, y).FrameMean;
                        const Mathematics::Vector3 stored =
                            StoredMean(normals, occlusionMeanZ, AtlasTexel(layout, frameSide, column, row, x, y));
                        worst = std::max({worst, SignedStepsApart(stored.x, expected.x),
                                          SignedStepsApart(stored.y, expected.y),
                                          SignedStepsApart(stored.z, expected.z)});
                        signLost += (stored.z < 0.0f) != (expected.z < 0.0f) ? 1u : 0u;
                    }
        RecordProperty(std::format("Level{}MeanErrorSteps", level), worst);
        EXPECT_LE(worst, kMapBoundSteps) << "level " << level << " does not store the mean of its samples' normals";
        EXPECT_EQ(signLost, 0u) << "level " << level << ": " << signLost << " texels lost the sign of z";
    }
}

// A covered disc whose normals all face the eye: every texel of every level, at the disc's edge and outside it where
// the bake fills in from the nearest covered texel, stores a mean normal of the covered texels' length (1) within
// kMeanLengthBoundSteps. A coarser level that mixed an uncovered texel's empty vector in would read as spread normals.
TEST(FarFormFinish, TheStoredMeanNormalKeepsItsLengthAtTheEdgeOfTheCoverage)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    const FarFormLayout layout = SmallLayout();
    FarFormMaps maps;
    Vector<uint32> empty;
    std::string error;
    ASSERT_TRUE(FinishAll(layout, 6.0f, maps, empty, error)) << error;
    for (uint32 level = 0; level < layout.MipCount; ++level)
    {
        const uint32 side = layout.FrameCount * (layout.FrameSize >> level);
        std::vector<uint8> normals, occlusionMeanZ;
        ASSERT_TRUE(DecodeBlockPayloadRGBA8(TextureFormat::BC7, side, side, maps.Map1[level].data(),
                                            maps.Map1[level].size(), normals));
        ASSERT_TRUE(DecodeBlockPayloadRGBA8(TextureFormat::BC5, side, side, maps.Map2[level].data(),
                                            maps.Map2[level].size(), occlusionMeanZ));
        int worst = 0;
        for (std::size_t texel = 0; texel < normals.size(); texel += 4u)
            worst = std::max(worst, SignedStepsApart(StoredMean(normals, occlusionMeanZ, texel).Length(), 1.0f));
        RecordProperty(std::format("Level{}LengthErrorSteps", level), worst);
        EXPECT_LE(worst, kMeanLengthBoundSteps)
            << "level " << level << " shortens the mean normal at the coverage's edge";
    }
}

TEST(FarFormFinish, ATexelJustOutsideTheCoverageHoldsItsNeighboursColor)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    const FarFormLayout layout = SmallLayout();
    FarFormMaps maps;
    Vector<uint32> empty;
    std::string error;
    ASSERT_TRUE(FinishAll(layout, 6.0f, maps, empty, error)) << error;
    const uint32 side = layout.FrameCount * layout.FrameSize;
    std::vector<uint8> rgba;
    ASSERT_TRUE(
        DecodeBlockPayloadRGBA8(TextureFormat::BC7, side, side, maps.Map0[0].data(), maps.Map0[0].size(), rgba));
    // Texel (0, 4) of frame (0, 0) lies outside the disc; texel (1, 4) beside it is covered.
    const std::size_t outside = (4u * side + 0u) * 4u;
    const std::size_t inside = (4u * side + 1u) * 4u;
    ASSERT_GE(rgba[inside + 3], 128u) << "the neighbour is not covered";
    EXPECT_LT(rgba[outside + 3], 128u) << "the texel outside the disc is covered";
    EXPECT_NEAR(rgba[outside + 1], rgba[inside + 1], 12) << "the uncovered texel does not hold its neighbour's color";
}
