// The files an asset decode reads besides its asset are read before the decode job starts, so the decode
// does not block a JobSystem worker on them (AssetDecodeInputFiles.h): a texture's cooked artifact and a
// glTF's external buffers and images, each by its load's steps on the read queue.
//
// The pipeline tests hold every pool worker once the last of those reads ends, then delete the file the decode
// needs. A decode that reads the disk finds the file gone (the texture recooks, the glTF is refused); a decode
// that takes what was read loads as if the file were still there.

#include <gtest/gtest.h>

#include "Assets/AssetDecodeInputFiles.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTasks.h"
#include "Assets/AuthoredLodImport.h"
#include "Assets/ModelAsset.h"
#include "Assets/RuntimeAssetMetadata.h"
#include "Assets/TextureAsset.h"
#include "Assets/TextureCook.h"
#include "AssetCore/SnapshotFingerprint.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileOpenRecorder.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/SharedFileRead.h"
#include "InPlaceFileRewrite.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/Vector3.h"
#include "PlayerCacheScope.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace GameEngine;
using GameEngine::Mathematics::Vector3;

namespace
{

constexpr auto kTimeout = std::chrono::seconds(20);
constexpr size_t kPoolWorkers = 2;
// U+05D0 U+05D1 U+05D2 U+05D3, four Hebrew letters, in UTF-8.
constexpr const char* kFolderOutsideTheCodePage = "\xD7\x90\xD7\x91\xD7\x92\xD7\x93";

void WriteBytes(const std::filesystem::path& path, const std::vector<uint8>& bytes)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

ByteBuffer ReadBytes(const std::filesystem::path& path)
{
    ByteBuffer bytes;
    EXPECT_TRUE(ReadFileBytesShared(path, bytes)) << path;
    return bytes;
}

// An uncompressed 32-bit top-left TGA. The cook resolves to Uncompressed with no GPU, and still
// runs, because mips are on by default.
std::vector<uint8> TestTga(uint32 size)
{
    std::vector<uint8> tga(18, 0);
    tga[2] = 2;
    tga[12] = static_cast<uint8>(size & 0xFF);
    tga[13] = static_cast<uint8>(size >> 8);
    tga[14] = static_cast<uint8>(size & 0xFF);
    tga[15] = static_cast<uint8>(size >> 8);
    tga[16] = 32;
    tga[17] = 0x20;
    for (uint32 y = 0; y < size; ++y)
        for (uint32 x = 0; x < size; ++x)
            tga.insert(tga.end(), {static_cast<uint8>(x), static_cast<uint8>(y), static_cast<uint8>(x ^ y), 255});
    return tga;
}

// One triangle's positions, the external buffer TriangleGltf names.
std::vector<uint8> TriangleBuffer()
{
    const std::array<Vector3, 3> positions = {Vector3(0.0f, 0.0f, 0.0f), Vector3(1.0f, 0.0f, 0.0f),
                                              Vector3(0.0f, 1.0f, 0.0f)};
    std::vector<uint8> buffer(sizeof(positions));
    std::memcpy(buffer.data(), positions.data(), buffer.size());
    return buffer;
}

// A .gltf whose one mesh is the triangle in the external buffer `bin`; `images` adds top-level
// members and `primitive` members of its primitive.
std::string TriangleGltf(const std::string& bin, const std::string& images = {}, const std::string& primitive = {})
{
    return R"({
  "asset": {"version": "2.0"},
  "buffers": [{"uri": ")" + bin + R"(", "byteLength": 36}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 0]}],)" + images + R"(
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0})" + primitive + R"(}]}],
  "nodes": [{"mesh": 0}],
  "scenes": [{"nodes": [0]}],
  "scene": 0
})";
}

class AssetDecodeInputReadTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Root = TestUtils::MakeUniqueTempDirectory("asset_decode_input_read");
        m_Project = m_Root / "Project";
        std::filesystem::create_directories(m_Project);
    }

    void TearDown() override
    {
        TextureAsset::SetGpuTranscodeTarget(m_PreviousTranscodeTarget);
        ReleaseWorkers();
        if (m_Manager)
            m_Manager->Shutdown();
        m_Manager.reset();
        m_ReadQueue.reset();
        if (m_JobSystem)
            m_JobSystem->Shutdown();
        m_JobSystem.reset();
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
    }

    // Files written first, so the startup scan registers them.
    void StartManager()
    {
        m_JobSystem = std::make_unique<JobSystem::WorkStealingThreadPool>(kPoolWorkers);
        m_ReadQueue = std::make_unique<FileSystem::FileReadQueue>(*m_JobSystem);
        m_Manager = std::make_unique<AssetManager>();
        // The db file and cache root give the registry a derived-cache root to cook into.
        ASSERT_TRUE(m_Manager->Initialize(m_Project, m_ReadQueue.get(), m_Project / "AssetDatabase.assetdb",
                                          m_Project / ".Cache" / "AssetDatabase"));
        m_Manager->WaitForStartupScan();
    }

    // Shuts the project down, which writes the registry's snapshot, and opens it again.
    void RestartManager()
    {
        m_Manager->Shutdown();
        m_Manager.reset();
        m_ReadQueue.reset();
        m_JobSystem->Shutdown();
        m_JobSystem.reset();
        StartManager();
    }

    AssetMetadata Metadata(const std::filesystem::path& path) const
    {
        AssetMetadata metadata;
        EXPECT_TRUE(m_Manager->GetRegistry().TryGetAssetMetadata(path, metadata)) << path;
        return metadata;
    }

    std::vector<std::filesystem::path> CookedArtifacts() const
    {
        std::vector<std::filesystem::path> artifacts;
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator it(m_Project, ec), end; !ec && it != end; it.increment(ec))
        {
            if (it->is_regular_file(ec) && it->path().extension() == ".ktx2")
                artifacts.push_back(it->path());
        }
        return artifacts;
    }

    // Occupies every pool worker, so a load's decode job queues after its reads.
    void HoldWorkers()
    {
        for (size_t worker = 0; worker < kPoolWorkers; ++worker)
            m_JobSystem->Submit([this] {
                m_Held.fetch_add(1);
                m_Release.wait();
            });
        const auto deadline = std::chrono::steady_clock::now() + kTimeout;
        while (m_Held.load() < kPoolWorkers && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ASSERT_EQ(m_Held.load(), kPoolWorkers);
    }

    void ReleaseWorkers()
    {
        if (!m_Released.exchange(true))
            m_ReleasePromise.set_value();
    }

    // Holds every pool worker once a read of `path` ends: a load's steps run on the pool, so the step
    // after that batch, then its decode, wait for ReleaseWorkers. The future is ready when the workers are held.
    std::future<void> HoldWorkersAfterAReadOf(std::filesystem::path path)
    {
        auto held = std::make_shared<std::promise<void>>();
        std::future<void> heldFuture = held->get_future();
        auto armed = std::make_shared<std::atomic<bool>>(true);
        m_ReadQueue->SetAfterReadHookForTests(
            [this, path = std::move(path), held, armed](const FileSystem::FileRead& read, const FileSystem::FileReadResult&)
            {
                if (*read.Path != path || !armed->exchange(false))
                    return;
                HoldWorkers();
                held->set_value();
            });
        return heldFuture;
    }

    // True once a job is queued on the held pool: the step after the held read.
    bool AwaitQueuedDecode() const
    {
        const auto deadline = std::chrono::steady_clock::now() + kTimeout;
        while (m_JobSystem->GetBackgroundQueuedForTests() == 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return m_JobSystem->GetBackgroundQueuedForTests() > 0;
    }

    // A load in flight: the handle keeps it requested, the future resolves with the asset (null
    // when the load failed).
    struct PendingLoad
    {
        AssetLoadHandle Handle;
        std::future<SharedPtr<Asset>> Loaded;
    };

    // Starts the load and returns, so the test thread can act while the decode is queued.
    PendingLoad StartLoad(const GUID& guid)
    {
        auto result = std::make_shared<std::promise<SharedPtr<Asset>>>();
        PendingLoad load{{}, result->get_future()};
        load.Handle = m_Manager->LoadAsset(guid, [result](Result<SharedPtr<Asset>, AssetError> loadResult) {
            result->set_value(loadResult.IsOk() ? loadResult.Value() : SharedPtr<Asset>{});
        });
        return load;
    }

    SharedPtr<Asset> Load(const GUID& guid)
    {
        PendingLoad load = StartLoad(guid);
        return load.Loaded.wait_for(kTimeout) == std::future_status::ready ? load.Loaded.get() : SharedPtr<Asset>{};
    }

    // A load and the opens of its source file and of cooked artifacts while it ran.
    struct CountedLoad
    {
        SharedPtr<Asset> Loaded;
        uint64 SourceOpens = 0;
        uint64 ArtifactOpens = 0;
    };

    // The source is matched by its file name, because the recorder keeps the path the reader opened.
    CountedLoad LoadCountingOpens(const GUID& guid, const std::filesystem::path& source)
    {
        FileOpenRecorder::Start();
        CountedLoad load;
        load.Loaded = Load(guid);
        for (const RecordedFileOpen& open : FileOpenRecorder::Stop())
        {
            const std::filesystem::path opened = PathFromUtf8(open.Path);
            if (opened.filename() == source.filename())
                load.SourceOpens += open.Opens;
            else if (opened.extension() == ".ktx2")
                load.ArtifactOpens += open.Opens;
        }
        return load;
    }

    // Unloads the asset, so its next load reads again.
    void Unload(const GUID& guid)
    {
        m_Manager->UnloadAsset(guid);
        ASSERT_FALSE(m_Manager->IsAssetLoaded(guid));
    }

    bool ProjectHasCache() const { return m_Manager->GetRegistry().ProjectSourcePinned()->Cache != nullptr; }

    // A normal map on a BC device: its cook writes a BC5 artifact and the artifact's normal-variance companion.
    AssetMetadata StartNormalMap(const std::filesystem::path& source)
    {
        WriteBytes(source, TestTga(64));
        StartManager();
        EXPECT_TRUE(m_Manager->GetRegistry().SetMetaValue(source, kTextureUsageMetaKey, "normal"));
        TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
        return Metadata(source);
    }

    TextureGpuTranscodeTarget m_PreviousTranscodeTarget = TextureAsset::GetGpuTranscodeTarget();
    std::filesystem::path m_Root;
    std::filesystem::path m_Project;
    std::unique_ptr<JobSystem::WorkStealingThreadPool> m_JobSystem;
    std::unique_ptr<FileSystem::FileReadQueue> m_ReadQueue;
    std::unique_ptr<AssetManager> m_Manager;
    std::atomic<size_t> m_Held{0};
    std::atomic<bool> m_Released{false};
    std::promise<void> m_ReleasePromise;
    std::shared_future<void> m_Release = m_ReleasePromise.get_future().share();
};

void ExpectSameTexture(const SharedPtr<Asset>& actual, const SharedPtr<Asset>& expected)
{
    const auto* actualTexture = dynamic_cast<const TextureAsset*>(actual.get());
    const auto* expectedTexture = dynamic_cast<const TextureAsset*>(expected.get());
    ASSERT_NE(actualTexture, nullptr);
    ASSERT_NE(expectedTexture, nullptr);
    EXPECT_EQ(actualTexture->GetWidth(), expectedTexture->GetWidth());
    EXPECT_EQ(actualTexture->GetFormat(), expectedTexture->GetFormat());
    EXPECT_EQ(actualTexture->GetMipChain().size(), expectedTexture->GetMipChain().size());
    ASSERT_EQ(actualTexture->GetDataSize(), expectedTexture->GetDataSize());
    EXPECT_EQ(std::memcmp(actualTexture->GetPixelData(), expectedTexture->GetPixelData(),
                          static_cast<size_t>(actualTexture->GetDataSize())),
              0);
}

void ExpectSameModel(const ModelAsset& actual, const ModelAsset& expected)
{
    ASSERT_EQ(actual.GetMeshes().size(), expected.GetMeshes().size());
    for (size_t meshIndex = 0; meshIndex < actual.GetMeshes().size(); ++meshIndex)
    {
        const Mesh& actualMesh = actual.GetMeshes()[meshIndex];
        const Mesh& expectedMesh = expected.GetMeshes()[meshIndex];
        EXPECT_EQ(actualMesh.Indices, expectedMesh.Indices);
        ASSERT_EQ(actualMesh.Vertices.size(), expectedMesh.Vertices.size());
        EXPECT_EQ(std::memcmp(actualMesh.Vertices.data(), expectedMesh.Vertices.data(),
                              actualMesh.Vertices.size() * sizeof(Vertex)),
                  0);
    }
    ASSERT_EQ(actual.GetEmbeddedImages().size(), expected.GetEmbeddedImages().size());
    for (size_t imageIndex = 0; imageIndex < actual.GetEmbeddedImages().size(); ++imageIndex)
    {
        EXPECT_TRUE(std::ranges::equal(actual.GetEmbeddedImages()[imageIndex].Data,
                                       expected.GetEmbeddedImages()[imageIndex].Data));
        EXPECT_EQ(actual.GetEmbeddedImages()[imageIndex].MimeType, expected.GetEmbeddedImages()[imageIndex].MimeType);
    }
}

TEST_F(AssetDecodeInputReadTest, ColdTextureLoadCooksTheTextureADirectDecodeAdopts)
{
    const auto source = m_Project / "cold.tga";
    WriteBytes(source, TestTga(64));
    StartManager();
    const AssetMetadata metadata = Metadata(source);
    ASSERT_TRUE(CookedArtifacts().empty());

    const SharedPtr<Asset> loaded = Load(metadata.Guid);
    ASSERT_EQ(CookedArtifacts().size(), 1u) << "the pipeline load did not cook";
    const SharedPtr<Asset> direct = DecodeAssetPayload(*m_Manager, metadata.Guid, metadata, ReadBytes(source));
    ExpectSameTexture(loaded, direct);
    ASSERT_NE(dynamic_cast<const TextureAsset*>(loaded.get()), nullptr);
    EXPECT_GT(dynamic_cast<const TextureAsset*>(loaded.get())->GetMipChain().size(), 1u) << "the load raw-decoded";
}

TEST_F(AssetDecodeInputReadTest, TextureDecodeAdoptsTheArtifactReadBeforeIt)
{
    const auto source = m_Project / "warm.tga";
    WriteBytes(source, TestTga(64));
    StartManager();
    const AssetMetadata metadata = Metadata(source);
    // Outside the pipeline the decode reads the disk: the first cooks, the second adopts.
    ASSERT_NE(DecodeAssetPayload(*m_Manager, metadata.Guid, metadata, ReadBytes(source)), nullptr);
    const std::vector<std::filesystem::path> artifacts = CookedArtifacts();
    ASSERT_EQ(artifacts.size(), 1u);
    const SharedPtr<Asset> direct = DecodeAssetPayload(*m_Manager, metadata.Guid, metadata, ReadBytes(source));

    std::future<void> held = HoldWorkersAfterAReadOf(artifacts.front());
    PendingLoad load = StartLoad(metadata.Guid);
    ASSERT_EQ(held.wait_for(kTimeout), std::future_status::ready) << "no read of the artifact ended";
    ASSERT_TRUE(AwaitQueuedDecode());
    std::filesystem::remove(artifacts.front());
    ReleaseWorkers();

    ASSERT_EQ(load.Loaded.wait_for(kTimeout), std::future_status::ready);
    const SharedPtr<Asset> loaded = load.Loaded.get();
    EXPECT_TRUE(CookedArtifacts().empty()) << "the decode read the deleted artifact from disk and cooked again";
    ExpectSameTexture(loaded, direct);
}

// On the next open a cook hit takes its key from the registry's memo and reads no source byte: new bytes
// that keep the size, the write time and the file id are not read, so the load adopts the first artifact.
// The first session of a new project has no fingerprint cache, so only the second keeps the hash for the next open.
TEST_F(AssetDecodeInputReadTest, ACookHitOnTheNextOpenReadsNoSourceByte)
{
    const auto source = m_Project / "kept.tga";
    WriteBytes(source, TestTga(64));
    StartManager();
    RestartManager();
    const AssetMetadata metadata = Metadata(source);
    std::vector<uint8> firstPixels;
    {
        const SharedPtr<Asset> firstAsset = Load(metadata.Guid);
        const auto* first = dynamic_cast<const TextureAsset*>(firstAsset.get());
        ASSERT_NE(first, nullptr);
        firstPixels.assign(first->GetPixelData(), first->GetPixelData() + static_cast<size_t>(first->GetDataSize()));
    }
    const std::vector<std::filesystem::path> firstArtifacts = CookedArtifacts();
    ASSERT_EQ(firstArtifacts.size(), 1u);
    RestartManager();

    std::vector<uint8> otherPixels = TestTga(64);
    for (size_t i = 18; i < otherPixels.size(); i += 4)
        otherPixels[i] = static_cast<uint8>(~otherPixels[i]);
    TestUtils::RewriteKeepingSizeTimeAndId(source, otherPixels);
    const SharedPtr<Asset> second = Load(metadata.Guid);
    EXPECT_EQ(CookedArtifacts(), firstArtifacts) << "the hit read the source and cooked its new bytes";
    const auto* secondTexture = dynamic_cast<const TextureAsset*>(second.get());
    ASSERT_NE(secondTexture, nullptr);
    EXPECT_TRUE(std::ranges::equal(std::span(secondTexture->GetPixelData(), static_cast<size_t>(secondTexture->GetDataSize())), firstPixels));
}

// A cook hit on a source that got a new identity with the same bytes: the load's steps read its digest and
// the fingerprint's samples on the read queue (a step that reaches the disk asserts), adopt the artifact,
// and record the source's new facts with the fingerprint the scan takes. 256 KiB and more: five samples.
TEST_F(AssetDecodeInputReadTest, ACookHitOnAFileWithANewIdentityReadsOnlyOnTheChannel)
{
    const auto source = m_Project / "moved.tga";
    const std::vector<uint8> pixels = TestTga(256);
    ASSERT_GT(pixels.size(), static_cast<size_t>(AssetCore::SnapshotFingerprint::kScanPrefixFormMaxFileBytes));
    WriteBytes(source, pixels);
    StartManager();
    RestartManager();
    const AssetMetadata metadata = Metadata(source);
    ASSERT_NE(Load(metadata.Guid), nullptr);
    const std::vector<std::filesystem::path> artifacts = CookedArtifacts();
    ASSERT_EQ(artifacts.size(), 1u);
    const auto cookedAt = std::filesystem::last_write_time(artifacts.front());
    RestartManager();

    const auto copy = m_Project / "moved.tga.copy";
    std::filesystem::copy_file(source, copy);
    std::filesystem::remove(source);
    std::filesystem::rename(copy, source);
    const std::optional<FileSystem::FileFacts> facts = FileSystem::ReadFileFacts(source);
    ASSERT_TRUE(facts.has_value());
    ASSERT_NE(Load(metadata.Guid), nullptr);

    EXPECT_EQ(CookedArtifacts(), artifacts);
    EXPECT_EQ(std::filesystem::last_write_time(artifacts.front()), cookedAt) << "the load cooked again";
    const auto record = m_Manager->GetRegistry().FindWholeFileRecord(source);
    ASSERT_TRUE(record.has_value());
    EXPECT_EQ(record->Facts, *facts) << "the new facts were not recorded";
    EXPECT_EQ(record->WholeFileHash, ComputeTextureCookSourceHash(pixels.data(), pixels.size()));
    EXPECT_EQ(record->Fingerprint,
              AssetCore::SnapshotFingerprint::ReadHash(source, facts->Size,
                                                       AssetCore::SnapshotFingerprint::kScanPrefixFormMaxFileBytes))
        << "the steps' fingerprint is not the scan's";
}

// A texture registered under no source root: its meta values are known only through the disk (the link walk),
// so its steps read the payload with no plan, and the decode, outside the step's no-file mark, resolves one.
TEST_F(AssetDecodeInputReadTest, ATextureUnderNoSourceRootLoadsWithoutAStepThatReachesTheDisk)
{
    const auto source = m_Root / "outside.tga";
    WriteBytes(source, TestTga(64));
    StartManager();
    ASSERT_TRUE(m_Manager->GetRegistry().RegisterAsset(source));
    const AssetMetadata metadata = Metadata(source);

    const SharedPtr<Asset> loaded = Load(metadata.Guid);
    ASSERT_NE(dynamic_cast<const TextureAsset*>(loaded.get()), nullptr) << "the load failed";
    EXPECT_TRUE(CookedArtifacts().empty());
}

// A texture under no source root that the project owns (RegisterAsset with its alias) cooks into the project's
// cache. Its steps hand no plan, so its decode resolves one and reads the artifact from the disk: the second load
// adopts what the first cooked.
TEST_F(AssetDecodeInputReadTest, ATextureUnderNoSourceRootThatTheProjectOwnsCooksOnce)
{
    const auto source = m_Root / "owned.tga";
    WriteBytes(source, TestTga(64));
    StartManager();
    ASSERT_TRUE(m_Manager->GetRegistry().RegisterAsset(source, kAssetSourceAliasProject));
    const AssetMetadata metadata = Metadata(source);
    ASSERT_NE(Load(metadata.Guid), nullptr) << "the first load failed";
    const std::vector<std::filesystem::path> artifacts = CookedArtifacts();
    ASSERT_EQ(artifacts.size(), 1u) << "the first load did not cook into the project's cache";
    const auto cookedAt = std::filesystem::last_write_time(artifacts.front());
    Unload(metadata.Guid);

    ASSERT_NE(Load(metadata.Guid), nullptr) << "the second load failed";
    EXPECT_EQ(CookedArtifacts(), artifacts);
    EXPECT_EQ(std::filesystem::last_write_time(artifacts.front()), cookedAt) << "the second load cooked again";
}

// A run's file-open list (FileOpenRecorder) holds the files a cook hit opened: its artifact, whole. The source,
// whose facts are unchanged, is not opened, so it is not listed.
TEST_F(AssetDecodeInputReadTest, ACookHitListsTheArtifactItOpenedAndNotItsUnchangedSource)
{
    const auto source = m_Project / "listed.tga";
    WriteBytes(source, TestTga(64));
    StartManager();
    RestartManager();
    const AssetMetadata metadata = Metadata(source);
    ASSERT_NE(Load(metadata.Guid), nullptr);
    const std::vector<std::filesystem::path> artifacts = CookedArtifacts();
    ASSERT_EQ(artifacts.size(), 1u);
    RestartManager();

    FileOpenRecorder::Start();
    const SharedPtr<Asset> hit = Load(metadata.Guid);
    const std::vector<RecordedFileOpen> opened = FileOpenRecorder::Stop();
    ASSERT_NE(hit, nullptr);
    const auto listed = [&opened](const std::filesystem::path& path)
    {
        return std::ranges::find_if(opened, [&path](const RecordedFileOpen& file)
                                    { return PathFromUtf8(file.Path).lexically_normal() == path.lexically_normal(); });
    };
    const auto artifact = listed(artifacts.front());
    ASSERT_NE(artifact, opened.end()) << "the artifact the hit read is not listed";
    EXPECT_EQ(artifact->BytesRead, std::filesystem::file_size(artifacts.front()));
    // By its name: the list may spell the source's folder as the disk does.
    EXPECT_TRUE(std::ranges::none_of(opened, [&source](const RecordedFileOpen& file)
                                     { return PathFromUtf8(file.Path).filename() == source.filename(); }))
        << "the unchanged source is listed, so the hit opened it";
}

// A texture whose recorded hash is stale (new bytes that keep the size, the write time and the file id) and
// whose artifact is gone: its steps read the digest's facts, the artifacts of the recorded key, the source,
// then the artifacts of the source's own key, four batches, and the decode cooks under the new key.
TEST_F(AssetDecodeInputReadTest, ATextureMissWhoseKeyChangedLoadsInFourBatches)
{
    const auto source = m_Project / "rekeyed.tga";
    WriteBytes(source, TestTga(64));
    StartManager();
    RestartManager();
    const AssetMetadata metadata = Metadata(source);
    ASSERT_NE(Load(metadata.Guid), nullptr);
    const std::vector<std::filesystem::path> firstArtifacts = CookedArtifacts();
    ASSERT_EQ(firstArtifacts.size(), 1u);
    std::filesystem::remove(firstArtifacts.front());
    RestartManager();

    std::vector<uint8> otherPixels = TestTga(64);
    for (size_t i = 18; i < otherPixels.size(); i += 4)
        otherPixels[i] = static_cast<uint8>(~otherPixels[i]);
    TestUtils::RewriteKeepingSizeTimeAndId(source, otherPixels);
    ASSERT_NE(Load(metadata.Guid), nullptr) << "the load failed";
    const std::vector<std::filesystem::path> artifacts = CookedArtifacts();
    ASSERT_EQ(artifacts.size(), 1u) << "the load did not cook";
    EXPECT_NE(artifacts.front(), firstArtifacts.front()) << "the cook kept the stale key";
}

// The two ways an application opens a project: the Editor sets the fingerprint cache factory, a Player does not.
enum class ProjectCache
{
    Editor,
    Player,
};

std::string ProjectCacheName(const ::testing::TestParamInfo<ProjectCache>& info)
{
    return info.param == ProjectCache::Editor ? "Editor" : "Player";
}

class AssetDecodeInputReadCacheTest : public AssetDecodeInputReadTest, public ::testing::WithParamInterface<ProjectCache>
{
  protected:
    void SetUp() override
    {
        AssetDecodeInputReadTest::SetUp();
        if (GetParam() == ProjectCache::Player)
            m_PlayerCache.emplace();
    }

    // Opens the project twice: the Editor's cache opens only when the database exists at the mount.
    void OpenProject()
    {
        StartManager();
        RestartManager();
        ASSERT_EQ(ProjectHasCache(), GetParam() == ProjectCache::Editor);
    }

    std::optional<PlayerCacheScope> m_PlayerCache;
};

// A session digests the source of a cooked texture at most once: the load that cooks digests it, and each later
// load opens only the cooked texture. The session of a Player keeps no snapshot at shutdown.
TEST_P(AssetDecodeInputReadCacheTest, ALoadOfACookedTextureOpensNoSourceAfterTheCook)
{
    const auto source = m_Project / "digested.tga";
    WriteBytes(source, TestTga(64));
    OpenProject();
    const GUID guid = Metadata(source).Guid;

    const CountedLoad cook = LoadCountingOpens(guid, source);
    ASSERT_NE(cook.Loaded, nullptr);
    ASSERT_EQ(CookedArtifacts().size(), 1u);
    RecordProperty("CookLoadSourceOpens", static_cast<int>(cook.SourceOpens));
    // One digest of the source and one read of the bytes the cook decodes.
    EXPECT_LE(cook.SourceOpens, 2u);

    for (const char* name : {"FirstHitSourceOpens", "SecondHitSourceOpens"})
    {
        Unload(guid);
        const CountedLoad hit = LoadCountingOpens(guid, source);
        RecordProperty(name, static_cast<int>(hit.SourceOpens));
        ASSERT_NE(hit.Loaded, nullptr);
        EXPECT_EQ(hit.ArtifactOpens, 1u) << name << ": the load did not read the cooked texture";
        EXPECT_EQ(hit.SourceOpens, 0u) << name << ": the load digested the source again";
    }
    EXPECT_EQ(CookedArtifacts().size(), 1u);

    m_Manager->Shutdown();
    m_Manager.reset();
    bool snapshotWritten = false;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(m_Project, ec), end; !ec && it != end; it.increment(ec))
        snapshotWritten |= it->path().filename() == "watcher.snapshot.bin";
    EXPECT_EQ(snapshotWritten, GetParam() == ProjectCache::Editor);
}

// The record of a source holds only while the file keeps its size, write time and id: a source that changed
// after a load is digested again and cooks again, and the registry keeps one record for it.
TEST_P(AssetDecodeInputReadCacheTest, ASourceThatChangedAfterALoadCooksAgain)
{
    const auto source = m_Project / "changed.tga";
    WriteBytes(source, TestTga(64));
    OpenProject();
    const GUID guid = Metadata(source).Guid;
    ASSERT_NE(LoadCountingOpens(guid, source).Loaded, nullptr);
    ASSERT_EQ(CookedArtifacts().size(), 1u);
    const size_t records = m_Manager->GetRegistry().GetSnapshotRecordCount("project");
    if (GetParam() == ProjectCache::Player)
        EXPECT_EQ(records, 1u) << "the Player session kept no record of the source";

    for (const uint32 size : {32u, 16u})
    {
        Unload(guid);
        WriteBytes(source, TestTga(size));
        const CountedLoad changed = LoadCountingOpens(guid, source);
        const auto* texture = dynamic_cast<const TextureAsset*>(changed.Loaded.get());
        ASSERT_NE(texture, nullptr);
        EXPECT_EQ(texture->GetWidth(), size) << "the load adopted the artifact of the old bytes";
        EXPECT_GT(changed.SourceOpens, 0u);
    }
    EXPECT_EQ(m_Manager->GetRegistry().GetSnapshotRecordCount("project"), records);
    if (GetParam() == ProjectCache::Player)
        EXPECT_TRUE(m_Manager->GetRegistry().ProjectSourcePinned()->RefreshedFingerprintRows.empty())
            << "a source without a cache queued a row that nothing writes";
}

INSTANTIATE_TEST_SUITE_P(ProjectCaches, AssetDecodeInputReadCacheTest,
                         ::testing::Values(ProjectCache::Editor, ProjectCache::Player), ProjectCacheName);

// A Player that opens a project after an Editor session takes the whole-file hashes the Editor kept in its
// snapshot, so its first load of a cooked texture opens no source.
TEST_F(AssetDecodeInputReadTest, APlayerAfterAnEditorSessionLoadsACookedTextureWithoutItsSource)
{
    const auto source = m_Project / "editor_cooked.tga";
    WriteBytes(source, TestTga(64));
    StartManager();
    RestartManager();
    ASSERT_TRUE(ProjectHasCache());
    const GUID guid = Metadata(source).Guid;
    ASSERT_NE(LoadCountingOpens(guid, source).Loaded, nullptr);
    ASSERT_EQ(CookedArtifacts().size(), 1u);

    const PlayerCacheScope player;
    RestartManager();
    ASSERT_FALSE(ProjectHasCache());
    const CountedLoad hit = LoadCountingOpens(guid, source);
    ASSERT_NE(hit.Loaded, nullptr);
    EXPECT_EQ(hit.ArtifactOpens, 1u);
    EXPECT_EQ(hit.SourceOpens, 0u);
}

// A texture whose read sees the GPU transcode target RGBA32 and whose decode sees BC7: BC7 is viable
// only for the decode, but the decode takes the cook plan its reader resolved, so it adopts the
// uncompressed artifact the reader read and cooks nothing.
TEST_F(AssetDecodeInputReadTest, TextureDecodeTakesTheCookPlanItsReaderResolved)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "No BC encoder is compiled in, so no plan here names a BC7 artifact";
    const auto source = m_Project / "planned.tga";
    WriteBytes(source, TestTga(64));
    StartManager();
    ASSERT_TRUE(m_Manager->GetRegistry().SetMetaValue(source, kTextureCompressionMetaKey, "bc7"));
    const AssetMetadata metadata = Metadata(source);
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::RGBA32);
    // Outside the pipeline the decode resolves its own plan: under RGBA32 it cooks the uncompressed artifact.
    const SharedPtr<Asset> direct = DecodeAssetPayload(*m_Manager, metadata.Guid, metadata, ReadBytes(source));
    ASSERT_NE(direct, nullptr);
    const std::vector<std::filesystem::path> artifacts = CookedArtifacts();
    ASSERT_EQ(artifacts.size(), 1u);

    std::future<void> held = HoldWorkersAfterAReadOf(artifacts.front());
    PendingLoad load = StartLoad(metadata.Guid);
    ASSERT_EQ(held.wait_for(kTimeout), std::future_status::ready) << "no read of the artifact ended";
    ASSERT_TRUE(AwaitQueuedDecode());
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    ReleaseWorkers();

    ASSERT_EQ(load.Loaded.wait_for(kTimeout), std::future_status::ready);
    const SharedPtr<Asset> loaded = load.Loaded.get();
    EXPECT_EQ(CookedArtifacts(), artifacts) << "the decode resolved a plan of its own and cooked its artifact";
    ExpectSameTexture(loaded, direct);
}

void ExpectNormalMapWithVarianceCompanion(const SharedPtr<Asset>& asset)
{
    const auto* texture = dynamic_cast<const TextureAsset*>(asset.get());
    ASSERT_NE(texture, nullptr);
    EXPECT_EQ(texture->GetFormat(), TextureFormat::BC5);
    ASSERT_NE(texture->GetNormalVarianceCompanion(), nullptr) << "the normal map loaded without its variance companion";
    EXPECT_EQ(texture->GetNormalVarianceCompanion()->GetFormat(), TextureFormat::BC4);
}

TEST_F(AssetDecodeInputReadTest, NormalMapDecodeAdoptsTheArtifactAndCompanionReadBeforeIt)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "No BC encoder is compiled in, so no normal map cooks to BC5";
    const auto source = m_Project / "normal.tga";
    const AssetMetadata metadata = StartNormalMap(source);
    const SharedPtr<Asset> direct = DecodeAssetPayload(*m_Manager, metadata.Guid, metadata, ReadBytes(source));
    const std::vector<std::filesystem::path> artifacts = CookedArtifacts();
    ASSERT_EQ(artifacts.size(), 2u) << "the cook did not write a BC5 artifact and its companion";

    std::future<void> held = HoldWorkersAfterAReadOf(artifacts.back());
    PendingLoad load = StartLoad(metadata.Guid);
    ASSERT_EQ(held.wait_for(kTimeout), std::future_status::ready) << "no read of the artifact ended";
    ASSERT_TRUE(AwaitQueuedDecode());
    for (const std::filesystem::path& artifact : artifacts)
        std::filesystem::remove(artifact);
    ReleaseWorkers();

    ASSERT_EQ(load.Loaded.wait_for(kTimeout), std::future_status::ready);
    const SharedPtr<Asset> loaded = load.Loaded.get();
    EXPECT_TRUE(CookedArtifacts().empty()) << "the decode did not take the pair its reader read, and cooked again";
    ExpectSameTexture(loaded, direct);
    ExpectNormalMapWithVarianceCompanion(loaded);
}

// An artifact whose companion is absent is a miss, so the decode cooks the pair again.
TEST_F(AssetDecodeInputReadTest, NormalMapDecodeCooksWhenTheArtifactsCompanionIsAbsent)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "No BC encoder is compiled in, so no normal map cooks to BC5";
    const auto source = m_Project / "normal.tga";
    const AssetMetadata metadata = StartNormalMap(source);
    ASSERT_NE(DecodeAssetPayload(*m_Manager, metadata.Guid, metadata, ReadBytes(source)), nullptr);
    std::filesystem::path companion;
    for (const std::filesystem::path& artifact : CookedArtifacts())
    {
        if (artifact.stem().extension() == ".nvar")
            companion = artifact;
    }
    ASSERT_FALSE(companion.empty()) << "the cook wrote no companion";
    std::filesystem::remove(companion);

    const SharedPtr<Asset> loaded = Load(metadata.Guid);
    EXPECT_TRUE(std::filesystem::exists(companion)) << "the decode adopted the artifact without its companion";
    ExpectNormalMapWithVarianceCompanion(loaded);
}

// A triangle in an external buffer, with an external image in the project that the engine's
// asset manager does not track (the test's manager is not the engine's), so the model copies its bytes.
TEST_F(AssetDecodeInputReadTest, GltfDecodeTakesExternalBufferAndImageReadBeforeIt)
{
    const std::vector<uint8> buffer = TriangleBuffer();
    const std::vector<uint8> image = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 1, 2, 3, 4};
    const auto bin = m_Project / "triangle.bin";
    const auto png = m_Project / "External" / "albedo.png";
    WriteBytes(bin, buffer);
    WriteBytes(png, image);
    const std::string gltf = TriangleGltf("triangle.bin", R"(
  "images": [{"uri": "External/albedo.png"}],
  "textures": [{"source": 0}],
  "materials": [{"pbrMetallicRoughness": {"baseColorTexture": {"index": 0}}}],)",
                                          R"(, "material": 0)");
    const auto model = m_Project / "triangle.gltf";
    WriteBytes(model, std::vector<uint8>(gltf.begin(), gltf.end()));
    StartManager();
    const AssetMetadata metadata = Metadata(model);
    // Outside the pipeline the decode reads the external files from the disk.
    const auto direct = std::dynamic_pointer_cast<ModelAsset>(
        DecodeAssetPayload(*m_Manager, metadata.Guid, metadata, ReadBytes(model)));
    ASSERT_NE(direct, nullptr);

    // The step names the image beside the model's registered path, which may spell the folder as the disk does.
    std::future<void> held = HoldWorkersAfterAReadOf(metadata.Path.OnDisk().parent_path() / "External" / "albedo.png");
    PendingLoad load = StartLoad(metadata.Guid);
    ASSERT_EQ(held.wait_for(kTimeout), std::future_status::ready) << "no read of the image ended";
    ASSERT_TRUE(AwaitQueuedDecode());
    std::filesystem::remove(bin);
    std::filesystem::remove(png);
    ReleaseWorkers();

    ASSERT_EQ(load.Loaded.wait_for(kTimeout), std::future_status::ready);
    const auto loaded = std::dynamic_pointer_cast<ModelAsset>(load.Loaded.get());
    ASSERT_NE(loaded, nullptr) << "the decode read the deleted external files from disk";
    ASSERT_EQ(loaded->GetMeshes().size(), 1u);
    EXPECT_EQ(loaded->GetMeshes()[0].Vertices.size(), 3u);
    ASSERT_EQ(loaded->GetEmbeddedImages().size(), 1u);
    const ByteBuffer& loadedImage = loaded->GetEmbeddedImages()[0].Data;
    EXPECT_EQ(std::vector<uint8>(loadedImage.begin(), loadedImage.end()), image);
    ExpectSameModel(*loaded, *direct);
}

// A glTF whose buffer only a symbolic link puts in the project: its step cannot tell that without the disk, so
// it names no file, and the decode reads the buffer from the disk.
TEST_F(AssetDecodeInputReadTest, AGltfWhoseBufferALinkPutsInTheProjectReadsItInTheDecode)
{
    WriteBytes(m_Project / "Data" / "triangle.bin", TriangleBuffer());
    std::error_code error;
    std::filesystem::create_directory_symlink(m_Project / "Data", m_Root / "Linked", error);
    if (error)
        GTEST_SKIP() << "this file system did not make the symbolic link: " << error.message();
    const std::string gltf = TriangleGltf("../Linked/triangle.bin");
    const auto model = m_Project / "linked.gltf";
    WriteBytes(model, std::vector<uint8>(gltf.begin(), gltf.end()));
    StartManager();

    const auto loaded = std::dynamic_pointer_cast<ModelAsset>(Load(Metadata(model).Guid));
    ASSERT_NE(loaded, nullptr) << "the model whose buffer a link puts in the project did not load";
    ASSERT_EQ(loaded->GetMeshes().size(), 1u);
    EXPECT_EQ(loaded->GetMeshes()[0].Vertices.size(), 3u);
}

// A run's file-open list holds a glTF's external buffer: the one its step names, and the one the decode
// reads from the disk because only a symbolic link puts it in the project.
TEST_F(AssetDecodeInputReadTest, AGltfLoadListsItsExternalBuffers)
{
    WriteBytes(m_Project / "named.bin", TriangleBuffer());
    WriteBytes(m_Project / "Data" / "linked.bin", TriangleBuffer());
    std::error_code error;
    std::filesystem::create_directory_symlink(m_Project / "Data", m_Root / "Linked", error);
    if (error)
        GTEST_SKIP() << "this file system did not make the symbolic link: " << error.message();
    const std::string namedGltf = TriangleGltf("named.bin");
    const std::string linkedGltf = TriangleGltf("../Linked/linked.bin");
    WriteBytes(m_Project / "named.gltf", std::vector<uint8>(namedGltf.begin(), namedGltf.end()));
    WriteBytes(m_Project / "linked.gltf", std::vector<uint8>(linkedGltf.begin(), linkedGltf.end()));
    StartManager();
    const GUID named = Metadata(m_Project / "named.gltf").Guid;
    const GUID linked = Metadata(m_Project / "linked.gltf").Guid;

    FileOpenRecorder::Start();
    const SharedPtr<Asset> namedModel = Load(named);
    const SharedPtr<Asset> linkedModel = Load(linked);
    const std::vector<RecordedFileOpen> opened = FileOpenRecorder::Stop();
    ASSERT_NE(namedModel, nullptr);
    ASSERT_NE(linkedModel, nullptr);
    const auto listed = [&opened](const std::string& name)
    {
        return std::ranges::any_of(opened, [&name](const RecordedFileOpen& file)
                                   { return PathFromUtf8(file.Path).filename() == name; });
    };
    EXPECT_TRUE(listed("named.bin")) << "the buffer the step named is not listed";
    EXPECT_TRUE(listed("linked.bin")) << "the buffer the decode read from the disk is not listed";
}

// A model's authored LOD slot loads synchronously inside the model's decode (PostLoad). It
// reads its own external buffer from the disk, not from the files read for the enclosing decode.
TEST_F(AssetDecodeInputReadTest, LodSlotModelLoadedInsideADecodeReadsItsOwnExternalBuffer)
{
    WriteBytes(m_Project / "base.bin", TriangleBuffer());
    WriteBytes(m_Project / "lod1.bin", TriangleBuffer());
    const std::string baseGltf = TriangleGltf("base.bin");
    const std::string lodGltf = TriangleGltf("lod1.bin");
    const auto base = m_Project / "base.gltf";
    const auto lod = m_Project / "lod1.gltf";
    WriteBytes(base, std::vector<uint8>(baseGltf.begin(), baseGltf.end()));
    WriteBytes(lod, std::vector<uint8>(lodGltf.begin(), lodGltf.end()));
    StartManager();
    const AssetMetadata baseMetadata = Metadata(base);
    const AssetMetadata lodMetadata = Metadata(lod);
    ASSERT_TRUE(SaveLodSlotRef(m_Manager->GetRegistry(), baseMetadata.Path, 1, lodMetadata.Guid,
                               lodMetadata.Path.OnDisk().generic_string()));

    const auto loaded = std::dynamic_pointer_cast<ModelAsset>(Load(baseMetadata.Guid));
    ASSERT_NE(loaded, nullptr);
    ASSERT_EQ(loaded->GetMeshes().size(), 1u);
    EXPECT_TRUE(loaded->GetMeshes()[0].HasAuthoredLODs()) << "the LOD slot model did not load";
    EXPECT_EQ(loaded->GetMeshes()[0].ExtraLODs.size(), 1u);
}

// A texture in a folder of four Hebrew letters, with a CJK letter in its name. No single-byte Windows code page
// holds these letters together, so a conversion of the path through the code page throws. This test is red only on a
// machine whose code page is not UTF-8.
TEST_F(AssetDecodeInputReadTest, ATextureInAFolderOutsideTheCodePageLoads)
{
    const auto source = m_Project / PathFromUtf8(kFolderOutsideTheCodePage) / PathFromUtf8("\xE4\xB8\xAD.tga");
    WriteBytes(source, TestTga(64));
    StartManager();

    const auto loaded = std::dynamic_pointer_cast<TextureAsset>(Load(Metadata(source).Guid));
    ASSERT_NE(loaded, nullptr) << "the texture did not load";
    EXPECT_EQ(loaded->GetWidth(), 64u);
    EXPECT_EQ(CookedArtifacts().size(), 1u) << "the load did not cook";
}

// A glTF and its external buffer in a folder of four Hebrew letters, each with a CJK letter in its name. This test is
// red only on a machine whose code page is not UTF-8.
TEST_F(AssetDecodeInputReadTest, AModelInAFolderOutsideTheCodePageLoads)
{
    const auto folder = m_Project / PathFromUtf8(kFolderOutsideTheCodePage);
    WriteBytes(folder / PathFromUtf8("\xE4\xB8\xAD.bin"), TriangleBuffer());
    const std::string gltf = TriangleGltf("\xE4\xB8\xAD.bin");
    const auto model = folder / PathFromUtf8("\xE4\xB8\xAD.gltf");
    WriteBytes(model, std::vector<uint8>(gltf.begin(), gltf.end()));
    StartManager();

    const auto loaded = std::dynamic_pointer_cast<ModelAsset>(Load(Metadata(model).Guid));
    ASSERT_NE(loaded, nullptr) << "the model did not load";
    ASSERT_EQ(loaded->GetMeshes().size(), 1u);
    EXPECT_EQ(loaded->GetMeshes()[0].Vertices.size(), 3u);
}

} // namespace
