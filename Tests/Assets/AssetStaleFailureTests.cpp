// A save lands while the first load of a broken file still decodes. That failure
// is about bytes that are gone: the manager loads the saved bytes and does not
// report the fixed file failed.

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ParserRegistry.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestTempDir.h"
#include "../Jobs/HeldWorkers.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>

using namespace GameEngine;

namespace
{

namespace fs = std::filesystem;

void WriteTextFile(const fs::path& path, const std::string& contents)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << contents;
}

// A point where a load stops on its own thread until the test opens it.
class Hold
{
public:
    void Stop()
    {
        m_Reached.set_value();
        m_Opened.wait();
    }
    bool WaitReached() { return m_ReachedFuture.wait_for(std::chrono::seconds(10)) == std::future_status::ready; }
    void Open()
    {
        if (!m_Open.exchange(true))
            m_Release.set_value();
    }

private:
    std::promise<void> m_Reached;
    std::future<void> m_ReachedFuture = m_Reached.get_future();
    std::promise<void> m_Release;
    std::shared_future<void> m_Opened = m_Release.get_future().share();
    std::atomic<bool> m_Open{false};
};

// Keeps the bytes the load read. The broken bytes fail the load, as a file
// with a parse error does.
class TextAsset final : public Asset
{
public:
    TextAsset(const GUID& guid, const fs::path& path) : Asset(guid, AssetType::Unknown, path) {}
    ~TextAsset() override
    {
        if (Text == "broken" && OnBrokenDrop)
            OnBrokenDrop();
    }
    bool Load() override { return false; }
    bool LoadFromData(std::span<const uint8> data) override
    {
        Text.assign(data.begin(), data.end());
        if (Text == "broken")
            return false;
        SetState(AssetState::Loaded);
        return true;
    }
    void Unload() override { SetState(AssetState::Unloaded); }
    std::string Text;
    std::function<void()> OnBrokenDrop;
};

// Stops the first load at the holds a test turns on, each once: the decode
// before it uses the bytes, and the drop of the asset that failed, which comes
// after the decode job recorded the failure.
class HeldLoadParser : public AssetParser
{
public:
    AssetType GetAssetType() const override { return AssetType::Unknown; }
    std::vector<std::string> GetSupportedExtensions() const override { return {".stale"}; }
    int GetPriority() const override { return 1000; }
    std::string GetName() const override { return "HeldLoadParser"; }
    AssetParseResult Parse(const AssetMetadata& metadata, AssetManager&) override
    {
        if (Decodes.fetch_add(1) == 0 && HoldsDecode)
            Decode.Stop();
        auto asset = std::make_shared<TextAsset>(metadata.Guid, metadata.Path);
        if (HoldsDrop)
            asset->OnBrokenDrop = [this] { Drop.Stop(); };
        return AssetParseResult(asset);
    }
    bool HoldsDecode = true;
    bool HoldsDrop = false;
    Hold Decode;
    Hold Drop;
    std::atomic<unsigned> Decodes{0};
};

// The parser of a load whose step looks at the read bytes: the step stops once, after the read, and the
// broken bytes fail it. The decode is `load`'s.
class HeldReadParser : public AssetParser
{
public:
    explicit HeldReadParser(HeldLoadParser& load) : m_Load(load) {}
    AssetType GetAssetType() const override { return AssetType::Unknown; }
    std::vector<std::string> GetSupportedExtensions() const override { return {".stale"}; }
    int GetPriority() const override { return 2000; }
    std::string GetName() const override { return "HeldReadParser"; }
    AssetLoadStep NextLoadStep(const AssetMetadata&, AssetLoadState& state, const AssetRegistry&) const override
    {
        if (!state.AssetBytes)
            return ReadTheAssetThenDecode(state);
        if (Reads.fetch_add(1) == 0)
            Read.Stop();
        // The step of the broken bytes throws, so the load fails before its decode.
        if (std::string(state.AssetBytes->begin(), state.AssetBytes->end()) == "broken")
            throw std::runtime_error("broken bytes");
        return {};
    }
    AssetParseResult Parse(const AssetMetadata& metadata, AssetManager& assetManager) override
    {
        return m_Load.Parse(metadata, assetManager);
    }
    mutable Hold Read;
    mutable std::atomic<unsigned> Reads{0};

private:
    HeldLoadParser& m_Load;
};

std::string TextOf(const SharedPtr<Asset>& asset)
{
    const auto* text = dynamic_cast<const TextAsset*>(asset.get());
    return text ? text->Text : std::string("<no asset>");
}

// A manager with one broken file whose first load is held in its decode.
class AssetStaleFailureTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        fs::create_directories(m_Root);
        WriteTextFile(m_File, "broken");
        ASSERT_TRUE(m_Manager.Initialize(&m_ReadQueue));
        AssetSourceDesc source{};
        source.Alias = "project";
        source.Root = m_Root;
        source.DerivedIdentity = true;
        source.RequiresScan = false; // This test owns the one registration.
        ASSERT_TRUE(m_Manager.RegisterSource(source));
        ASSERT_TRUE(m_Manager.GetParserRegistry().RegisterParser(m_Parser, m_Parser->GetPriority()));
        ASSERT_TRUE(m_Manager.GetRegistry().RegisterAsset(m_File, "project"));
        m_Guid = m_Manager.GetRegistry().GetAssetGUID(m_File);
        ASSERT_FALSE(m_Guid.IsNull());
    }

    void TearDown() override
    {
        m_ReadParser->Read.Open();
        m_Parser->Decode.Open();
        m_Parser->Drop.Open();
        m_Manager.Shutdown();
    }

    // Starts the first load and returns once `hold` stops it with the broken bytes.
    AssetFuture StartLoadHeldAt(Hold& hold)
    {
        AssetFuture load = m_Manager.LoadAssetAsync(m_Guid);
        EXPECT_TRUE(hold.WaitReached());
        return load;
    }
    AssetFuture StartHeldLoad() { return StartLoadHeldAt(m_Parser->Decode); }

    // The save, reported by its writer as editor tools save.
    void Save(const std::string& contents)
    {
        auto write = m_Manager.ExpectWrite(m_File);
        WriteTextFile(m_File, contents);
        write.Report(m_File);
    }

    void ReleaseDecode() { m_Parser->Decode.Open(); }

    TestUtils::ScopedTempDir m_Temporary{TestUtils::MakeUniqueTempDirectory("ge_stale_failure")};
    fs::path m_Root = m_Temporary.Path() / "project";
    fs::path m_File = m_Root / "settings.stale";
    JobSystem::WorkStealingThreadPool m_Pool{2};
    FileSystem::FileReadQueue m_ReadQueue{m_Pool};
    AssetManager m_Manager;
    std::shared_ptr<HeldLoadParser> m_Parser = std::make_shared<HeldLoadParser>();
    // Registered only by the test that holds the read.
    std::shared_ptr<HeldReadParser> m_ReadParser = std::make_shared<HeldReadParser>(*m_Parser);
    GUID m_Guid;
};

} // namespace

TEST_F(AssetStaleFailureTest, SaveDuringAFailingFirstLoadLoadsTheSavedBytes)
{
    AssetFuture firstRequest = StartHeldLoad();
    Save("good");
    // A consumer told of the change asks while the old load still decodes.
    AssetFuture requestAtTheNotice = m_Manager.LoadAssetAsync(m_Guid);

    ReleaseDecode();
    ASSERT_EQ(firstRequest.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    ASSERT_EQ(requestAtTheNotice.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    m_Manager.Update();
    // A consumer that asks after the old load ended.
    AssetFuture requestAfterTheLoad = m_Manager.LoadAssetAsync(m_Guid);
    ASSERT_EQ(requestAfterTheLoad.wait_for(std::chrono::seconds(10)), std::future_status::ready);

    EXPECT_EQ(TextOf(requestAtTheNotice.get()), "good") << "a request after the save got the old load's failure";
    EXPECT_EQ(TextOf(requestAfterTheLoad.get()), "good") << "the old load's failure outlived the save";
    EXPECT_EQ(TextOf(m_Manager.GetAsset(m_Guid)), "good");
    EXPECT_FALSE(m_Manager.IsLoadSuppressed(m_Guid));
}

TEST_F(AssetStaleFailureTest, SaveDuringAFailingFirstLoadLoadsTheSavedBytesWithHotReloadOn)
{
    m_Manager.SetHotReloadEnabled(true); // As the Editor and the Player run.
    AssetFuture firstRequest = StartHeldLoad();
    Save("good");

    ReleaseDecode();
    ASSERT_EQ(firstRequest.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    m_Manager.Update();
    AssetFuture requestAfterTheLoad = m_Manager.LoadAssetAsync(m_Guid);
    ASSERT_EQ(requestAfterTheLoad.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    m_Manager.Update();

    EXPECT_EQ(TextOf(firstRequest.get()), "good");
    EXPECT_EQ(TextOf(requestAfterTheLoad.get()), "good");
    EXPECT_EQ(TextOf(m_Manager.GetAsset(m_Guid)), "good");
    EXPECT_FALSE(m_Manager.IsLoadSuppressed(m_Guid));
}

TEST_F(AssetStaleFailureTest, SaveThatIsStillBrokenFailsAfterOneMoreLoad)
{
    AssetFuture request = StartHeldLoad();
    Save("broken");

    ReleaseDecode();
    ASSERT_EQ(request.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    m_Manager.Update();
    AssetFuture requestAfterTheLoad = m_Manager.LoadAssetAsync(m_Guid);
    ASSERT_EQ(requestAfterTheLoad.wait_for(std::chrono::seconds(10)), std::future_status::ready);

    EXPECT_EQ(request.get(), nullptr);
    EXPECT_EQ(requestAfterTheLoad.get(), nullptr);
    EXPECT_TRUE(m_Manager.IsLoadSuppressed(m_Guid)) << "a failure of the saved bytes must stay recorded";
    EXPECT_EQ(m_Parser->Decodes.load(), 2u) << "one load of the saved bytes, then the record answers";
}

TEST_F(AssetStaleFailureTest, FailureOfBytesASaveReplacedIsNotRecorded)
{
    m_Parser->HoldsDrop = true;
    AssetFuture firstRequest = StartHeldLoad();
    Save("good");
    ReleaseDecode();
    // The old decode failed and is past the point where it records why.
    ASSERT_TRUE(m_Parser->Drop.WaitReached());
    const bool recordedWhileLoadingAgain = m_Manager.IsLoadSuppressed(m_Guid);
    AssetFuture requestAfterTheFailure = m_Manager.LoadAssetAsync(m_Guid);
    m_Parser->Drop.Open();

    ASSERT_EQ(firstRequest.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    ASSERT_EQ(requestAfterTheFailure.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_FALSE(recordedWhileLoadingAgain) << "a reader saw the old bytes' failure while the saved bytes load";
    EXPECT_EQ(TextOf(requestAfterTheFailure.get()), "good") << "a request got the old bytes' failure";
    EXPECT_EQ(TextOf(firstRequest.get()), "good");
}

TEST_F(AssetStaleFailureTest, RemapDuringAMarkedFailingLoadLeavesNoRecordUnderEitherGuid)
{
    // A second source over the same folder takes the path's identity when the file registers under it.
    AssetSourceDesc overlapping{};
    overlapping.Alias = "editorish";
    overlapping.Root = m_Root;
    overlapping.DerivedIdentity = true;
    overlapping.RequiresScan = false;
    overlapping.Priority = -1;
    ASSERT_TRUE(m_Manager.RegisterSource(overlapping));
    AssetFuture request = StartHeldLoad();
    Save("good");
    ASSERT_TRUE(m_Manager.GetRegistry().RegisterAsset(m_File, "editorish"));
    const GUID remapped = m_Manager.GetRegistry().GetAssetGUID(m_File);
    ASSERT_NE(remapped, m_Guid) << "registering under the second source must remap the path";
    ReleaseDecode();

    ASSERT_EQ(request.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_EQ(TextOf(request.get()), "good");
    EXPECT_EQ(TextOf(m_Manager.GetAsset(remapped)), "good");
    EXPECT_FALSE(m_Manager.IsLoadSuppressed(m_Guid))
        << "the old bytes' failure stayed under the GUID the load started with";
    EXPECT_FALSE(m_Manager.IsLoadSuppressed(remapped));
}

TEST_F(AssetStaleFailureTest, SaveDuringAFailingFirstReadLoadsTheSavedBytes)
{
    ASSERT_TRUE(m_Manager.GetParserRegistry().RegisterParser(m_ReadParser, m_ReadParser->GetPriority()));
    m_Parser->HoldsDecode = false;
    AssetFuture request = StartLoadHeldAt(m_ReadParser->Read);
    Save("good");
    m_ReadParser->Read.Open();

    ASSERT_EQ(request.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_EQ(TextOf(request.get()), "good") << "the read of the old bytes failed and nothing read the saved bytes";
    EXPECT_FALSE(m_Manager.IsLoadSuppressed(m_Guid));
    EXPECT_EQ(m_ReadParser->Reads.load(), 2u);
}

// A thread that waits for the asset runs its load when no worker can. The load of the saved bytes is a new load:
// the same thread runs that one too.
TEST_F(AssetStaleFailureTest, AThreadThatRunsTheLoadItWaitsForLoadsTheSavedBytesToo)
{
    Tests::HeldWorkers workers(m_Pool);
    std::promise<SharedPtr<Asset>> returnedPromise;
    std::future<SharedPtr<Asset>> returned = returnedPromise.get_future();
    std::thread caller([&] { returnedPromise.set_value(m_Manager.LoadAssetAsync(m_Guid).get()); });
    const bool decodeReached = m_Parser->Decode.WaitReached();
    Save("good");
    ReleaseDecode();
    const std::future_status whileHeld = returned.wait_for(std::chrono::seconds(10));
    workers.Release();
    caller.join();

    EXPECT_TRUE(decodeReached) << "the caller waited for a worker";
    EXPECT_EQ(whileHeld, std::future_status::ready) << "the caller waited for a worker to load the saved bytes";
    EXPECT_EQ(TextOf(returned.get()), "good");
}

TEST_F(AssetStaleFailureTest, AssetRemovedDuringAMarkedFailingLoadEndsTheLoad)
{
    AssetFuture request = StartHeldLoad();
    Save("good");
    m_Manager.GetRegistry().UnregisterAsset(m_Guid);
    AssetMetadata removed{};
    ASSERT_FALSE(m_Manager.GetRegistry().TryGetAssetMetadata(m_Guid, removed));
    ReleaseDecode();

    ASSERT_EQ(request.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_EQ(request.get(), nullptr) << "the asset is gone, so nothing loads again";
    ASSERT_TRUE(m_Manager.GetRegistry().RegisterAsset(m_File, "project"));
    ASSERT_EQ(m_Manager.GetRegistry().GetAssetGUID(m_File), m_Guid);
    AssetFuture requestAfterTheReturn = m_Manager.LoadAssetAsync(m_Guid);
    ASSERT_EQ(requestAfterTheReturn.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_EQ(TextOf(requestAfterTheReturn.get()), "good") << "the ended load stayed in flight and the request joined it";
    EXPECT_EQ(m_Parser->Decodes.load(), 2u);
}

namespace
{
// What the callback of one LoadAsset(guid, callback) request received. Shared with the
// callback, so a call after the test's wait touches no ended frame.
struct CallbackRecord
{
    std::atomic<unsigned> Calls{0};
    std::promise<std::string> First;
};
} // namespace

TEST_F(AssetStaleFailureTest, CallbackRequestThatJoinedAFailingLoadGetsTheSavedBytesOnce)
{
    AssetFuture firstRequest = StartHeldLoad();
    Save("good");
    auto record = std::make_shared<CallbackRecord>();
    std::future<std::string> firstAnswer = record->First.get_future();
    AssetLoadHandle request = m_Manager.LoadAsset(m_Guid, [record](Result<SharedPtr<Asset>, AssetError> result) {
        if (record->Calls.fetch_add(1) == 0)
            record->First.set_value(result.IsOk() ? TextOf(result.Value()) : std::string("<no asset>"));
    });

    ReleaseDecode();
    ASSERT_EQ(firstRequest.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    ASSERT_EQ(firstAnswer.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "the callback of a request that joined the failing load did not fire";
    EXPECT_EQ(firstAnswer.get(), "good");
    EXPECT_EQ(record->Calls.load(), 1u);
    EXPECT_EQ(m_Parser->Decodes.load(), 2u) << "the callback request started a load of its own";
}
