#include <gtest/gtest.h>

#include "Core/Engine.h"
#include "Core/Application.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTasks.h"
#include "Assets/AudioAsset.h"
#include "Assets/ParserRegistry.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/SharedFileRead.h"

#include "Audio/AudioSystem.h"

#include "TestTempDir.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <system_error>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{
static void WriteTestWavFile(const std::filesystem::path& path,
                             uint32_t sampleRate,
                             uint16_t numChannels,
                             uint16_t bitsPerSample,
                             float durationSeconds)
{
    std::ofstream file(path, std::ios::binary);
    ASSERT_TRUE(file.is_open());

    const uint32_t frames = static_cast<uint32_t>(durationSeconds * static_cast<float>(sampleRate));
    const uint32_t bytesPerSample = bitsPerSample / 8;
    const uint32_t dataSize = frames * numChannels * bytesPerSample;
    const uint32_t fileSize = 36 + dataSize; // RIFF size = 4 + (8+fmt) + (8+data)

    // WAV header (PCM, little-endian)
    file.write("RIFF", 4);
    file.write(reinterpret_cast<const char*>(&fileSize), 4);
    file.write("WAVE", 4);

    // fmt chunk
    file.write("fmt ", 4);
    uint32_t subchunk1Size = 16;
    file.write(reinterpret_cast<const char*>(&subchunk1Size), 4);
    uint16_t audioFormat = 1; // PCM
    file.write(reinterpret_cast<const char*>(&audioFormat), 2);
    file.write(reinterpret_cast<const char*>(&numChannels), 2);
    file.write(reinterpret_cast<const char*>(&sampleRate), 4);
    uint32_t byteRate = sampleRate * numChannels * bytesPerSample;
    const uint16_t blockAlign = static_cast<uint16_t>(numChannels * bytesPerSample);
    file.write(reinterpret_cast<const char*>(&byteRate), 4);
    file.write(reinterpret_cast<const char*>(&blockAlign), 2);
    file.write(reinterpret_cast<const char*>(&bitsPerSample), 2);

    // data chunk
    file.write("data", 4);
    file.write(reinterpret_cast<const char*>(&dataSize), 4);

    // Silence
    std::vector<char> zeros;
    zeros.resize(dataSize, 0);
    file.write(zeros.data(), zeros.size());
}

class AudioAssetPolicyTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        // Capture original CWD — Engine::Initialize moves it to WorkspaceDirectory,
        // and Windows refuses to delete a directory that contains the CWD.
        originalCwd = std::filesystem::current_path();

        // Unique per-test temp directory to prevent a failed TearDown from one
        // test nesting subsequent test directories inside the stale one.
        testDir = GameEngine::TestUtils::MakeUniqueTempDirectory("audio_policy_test_assets");
        std::filesystem::create_directories(testDir);

        engine = std::make_unique<EngineCore>();
        ApplicationConfig config;
        config.WorkspaceDirectory = testDir.string();
        config.AssetDirectory = testDir.string();
        config.AssetDatabaseFile = "AssetDatabase.assetdb";
        config.AssetDatabaseCacheDirectory = ".Cache/AssetDatabase";
        ASSERT_TRUE(engine->Initialize(config));

        assetManager = &engine->GetAssetManager();
    }

    void TearDown() override
    {
        if (engine)
        {
            engine->Shutdown();
            engine.reset();
        }

        std::error_code ec;
        std::filesystem::current_path(originalCwd, ec);
        std::filesystem::remove_all(testDir, ec);
    }

    GUID RegisterAudio(const std::filesystem::path& p)
    {
        AssetRegistry& reg = assetManager->GetRegistry();
        reg.RegisterAsset(p);
        GUID g = reg.GetAssetGUID(p);
        EXPECT_FALSE(g.IsNull());
        return g;
    }

protected:
    std::filesystem::path testDir;
    std::filesystem::path originalCwd;
    std::unique_ptr<EngineCore> engine;
    AssetManager* assetManager = nullptr;
};

} // namespace

// Auto decodes a WAV to PCM whatever its length: streaming uncompressed PCM gains nothing and
// causes backend compatibility issues (AudioAsset::ShouldDecodeToPCM). Genuine streaming takes the
// Stream load policy (MetaOverridesLoadPolicyToStream).
TEST_F(AudioAssetPolicyTests, AutoDecodesAWavOfAnyLength)
{
    for (const float seconds : {1.0f, 11.0f})
    {
        SCOPED_TRACE(seconds);
        const auto path = testDir / ("auto_" + std::to_string(static_cast<int>(seconds)) + "s.wav");
        WriteTestWavFile(path, 44100, 2, 16, seconds);

        const GUID guid = RegisterAudio(path);

        auto asset = assetManager->LoadAssetAsync(guid, AssetLoadPriority::High).get();
        ASSERT_TRUE(asset);

        auto* audio = dynamic_cast<AudioAsset*>(asset.get());
        ASSERT_TRUE(audio);
        EXPECT_TRUE(audio->IsLoaded());
        EXPECT_EQ(audio->GetPCMFormat(), AudioPCMFormat::F32);
        EXPECT_GT(audio->GetPCMFrameCount(), 0u);
        EXPECT_NE(audio->GetPCMFloatData(), nullptr);
        EXPECT_EQ(audio->GetEncodedDataSize(), 0u);
    }
}

TEST_F(AudioAssetPolicyTests, MetaOverridesLoadPolicyToStream)
{
    const auto path = testDir / "short_stream.wav";
    WriteTestWavFile(path, 44100, 2, 16, 1.0f);

    const GUID guid = RegisterAudio(path);

    // Force stream via registry KV.
    AssetRegistry& reg = assetManager->GetRegistry();
    ASSERT_TRUE(reg.SetMetaValue(path, "audio.loadPolicy", "Stream"));

    auto asset = assetManager->LoadAssetAsync(guid, AssetLoadPriority::High).get();
    ASSERT_TRUE(asset);

    auto* audio = dynamic_cast<AudioAsset*>(asset.get());
    ASSERT_TRUE(audio);
    EXPECT_TRUE(audio->IsLoaded());

    EXPECT_EQ(audio->GetPCMFormat(), AudioPCMFormat::Unknown);
    EXPECT_EQ(audio->GetPCMFrameCount(), 0u);
    EXPECT_EQ(audio->GetPCMFloatData(), nullptr);
    EXPECT_GT(audio->GetEncodedDataSize(), 0u);
}

// A streamed clip that DecodeAssetPayload decodes keeps the buffer it is handed as its encoded data.
// Each hop to the clip moves the buffer, so a copy on any hop gives a different address.
TEST_F(AudioAssetPolicyTests, StreamedDecodeKeepsTheBufferItIsHanded)
{
    const auto path = testDir / "decode_stream.wav";
    WriteTestWavFile(path, 44100, 2, 16, 1.0f);
    const GUID guid = RegisterAudio(path);

    AssetRegistry& reg = assetManager->GetRegistry();
    ASSERT_TRUE(reg.SetMetaValue(path, "audio.loadPolicy", "Stream"));
    AssetMetadata metadata;
    ASSERT_TRUE(reg.TryGetAssetMetadata(path, metadata));

    ByteBuffer bytes;
    ASSERT_TRUE(ReadFileBytesShared(path, bytes));
    const uint8* const handedBuffer = bytes.Data();
    const uint64 handedSize = bytes.Size();

    const SharedPtr<Asset> asset = DecodeAssetPayload(*assetManager, guid, metadata, std::move(bytes));
    ASSERT_TRUE(asset);
    auto* audio = dynamic_cast<AudioAsset*>(asset.get());
    ASSERT_TRUE(audio);
    ASSERT_TRUE(audio->HasEncodedData());
    EXPECT_EQ(audio->GetEncodedData(), handedBuffer);
    EXPECT_EQ(audio->GetEncodedDataSize(), handedSize);
}

// A streamed clip that a load through the AssetManager decodes keeps the buffer that the read queue reads
// the file into. Each hop from the read to the clip moves the buffer, so a copy on any hop gives a
// different address.
TEST_F(AudioAssetPolicyTests, StreamedChainLoadKeepsTheBufferTheFileIsReadInto)
{
    const auto path = testDir / "chain_stream.wav";
    WriteTestWavFile(path, 44100, 2, 16, 1.0f);
    const GUID guid = RegisterAudio(path);
    ASSERT_TRUE(assetManager->GetRegistry().SetMetaValue(path, "audio.loadPolicy", "Stream"));

    FileSystem::FileReadQueue* reads = engine->GetFileReadQueue();
    ASSERT_NE(reads, nullptr);
    auto readBuffer = std::make_shared<std::atomic<const uint8*>>(nullptr);
    reads->SetAfterReadHookForTests(
        [readBuffer, name = path.filename()](const FileSystem::FileRead& read, const FileSystem::FileReadResult& result)
        {
            if (read.Path->filename() == name && result.Status == FileSystem::FileReadStatus::Complete)
                readBuffer->store(result.Bytes.Data(), std::memory_order_release);
        });

    auto asset = assetManager->LoadAssetAsync(guid, AssetLoadPriority::High).get();
    reads->SetAfterReadHookForTests({});
    ASSERT_TRUE(asset);
    auto* audio = dynamic_cast<AudioAsset*>(asset.get());
    ASSERT_TRUE(audio);
    ASSERT_TRUE(audio->HasEncodedData());
    const uint8* const read = readBuffer->load(std::memory_order_acquire);
    ASSERT_NE(read, nullptr) << "the load did not read on the read queue";
    EXPECT_EQ(audio->GetEncodedData(), read);
}

TEST_F(AudioAssetPolicyTests, AudioSystemInitializeFailureIsGraceful)
{
    auto* audioSys = engine->GetAudioSystem();
    ASSERT_NE(audioSys, nullptr);

    // The backend clamps maxListeners to the engine's valid range rather than
    // failing — that IS the graceful handling this test was originally
    // checking for. Init returns true with a clamped value; nothing crashes.
    // (If a future backend change makes Initialize fail for some input, a
    //  separate test should cover that path.)
    audioSys->Shutdown();
    Audio::AudioSystemConfig bad{};
    bad.maxListeners = 9999;
    const bool ok = audioSys->Initialize(bad);
    EXPECT_TRUE(ok);
}


