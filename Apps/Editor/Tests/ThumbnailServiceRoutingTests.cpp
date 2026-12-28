// These tests pin the handler that each asset reaches, the fallbacks, the engine
// thumbnail names, and one log line per path, not per call.

#include "Prefabs/PrefabThumbnailHandler.h"
#include "Inspectors/CubeLut/CubeLutStripBands.h"
#include "Inspectors/CubeLut/CubeLutStripRequest.h"
#include "Inspectors/CubeLut/CubeLutThumbnailHandler.h"
#include "Thumbnails/AssetThumbnailHandler.h"
#include "Thumbnails/FolderBakeReport.h"
#include "Thumbnails/TextureThumbnailHandler.h"
#include "Thumbnails/VideoThumbnailHandler.h"
#include "Thumbnails/ThumbnailService.h"
#include "Thumbnails/ModelThumbnail/ModelThumbnailHandler.h"
#include "Thumbnails/ModelThumbnail/ModelThumbnailCachePolicy.h"

#include "Image/Encode.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include "Assets/AssetManager.h"
#include "Editor/Assets/EditorAssetActions.h"
#include "Editor/Assets/ElementThumbnails.h"
#include "FileSystem/FileSystem.h"
#include "LogCapture.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using GameEngine::AssetManager;
using GameEngine::TextureThumbnailHandler;
using GameEngine::ThumbnailService;
using GameEngine::VideoThumbnailHandler;

TEST(ThumbnailServiceRouting, SpawnSettlePolicy)
{
    using namespace GameEngine;
    const GUID orbit("11111111-1111-1111-1111-111111111111");
    const GUID readyGrid("22222222-2222-2222-2222-222222222222");
    EXPECT_TRUE(ThumbnailCachePolicy::IsSpawnSettling(orbit, orbit, 0));
    EXPECT_FALSE(ThumbnailCachePolicy::IsSpawnSettling(readyGrid, orbit, 0));
    EXPECT_FALSE(ThumbnailCachePolicy::IsSpawnSettling(orbit, orbit, ThumbnailCachePolicy::kSpawnSettleFrames));
    EXPECT_FALSE(ThumbnailCachePolicy::IsSpawnSettling(readyGrid, GUID{}, 0));
}

namespace
{

std::filesystem::path MakeTempRoot(const char* label)
{
    static std::atomic<uint32_t> counter{0};
    const auto tid = static_cast<uint64_t>(
        std::hash<std::thread::id>{}(std::this_thread::get_id()));
    std::filesystem::path root = std::filesystem::temp_directory_path() /
        ("ge-thumbroute-" + std::string(label) + "-" + std::to_string(tid) + "-" +
         std::to_string(counter.fetch_add(1)));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    return root;
}

bool WriteTestPng(const std::filesystem::path& path, int width, int height)
{
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4, 200);
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    return GameEngine::Image::WritePngFile(path, pixels, static_cast<uint32_t>(width),
                                           static_cast<uint32_t>(height));
}

// Counts log records whose text contains a needle, at any level the logger is
// currently emitting. Installed for the duration of one test.
class LogCounter
{
public:
    explicit LogCounter(std::string needle)
        : m_Needle(std::move(needle))
    {
        // Initialize first, and only then add the sink: AddSink recomputes the
        // effective level from Config::GlobalMinLevel, so a SetLogLevel done
        // beforehand is discarded and the records never reach any sink. It also
        // starts the drain thread that Flush() waits on.
        Logger::Log::Config config;
        config.GlobalMinLevel = Logger::LogLevel::Trace;
        Logger::Log::Initialize(config);

        auto sink = std::make_unique<Logger::CallbackSink>();
        m_Sink = sink.get();
        m_Id = m_Sink->RegisterCallback([this](const Logger::LogMessage& message)
        {
            if (message.Message.find(m_Needle) != std::string::npos)
                m_Count.fetch_add(1);
        });
        Logger::Log::AddSink(std::move(sink));
    }

    ~LogCounter()
    {
        if (m_Sink)
            m_Sink->UnregisterCallback(m_Id);
    }

    int Count() const
    {
        Logger::Log::Flush();
        return m_Count.load();
    }

private:
    std::string m_Needle;
    Logger::CallbackSink* m_Sink = nullptr;
    uint64_t m_Id = 0;
    std::atomic<int> m_Count{0};
};

struct Recorder
{
    std::mutex Mutex;
    std::condition_variable Cv;
    std::vector<std::string> Results;

    std::function<void(const std::string&)> Callback()
    {
        return [this](const std::string& rel)
        {
            {
                std::lock_guard<std::mutex> lock(Mutex);
                Results.push_back(rel);
            }
            Cv.notify_all();
        };
    }

    bool WaitForCount(size_t count, std::chrono::milliseconds timeout = std::chrono::seconds(10))
    {
        std::unique_lock<std::mutex> lock(Mutex);
        return Cv.wait_for(lock, timeout, [&] { return Results.size() >= count; });
    }
};

// The service needs a non-null AssetManager to route at all. An unopened one
// answers "no metadata" for every path, which is exactly the case the service
// handles by falling back to extension-based typing.
struct ServiceFixture
{
    // Declared first: the handler's destructor waits for in-flight decodes on this pool.
    JobSystem::WorkStealingThreadPool Pool{2};
    AssetManager Assets;
    ThumbnailService Service{&Assets};
    std::filesystem::path Root;
    std::filesystem::path CacheRoot;

    explicit ServiceFixture(const char* label)
        : Root(MakeTempRoot(label))
        , CacheRoot(MakeTempRoot(label) / "Thumbnails")
    {
        Service.SetAssetsRoot(Root / "Assets");
        Service.RegisterHandler(GameEngine::AssetType::Texture,
                                std::make_unique<TextureThumbnailHandler>(Pool));
        Service.SetCacheRoot(CacheRoot);
    }
};

} // namespace

// The disk cache is keyed by GUID, which the service reads from registry
// metadata. Registers the source under the fixture's project root and returns
// its GUID, as the asset browser's registered listing does in production.
GameEngine::GUID RegisterSource(ServiceFixture& fixture, const std::filesystem::path& source)
{
    std::filesystem::create_directories(source.parent_path());
    if (!std::filesystem::exists(source))
        std::ofstream(source) << "fixture";
    EXPECT_TRUE(fixture.Assets.Initialize(fixture.Root / "Assets"));
    const GameEngine::GUID guid = fixture.Assets.ResolveAssetGuid(source);
    EXPECT_FALSE(guid.IsNull());
    return guid;
}

TEST(ThumbnailServiceRouting, ModelDiskCacheIsTileOnlyAndRejectsStaleSource)
{
    ServiceFixture fixture("modeldisk");
    const auto source = fixture.Root / "Assets" / "model.fbx";
    const GameEngine::GUID guid = RegisterSource(fixture, source);
    const auto cached = fixture.CacheRoot /
        GameEngine::ModelThumbnailHandler::MakeModelCacheFileName(guid);
    ASSERT_TRUE(WriteTestPng(cached, 1024, 1024));
    std::filesystem::last_write_time(cached, std::filesystem::last_write_time(source));
    EXPECT_EQ(fixture.Service.GetOrRequest(source, 128, nullptr), cached.generic_string());
    EXPECT_NE(fixture.Service.GetOrRequest(source, 512, nullptr), cached.generic_string());
    std::filesystem::last_write_time(source,
        std::filesystem::last_write_time(cached) + std::chrono::seconds(5));
    EXPECT_NE(fixture.Service.GetOrRequest(source, 128, nullptr), cached.generic_string());
}

namespace
{
// Answers a model request with the form that the request asks for: the list form or the plain form.
class ListFormModelHandler final : public GameEngine::AssetThumbnailHandler
{
public:
    std::string GetOrRequest(const std::filesystem::path&, int, std::function<void(const std::string&)> onReady,
                             bool staticModelListThumbnail) override
    {
        const std::string result = staticModelListThumbnail ? "engine:model-list" : "engine:model-plain";
        if (onReady)
            onReady(result);
        return result;
    }
};
} // namespace

// The result cache keys on the list flag: a list request after a plain request of the same model and
// size reaches the handler again and gets the list form, not the cached plain form.
TEST(ThumbnailServiceRouting, AModelListRequestIsNotAnsweredWithTheCachedPlainResult)
{
    ServiceFixture fixture("modellistflag");
    fixture.Service.RegisterHandler(GameEngine::AssetType::Model, std::make_unique<ListFormModelHandler>());
    const auto source = fixture.Root / "Assets" / "model.fbx";
    EXPECT_EQ(fixture.Service.GetOrRequest(source, 256, nullptr, false), "engine:model-plain");
    EXPECT_EQ(fixture.Service.GetOrRequest(source, 256, nullptr, true), "engine:model-list");
}

// A model PNG of another bake version is never served, and the sweep deletes
// it without touching the current version's PNGs or any other cached file.
TEST(ThumbnailServiceRouting, ModelDiskCacheOfAnotherBakeVersionIsRemoved)
{
    ServiceFixture fixture("modeldiskversion");
    const auto source = fixture.Root / "Assets" / "model.fbx";
    const GameEngine::GUID guid = RegisterSource(fixture, source);
    const auto current = fixture.CacheRoot /
        GameEngine::ModelThumbnailHandler::MakeModelCacheFileName(guid);
    const auto older = fixture.CacheRoot / ("modelthumb_" + guid.ToString() + ".png");
    const auto material = fixture.CacheRoot /
        GameEngine::ModelThumbnailHandler::MakeMaterialCacheFileName(guid, true);
    ASSERT_NE(current, older);
    ASSERT_TRUE(WriteTestPng(older, 64, 64));
    ASSERT_TRUE(WriteTestPng(material, 64, 64));
    std::filesystem::last_write_time(older, std::filesystem::last_write_time(source));
    EXPECT_NE(fixture.Service.GetOrRequest(source, 128, nullptr), older.generic_string());

    ASSERT_TRUE(WriteTestPng(current, 64, 64));
    EXPECT_EQ(GameEngine::ModelThumbnailHandler::RemoveStaleModelCacheFiles(fixture.CacheRoot), 1u);
    EXPECT_FALSE(std::filesystem::exists(older));
    EXPECT_TRUE(std::filesystem::exists(current));
    EXPECT_TRUE(std::filesystem::exists(material));
}

// The persistence side names the PNG from registry metadata while the browser
// requests it with the spelling it found on disk. On a case-insensitive
// filesystem the registry folds both spellings to one GUID, so the PNG must be
// reachable from either; a path-hashed name only matched one of them.
TEST(ThumbnailServiceRouting, ModelDiskCacheIsReachableFromCaseVariantSpelling)
{
    if (GameEngine::FileSystem::IsCaseSensitive())
        GTEST_SKIP() << "case-variant spellings are distinct assets on this filesystem";
    ServiceFixture fixture("modeldiskcase");
    const auto source = fixture.Root / "Assets" / "Props" / "Crate.fbx";
    const GameEngine::GUID guid = RegisterSource(fixture, source);
    const auto cached = fixture.CacheRoot /
        GameEngine::ModelThumbnailHandler::MakeModelCacheFileName(guid);
    ASSERT_TRUE(WriteTestPng(cached, 1024, 1024));
    std::filesystem::last_write_time(cached, std::filesystem::last_write_time(source));

    const auto variant = fixture.Root / "Assets" / "props" / "crate.FBX";
    EXPECT_EQ(fixture.Service.GetOrRequest(variant, 128, nullptr), cached.generic_string());
}

TEST(ThumbnailServiceRouting, MaterialDiskCacheDoesNotReplaceLargePreview)
{
    ServiceFixture fixture("materialdisk");
    const auto source = fixture.Root / "Assets" / "surface.material";
    const GameEngine::GUID guid = RegisterSource(fixture, source);
    const auto cached = fixture.CacheRoot /
        GameEngine::ModelThumbnailHandler::MakeMaterialCacheFileName(
            guid, GameEngine::ModelThumbnailHandler::GetPreviewIblEnabled());
    ASSERT_TRUE(WriteTestPng(cached, 1024, 1024));
    EXPECT_EQ(fixture.Service.GetOrRequest(source, 128, nullptr), cached.generic_string());
    EXPECT_NE(fixture.Service.GetOrRequest(source, 512, nullptr), cached.generic_string());
}

TEST(ThumbnailServiceRouting, FullTexturePreviewRetainsRawSourceFallback)
{
    ServiceFixture fixture("fullpreview");
    const auto source = fixture.Root / "Assets" / "large.png";
    ASSERT_TRUE(WriteTestPng(source, 1024, 1024));
    EXPECT_EQ(fixture.Service.GetOrRequest(source, 512, nullptr), "large.png");
}

// The registered texture handler must actually receive texture assets, and its
// cache file must be what later requests resolve to.
TEST(ThumbnailServiceRouting, TextureAssetsReachTheTextureHandler)
{
    ServiceFixture fixture("route");
    const auto source = fixture.Root / "Assets" / "wall.png";
    ASSERT_TRUE(WriteTestPng(source, 1024, 1024));

    Recorder recorder;
    const std::string immediate = fixture.Service.GetOrRequest(source, 128, recorder.Callback());

    // Cold: keep the type icon until the small PNG arrives; never upload the
    // full-resolution source merely to fill a browser cell.
    EXPECT_TRUE(immediate.empty());

    ASSERT_TRUE(recorder.WaitForCount(1));
    const auto expected =
        fixture.CacheRoot / TextureThumbnailHandler::MakeCacheFileName(source);
    EXPECT_EQ(recorder.Results[0], expected.generic_string());
    EXPECT_TRUE(std::filesystem::exists(expected));

    // Warm: the request path now resolves to the thumbnail, not the source.
    const std::string warm = fixture.Service.GetOrRequest(source, 128, nullptr);
    EXPECT_EQ(warm, expected.generic_string());
}

// An image no larger than the tile copy is its own thumbnail. A surface that builds its tile again asks
// again, and the repeat is answered through the callback as the first request was, with the source.
TEST(ThumbnailServiceRouting, ARepeatedRequestForASmallImageIsAnsweredThroughTheCallback)
{
    ServiceFixture fixture("smallrepeat");
    const auto source = fixture.Root / "Assets" / "capture.png";
    ASSERT_TRUE(WriteTestPng(source, 320, 180));

    Recorder first;
    fixture.Service.GetOrRequest(source, 64, first.Callback());
    ASSERT_TRUE(first.WaitForCount(1));
    EXPECT_EQ(first.Results[0], "capture.png");

    Recorder repeat;
    fixture.Service.GetOrRequest(source, 64, repeat.Callback());
    ASSERT_TRUE(repeat.WaitForCount(1, std::chrono::seconds(2))) << "the repeated request was never answered";
    EXPECT_EQ(repeat.Results[0], "capture.png");
}

// A video in a folder whose name holds a Greek and a Hebrew letter, which no single-byte code page holds together,
// is asked for with no throw, and its extraction ends with one answer: empty, because the file is not a video.
TEST(VideoThumbnailHandler, AVideoInAFolderWithLettersOfTwoScriptsIsRequestedWithNoThrow)
{
    const auto root = MakeTempRoot("videoutf8");
    const auto source = root / "Assets" / GameEngine::PathFromUtf8("\xCE\xA9\xD7\x90") / "clip.mp4";
    std::filesystem::create_directories(source.parent_path());
    std::ofstream(source, std::ios::binary) << "not a video";

    Recorder answered;
    {
        // Declared after what its jobs use, so that its destructor ends them while those still exist.
        JobSystem::WorkStealingThreadPool pool{1};
        VideoThumbnailHandler handler(pool);
        handler.SetCacheRoot(root / "Thumbnails");
        std::string immediate;
        EXPECT_NO_THROW(immediate = handler.GetOrRequest(source, 128, answered.Callback()));
        EXPECT_TRUE(immediate.empty());
        ASSERT_TRUE(answered.WaitForCount(1)) << "the extraction never answered";
    }
    ASSERT_EQ(answered.Results.size(), 1u);
    EXPECT_TRUE(answered.Results[0].empty());
}

// A request for a video repeated while the first request's frame is extracted waits for that extraction:
// each of the two is answered exactly once, when it ends, and a request after the end starts its own. The
// only worker of the pool is held until both requests are made, so the second one meets the extraction.
TEST(VideoThumbnailHandler, ARequestRepeatedDuringAnExtractionIsAnsweredOnceWhenItEnds)
{
    const auto root = MakeTempRoot("videorepeat");
    const auto source = root / "Assets" / "clip.mp4";
    std::filesystem::create_directories(source.parent_path());
    std::ofstream(source, std::ios::binary) << "not a video";

    Recorder first;
    Recorder repeat;
    Recorder after;
    std::mutex holdMutex;
    std::condition_variable holdChanged;
    bool workerHeld = false;
    bool workerReleased = false;
    {
        // Declared after what its jobs use, so that its destructor ends them while those still exist.
        JobSystem::WorkStealingThreadPool pool{1};
        pool.EnqueueWork(
            [&]()
            {
                std::unique_lock lock(holdMutex);
                workerHeld = true;
                holdChanged.notify_all();
                holdChanged.wait_for(lock, std::chrono::seconds(10), [&]() { return workerReleased; });
            });
        {
            std::unique_lock lock(holdMutex);
            ASSERT_TRUE(holdChanged.wait_for(lock, std::chrono::seconds(10), [&]() { return workerHeld; }));
        }
        VideoThumbnailHandler handler(pool);
        handler.SetCacheRoot(root / "Thumbnails");
        EXPECT_TRUE(handler.GetOrRequest(source, 128, first.Callback()).empty());
        EXPECT_TRUE(handler.GetOrRequest(source, 128, repeat.Callback()).empty());
        {
            const std::lock_guard lock(holdMutex);
            workerReleased = true;
        }
        holdChanged.notify_all();
        ASSERT_TRUE(first.WaitForCount(1));
        ASSERT_TRUE(repeat.WaitForCount(1)) << "the repeated request was never answered";
        EXPECT_TRUE(handler.GetOrRequest(source, 128, after.Callback()).empty());
        ASSERT_TRUE(after.WaitForCount(1)) << "a request after the extraction ended was never answered";
    }
    EXPECT_EQ(first.Results.size(), 1u);
    EXPECT_EQ(repeat.Results.size(), 1u);
    EXPECT_EQ(after.Results.size(), 1u);
    EXPECT_EQ(repeat.Results[0], first.Results[0]);
}

// A .prefab file has no tile until the prefab handler is registered; then the service serves its glyph.
TEST(ThumbnailServiceRouting, PrefabFilesReachThePrefabHandler)
{
    ServiceFixture fixture("prefab");
    const auto source = fixture.Root / "Assets" / "Crate.prefab";
    EXPECT_TRUE(fixture.Service.GetOrRequest(source, 128, nullptr).empty());

    fixture.Service.RegisterHandler(GameEngine::AssetType::Prefab,
                                    std::make_unique<GameEngine::Editor::PrefabThumbnailHandler>());
    EXPECT_EQ(fixture.Service.GetOrRequest(source, 128, nullptr),
              GameEngine::Editor::PrefabThumbnailHandler::kGlyphPath);
}

// SetCacheRoot must reach a handler registered before it, and one registered
// after it — the propagation is what makes the cache work at all.
TEST(ThumbnailServiceRouting, CacheRootReachesHandlersRegisteredEitherSide)
{
    const auto root = MakeTempRoot("cacheroot");
    const auto cacheRoot = root / "Thumbnails";
    // Large enough to be worth a thumbnail: a source already at or below
    // kThumbLongEdge is declined, which would make this test pass on the
    // fallback path without ever exercising the cache root.
    const auto source = root / "Assets" / "late.png";
    ASSERT_TRUE(WriteTestPng(source, 1024, 1024));

    // Declared first: the handler's destructor waits for in-flight decodes on this pool.
    JobSystem::WorkStealingThreadPool pool{2};
    AssetManager assets;
    ThumbnailService service(&assets);
    service.SetAssetsRoot(root / "Assets");

    // Cache root first, handler second.
    service.SetCacheRoot(cacheRoot);
    service.RegisterHandler(GameEngine::AssetType::Texture,
                            std::make_unique<TextureThumbnailHandler>(pool));

    Recorder recorder;
    service.GetOrRequest(source, 128, recorder.Callback());
    ASSERT_TRUE(recorder.WaitForCount(1));
    EXPECT_EQ(recorder.Results[0],
              (cacheRoot / TextureThumbnailHandler::MakeCacheFileName(source)).generic_string());
}

// Panels call GetOrRequest per cell per rebuild. The routing diagnostic must
// cost one line per path, not one per call — the interactive editor runs the
// logger at Debug, so demoting the level alone would not have stopped it.
TEST(ThumbnailServiceRouting, RequestPathLogsOncePerPathNotPerCall)
{
    LogCounter counter("ThumbnailService::GetOrRequest");

    ServiceFixture fixture("logspam");
    const auto source = fixture.Root / "Assets" / "repeat.png";
    ASSERT_TRUE(WriteTestPng(source, 128, 128));

    constexpr int kCalls = 40;
    for (int i = 0; i < kCalls; ++i)
        fixture.Service.GetOrRequest(source, 128, nullptr);

    EXPECT_EQ(counter.Count(), 1);
}

// A second distinct path is still worth a line: the memo suppresses repeats,
// not the diagnostic itself.
TEST(ThumbnailServiceRouting, EachDistinctPathStillLogsOnce)
{
    LogCounter counter("ThumbnailService::GetOrRequest");

    ServiceFixture fixture("logdistinct");
    for (int i = 0; i < 5; ++i)
    {
        const auto source = fixture.Root / "Assets" / ("m" + std::to_string(i) + ".material");
        for (int call = 0; call < 4; ++call)
            fixture.Service.GetOrRequest(source, 128, nullptr);
    }

    EXPECT_EQ(counter.Count(), 5);
}

// The asset browser states a folder bake's progress while it runs and its
// outcome after: failures named as such (inline when there are two or fewer)
// rather than folded into "already current", and files the database lists but
// the disk lacks named with what to do about them.
TEST(FolderBakeReport, DescribesProgressThenOutcome)
{
    using GameEngine::DescribeFolderBakeReport;
    GameEngine::FolderBakeReport report;
    EXPECT_EQ(DescribeFolderBakeReport(report), "");
    report.Queued = 333;
    report.Generated = 10;
    report.AlreadyCurrent = 100;
    report.Failed = {"Props/a.fbx"};
    report.Running = true;
    EXPECT_EQ(DescribeFolderBakeReport(report), "Generating thumbnails: 111 of 333");

    report.Running = false;
    report.Generated = 232;
    report.Failed = {"Props/a.fbx", "Props/b.fbx"};
    report.MissingFromDisk = {"Props/c.fbx"};
    EXPECT_EQ(DescribeFolderBakeReport(report),
              "Thumbnails: 232 generated, 100 already current. Could not generate a.fbx and b.fbx; the log says why. "
              "c.fbx is not on disk: refresh the folder");

    report.Failed = {"1.fbx", "2.fbx", "3.fbx"};
    report.MissingFromDisk = {"4.fbx", "5.fbx", "6.fbx"};
    EXPECT_EQ(DescribeFolderBakeReport(report),
              "Thumbnails: 232 generated, 100 already current. 3 could not be generated; the log names them and "
              "says why. 3 listed files are not on disk: refresh the folder");
}

// The status line names files whose names hold Hebrew letters and a CJK letter, which no single-byte Windows code
// page holds together, in UTF-8. Without UTF-8 as the active code page, a conversion through the code page throws.
TEST(FolderBakeReport, NamesFilesOutsideTheCodePageInUtf8)
{
    GameEngine::FolderBakeReport report;
    report.Queued = 2;
    report.Generated = 1;
    // The folder: four Hebrew letters. The model: a CJK letter and four Hebrew letters.
    report.Failed = {std::filesystem::path("Assets") / GameEngine::PathFromUtf8("\xD7\x90\xD7\x91\xD7\x92\xD7\x93") /
                     GameEngine::PathFromUtf8("\xE4\xB8\xAD\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D.fbx")};
    EXPECT_EQ(GameEngine::DescribeFolderBakeReport(report),
              "Thumbnails: 1 generated, 0 already current. Could not generate "
              "\xE4\xB8\xAD\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D.fbx; the log says why");
}

// Tiles served from their PNG queue their models for slot release, and the next
// frame frees the queue even when no window ticks thumbnails (a browser that
// shows only baked tiles never creates one); the queue must not grow per bind.
TEST(ThumbnailServiceRouting, PngServedTilesDoNotPileUpWithoutAThumbnailWindow)
{
    ServiceFixture fixture("modeldiskrelease");
    auto handler = std::make_unique<GameEngine::ModelThumbnailHandler>(&fixture.Assets, nullptr);
    const GameEngine::ModelThumbnailHandler* models = handler.get();
    fixture.Service.RegisterHandler(GameEngine::AssetType::Model, std::move(handler));
    const auto source = fixture.Root / "Assets" / "model.fbx";
    const GameEngine::GUID guid = RegisterSource(fixture, source);
    const auto cached = fixture.CacheRoot / GameEngine::ModelThumbnailHandler::MakeModelCacheFileName(guid);
    ASSERT_TRUE(WriteTestPng(cached, 64, 64));
    std::filesystem::last_write_time(cached, std::filesystem::last_write_time(source));

    for (int bind = 0; bind < 20; ++bind)
        ASSERT_EQ(fixture.Service.GetOrRequest(source, 128, nullptr), cached.generic_string());
    fixture.Service.BeginFrame();

    EXPECT_EQ(models->PendingGridSlotReleaseCount(), 0u);
}

// With no assets root, an image that no handler takes falls back to its absolute path: the empty
// root is a prefix of every path.
TEST(ThumbnailServiceRouting, WithNoAssetsRootAnImageFallsBackToItsAbsolutePath)
{
    AssetManager assets;
    ThumbnailService service(&assets);
    const auto image = MakeTempRoot("noroot") / "Assets" / "icon.png";
    EXPECT_EQ(service.GetOrRequest(image, 64, nullptr), image.generic_string());
}

// The fallback answers UTF-8 text: an image in a folder whose name holds a Greek and a Hebrew letter, which no
// single-byte code page holds together, answers its path below the root, or its absolute path with no root, and the
// request does not throw.
TEST(ThumbnailServiceRouting, AnImageInAFolderWithLettersOfTwoScriptsFallsBackToItsPathAsUtf8)
{
    const auto root = MakeTempRoot("utf8fallback") / "Assets";
    const std::string belowRoot = "\xCE\xA9\xD7\x90/icon.png";
    const auto image = root / GameEngine::PathFromUtf8(belowRoot);
    AssetManager assets;

    ThumbnailService underRoot(&assets);
    underRoot.SetAssetsRoot(root);
    std::string answer;
    EXPECT_NO_THROW(answer = underRoot.GetOrRequest(image, 64, nullptr));
    EXPECT_EQ(answer, belowRoot);

    ThumbnailService noRoot(&assets);
    EXPECT_NO_THROW(answer = noRoot.GetOrRequest(image, 64, nullptr));
    EXPECT_EQ(answer, GameEngine::PathToUtf8(image));
}

// A material in a folder whose name holds four Hebrew letters and a CJK letter, which no single-byte code page holds
// together, gets the engine name of its preview, and the request does not throw. This test is red only on a machine
// whose code page is not UTF-8.
TEST(ThumbnailServiceRouting, AMaterialInAFolderOutsideTheCodePageGetsItsPreviewName)
{
    ServiceFixture fixture("utf8material");
    fixture.Service.RegisterHandler(GameEngine::AssetType::Model,
                                    std::make_unique<GameEngine::ModelThumbnailHandler>(&fixture.Assets, nullptr));
    const auto source = fixture.Root / "Assets" / GameEngine::PathFromUtf8("\xD7\x90\xD7\x91\xD7\x92\xD7\x93\xE4\xB8\xAD") /
                        GameEngine::PathFromUtf8("\xE4\xB8\xAD.material");
    const GameEngine::GUID guid = RegisterSource(fixture, source);

    std::string answer;
    EXPECT_NO_THROW(answer = fixture.Service.GetOrRequest(source, 512, nullptr));
    EXPECT_NE(answer.find(guid.ToCompactString()), std::string::npos) << answer;
}

// A .glsl in the same folder takes the shader-graph branch of the request, and the request does not throw. This test
// is red only on a machine whose code page is not UTF-8.
TEST(ThumbnailServiceRouting, AGlslInAFolderOutsideTheCodePageDoesNotThrow)
{
    ServiceFixture fixture("utf8glsl");
    fixture.Service.RegisterHandler(GameEngine::AssetType::Model,
                                    std::make_unique<GameEngine::ModelThumbnailHandler>(&fixture.Assets, nullptr));
    const auto source = fixture.Root / "Assets" / GameEngine::PathFromUtf8("\xD7\x90\xD7\x91\xD7\x92\xD7\x93\xE4\xB8\xAD") /
                        GameEngine::PathFromUtf8("\xE4\xB8\xAD.glsl");
    RegisterSource(fixture, source);

    EXPECT_NO_THROW(fixture.Service.GetOrRequest(source, 512, nullptr));
}

// A scene's screenshot is named by the FNV-1a 64 of the scene path's native UTF-8 text. On Windows an ASCII scene
// keeps its earlier name; a scene in a folder whose name holds a Greek and a Hebrew letter finds its screenshot,
// and the request does not throw.
TEST(ThumbnailServiceRouting, ASceneInAFolderWithLettersOfTwoScriptsFindsItsScreenshot)
{
    ServiceFixture fixture("utf8scene");
    const auto asciiScene = fixture.Root / "Assets" / "level.scene";
    const auto asciiShot = fixture.CacheRoot /
                           ("scenethumb_" + std::to_string(GameEngine::Hashing::Fnv1a64(asciiScene.string())) + ".png");
    ASSERT_TRUE(WriteTestPng(asciiShot, 4, 4));
    EXPECT_EQ(fixture.Service.GetOrRequest(asciiScene, 128, nullptr), GameEngine::PathToUtf8(asciiShot));

    const auto scene = fixture.Root / "Assets" / GameEngine::PathFromUtf8("\xCE\xA9\xD7\x90") / "level.scene";
    const std::uint64_t sceneHash = GameEngine::Hashing::Fnv1a64(GameEngine::PathToNativeUtf8(scene));
    const auto shot = fixture.CacheRoot / ("scenethumb_" + std::to_string(sceneHash) + ".png");
    ASSERT_TRUE(WriteTestPng(shot, 4, 4));
    std::string answer;
    EXPECT_NO_THROW(answer = fixture.Service.GetOrRequest(scene, 128, nullptr));
    EXPECT_EQ(answer, GameEngine::PathToUtf8(shot));
}

// An image under the assets root answers its path below the root without a leading separator, also
// when relative() fails: a symbolic link loop in the path makes it fail on libc++ and on MSVC's
// library, and then the answer comes from the root prefix of the two absolute paths.
TEST(ThumbnailServiceRouting, AnImageUnderTheRootThatRelativeCannotResolveAnswersTheRestAfterTheRoot)
{
    const auto root = MakeTempRoot("rootprefix") / "Assets";
    std::filesystem::create_directories(root);
    std::error_code ec;
    std::filesystem::create_directory_symlink("loop", root / "loop", ec);
    if (ec)
        GTEST_SKIP() << "symbolic links cannot be made here: " << ec.message();

    AssetManager assets;
    ThumbnailService service(&assets);
    service.SetAssetsRoot(root);
    EXPECT_EQ(service.GetOrRequest(root / "loop" / "icon.png", 64, nullptr), "loop/icon.png");
}

// An image in a sibling folder whose name starts with the root's name ("AssetsOld" beside "Assets") is
// not under the root. With a symbolic link loop in its path relative() fails, and the root prefix arm
// answers nothing instead of the text after the root's name ("Old/loop/icon.png").
TEST(ThumbnailServiceRouting, AnImageInASiblingFolderThatStartsWithTheRootsNameIsNotUnderTheRoot)
{
    const auto parent = MakeTempRoot("rootsibling");
    const auto root = parent / "Assets";
    const auto sibling = parent / "AssetsOld";
    std::filesystem::create_directories(root);
    std::filesystem::create_directories(sibling);
    std::error_code ec;
    std::filesystem::create_directory_symlink("loop", sibling / "loop", ec);
    if (ec)
        GTEST_SKIP() << "symbolic links cannot be made here: " << ec.message();
    const auto image = sibling / "loop" / "icon.png";
    std::error_code relativeError;
    (void)std::filesystem::relative(image, root, relativeError);
    if (!relativeError)
        GTEST_SKIP() << "relative() resolves the loop on this library, so the root prefix arm is not reached";

    AssetManager assets;
    ThumbnailService service(&assets);
    service.SetAssetsRoot(root);
    EXPECT_EQ(service.GetOrRequest(image, 64, nullptr), "");
}

// Each engine name of a model, list model, material, material without image light and lens flare
// thumbnail names its asset: asking for the name starts that asset's load. A name whose prefix is
// not at its start names no asset.
TEST(ThumbnailServiceRouting, EngineThumbnailNamesStartTheLoadOfTheirAsset)
{
    using GameEngine::AssetRequestState;
    using GameEngine::GUID;
    ServiceFixture fixture("enginenames");
    fixture.Service.RegisterHandler(GameEngine::AssetType::Model,
                                    std::make_unique<GameEngine::ModelThumbnailHandler>(&fixture.Assets, nullptr));
    const auto assetsRoot = fixture.Root / "Assets";
    std::filesystem::create_directories(assetsRoot);
    for (const char* file : {"model.fbx", "list.fbx", "surface.material", "unlit.material", "flare.lensflare",
                             "other.material"})
        std::ofstream(assetsRoot / file) << "fixture";
    ASSERT_TRUE(fixture.Assets.Initialize(assetsRoot));

    struct EngineName
    {
        const char* File;
        std::string Prefix;
        std::string Suffix;
    };
    const EngineName names[] = {
        {"model.fbx", "editor_model_thumb_", ""},
        {"list.fbx", "editor_model_thumb_list_", ""},
        {"surface.material", "editor_material_thumb_", ""},
        {"unlit.material", "editor_material_thumb_", "_noibl"},
        {"flare.lensflare", "editor_lensflare_thumb_", ""},
    };
    constexpr uint64_t kWindow = 3;
    for (const EngineName& name : names)
    {
        const GUID guid = fixture.Assets.ResolveAssetGuid(assetsRoot / name.File);
        ASSERT_FALSE(guid.IsNull()) << name.File;
        fixture.Service.EnsureEngineThumbnailRequested(kWindow, name.Prefix + guid.ToCompactString() + name.Suffix);
        EXPECT_NE(fixture.Assets.GetAssetOrRequestLoad(guid).State, AssetRequestState::Loading) << name.File;
    }

    const GUID other = fixture.Assets.ResolveAssetGuid(assetsRoot / "other.material");
    fixture.Service.EnsureEngineThumbnailRequested(kWindow, "x_editor_material_thumb_" + other.ToCompactString());
    EXPECT_EQ(fixture.Assets.GetAssetOrRequestLoad(other).State, AssetRequestState::Loading);
}

// A file the asset database still lists after it left the disk is not queued
// for a folder bake (there is nothing to render, and counting it as a failure
// blamed the bake); the report names it instead.
TEST(ThumbnailServiceRouting, FolderBakeReportsFilesMissingFromDiskInsteadOfQueueingThem)
{
    ServiceFixture fixture("folderbakemissing");
    fixture.Service.RegisterHandler(GameEngine::AssetType::Model,
                                    std::make_unique<GameEngine::ModelThumbnailHandler>(&fixture.Assets, nullptr));
    const auto present = fixture.Root / "Assets" / "Props" / "present.fbx";
    const auto deleted = fixture.Root / "Assets" / "Props" / "deleted.fbx";
    RegisterSource(fixture, present);
    std::filesystem::create_directories(deleted.parent_path());
    std::ofstream(deleted) << "fixture";
    ASSERT_FALSE(fixture.Assets.ResolveAssetGuid(deleted).IsNull());
    std::filesystem::remove(deleted);

    GameEngine::FolderBakeReport last;
    fixture.Service.SetFolderBakeListener([&last](const GameEngine::FolderBakeReport& report) { last = report; });
    EXPECT_EQ(fixture.Service.GenerateFolderThumbnails(fixture.Root / "Assets" / "Props"), 1u);
    EXPECT_EQ(last.Queued, 1u);
    ASSERT_EQ(last.MissingFromDisk.size(), 1u);
    EXPECT_EQ(last.MissingFromDisk[0].filename(), std::filesystem::path("deleted.fbx"));
    fixture.Service.SetFolderBakeListener({});
}

// A Cube LUT preview is named by everything it shows: the same request is the same texture, a
// change of look, intensity, stage, source, size, content or owner is a different one, and the name
// reads back as the request. The look-alone band does not depend on the LUT's intensity or stage,
// so editing them leaves its name alone.
TEST(ThumbnailServiceRouting, CubeLutStripBandsAreKeyedOnWhatTheyShow)
{
    using namespace GameEngine;
    CubeLutStripRequest request{};
    request.Lut = GUID("33333333-3333-3333-3333-333333333333");
    request.Owner = 5;
    request.Intensity = 0.8f;
    request.Look = 2;
    request.Stage = 1;
    request.Source = Rendering::Passes::CubeLutPreviewSource::Probes;
    request.Width = 256;
    request.Height = 12;
    const std::string key = MakeCubeLutStripKey(request);
    ASSERT_FALSE(key.empty());
    EXPECT_EQ(MakeCubeLutStripKey(request), key);

    const auto parsed = ParseCubeLutStripKey("engine:" + key);
    ASSERT_TRUE(parsed.has_value()) << key;
    EXPECT_EQ(parsed->Lut, request.Lut);
    EXPECT_EQ(parsed->Owner, request.Owner);
    EXPECT_FLOAT_EQ(parsed->Intensity, request.Intensity);
    EXPECT_EQ(parsed->Look, request.Look);
    EXPECT_EQ(parsed->Stage, request.Stage);
    EXPECT_EQ(parsed->Source, request.Source);
    EXPECT_EQ(parsed->Width, request.Width);
    EXPECT_EQ(parsed->Height, request.Height);
    EXPECT_EQ(parsed->Content, request.Content);
    EXPECT_EQ(MakeCubeLutStripKey(*parsed), key);

    auto differs = [&](auto mutate) {
        CubeLutStripRequest other = request;
        mutate(other);
        return MakeCubeLutStripKey(other) != key;
    };
    EXPECT_TRUE(differs([](CubeLutStripRequest& r) { r.Look = 1; }));
    EXPECT_TRUE(differs([](CubeLutStripRequest& r) { r.Intensity = 0.5f; }));
    EXPECT_TRUE(differs([](CubeLutStripRequest& r) { r.Stage = 0; }));
    EXPECT_TRUE(differs([](CubeLutStripRequest& r) { r.Source = Rendering::Passes::CubeLutPreviewSource::Ramp; }));
    EXPECT_TRUE(differs([](CubeLutStripRequest& r) { r.Width = 64; }));
    EXPECT_TRUE(differs([](CubeLutStripRequest& r) { r.Owner = 6; }));
    EXPECT_TRUE(differs([](CubeLutStripRequest& r) { r.Content = CubeLutStripContent::Sheet; }));
    EXPECT_TRUE(differs([](CubeLutStripRequest& r) { r.Lut = GUID("44444444-4444-4444-4444-444444444444"); }));

    CubeLutStripRequest lookAlone = request;
    lookAlone.Content = CubeLutStripContent::LookAlone;
    CubeLutStripRequest lookAloneEdited = lookAlone;
    lookAloneEdited.Intensity = 0.25f;
    lookAloneEdited.Stage = 0;
    EXPECT_EQ(MakeCubeLutStripKey(lookAloneEdited), MakeCubeLutStripKey(lookAlone));

    CubeLutStripRequest none = request;
    none.Lut = GUID{};
    EXPECT_TRUE(MakeCubeLutStripKey(none).empty()) << "no LUT, no strip";
    EXPECT_FALSE(ParseCubeLutStripKey("engine:cubelut-strip-unknown").has_value());
    EXPECT_FALSE(ParseCubeLutStripKey("engine:model-thumb-1").has_value());

    // Nothing renders without a device.
    ThumbnailService service(nullptr);
    service.RegisterHandler(AssetType::CubeLut, std::make_unique<CubeLutThumbnailHandler>(nullptr, nullptr));
    constexpr uint64_t kWindow = 7;
    service.EnsureEngineThumbnailRequested(kWindow, "engine:" + key);
    EXPECT_FALSE(service.IsEngineThumbnailReadyForWindow(kWindow, "engine:" + key));
}

// Tuning a LUT never grows a window's textures: each inspector field holds one live texture per
// band (content, source and size), and a new value retires the one it replaced. Asset thumbnails,
// keyed by asset and size, are never retired.
TEST(ThumbnailServiceRouting, CubeLutStripEditsRetireTheTexturesTheyReplace)
{
    using namespace GameEngine;
    CubeLutStripBands bands;
    CubeLutStripRequest request{};
    request.Lut = GUID("33333333-3333-3333-3333-333333333333");
    request.Owner = 9;

    request.Content = CubeLutStripContent::LookAlone;
    ASSERT_TRUE(bands.Open(MakeCubeLutStripKey(request)));
    constexpr int kCommits = 40;
    request.Content = CubeLutStripContent::WithLut;
    for (int i = 0; i < kCommits; ++i)
    {
        request.Intensity = static_cast<float>(i) / static_cast<float>(kCommits);
        ASSERT_TRUE(bands.Open(MakeCubeLutStripKey(request)));
        ASSERT_TRUE(bands.Open(MakeCubeLutStripKey(request))) << "reopening a live texture";
    }
    EXPECT_EQ(bands.Live().size(), 2u) << "one look-alone and one with-LUT texture for the field";
    EXPECT_EQ(bands.TakeRetired().size(), static_cast<size_t>(kCommits - 1));
    EXPECT_TRUE(bands.TakeRetired().empty());

    // Another inspector showing the same LUT at the same size is another owner: it retires nothing.
    CubeLutStripRequest otherOwner = request;
    otherOwner.Owner = 10;
    ASSERT_TRUE(bands.Open(MakeCubeLutStripKey(otherOwner)));
    EXPECT_EQ(bands.Live().size(), 3u);
    EXPECT_TRUE(bands.TakeRetired().empty()) << "two inspectors do not retire each other's textures";
    EXPECT_EQ(bands.TakeAll().size(), 3u);
    request.Content = CubeLutStripContent::LookAlone;
    ASSERT_TRUE(bands.Open(MakeCubeLutStripKey(request)));
    request.Content = CubeLutStripContent::WithLut;
    ASSERT_TRUE(bands.Open(MakeCubeLutStripKey(request)));

    // The field's probe band and its enlarged view's ramp band are other slots: neither retires
    // the ramp band beside it.
    CubeLutStripRequest probes = request;
    probes.Source = Rendering::Passes::CubeLutPreviewSource::Probes;
    ASSERT_TRUE(bands.Open(MakeCubeLutStripKey(probes)));
    CubeLutStripRequest enlarged = request;
    enlarged.Width = 1024;
    enlarged.Height = 28;
    ASSERT_TRUE(bands.Open(MakeCubeLutStripKey(enlarged)));
    EXPECT_EQ(bands.Live().size(), 4u);
    EXPECT_TRUE(bands.TakeRetired().empty());
    EXPECT_EQ(bands.TakeAll().size(), 4u);
    request.Content = CubeLutStripContent::LookAlone;
    ASSERT_TRUE(bands.Open(MakeCubeLutStripKey(request)));
    request.Content = CubeLutStripContent::WithLut;
    ASSERT_TRUE(bands.Open(MakeCubeLutStripKey(request)));

    // Two asset thumbnails at two sizes stay live beside the field's two.
    CubeLutStripRequest thumbnail{};
    thumbnail.Lut = request.Lut;
    thumbnail.Content = CubeLutStripContent::Sheet;
    thumbnail.Width = thumbnail.Height = 128;
    ASSERT_TRUE(bands.Open("engine:" + MakeCubeLutStripKey(thumbnail)));
    thumbnail.Width = 448;
    thumbnail.Height = 112;
    ASSERT_TRUE(bands.Open(MakeCubeLutStripKey(thumbnail)));
    EXPECT_EQ(bands.Live().size(), 4u);
    EXPECT_TRUE(bands.TakeRetired().empty());

    EXPECT_FALSE(bands.Open("engine:cubelut-strip-unknown"));
    EXPECT_EQ(bands.TakeAll().size(), 4u);
    EXPECT_TRUE(bands.Live().empty());
}

// End-to-end: an undecodable image (both garbage bytes under a .png name and a small PNG
// whose header is valid but whose pixels do not decode) answers empty through ThumbnailService
// at both tile and larger sizes, emits one warning naming the file and reason, and drives
// Editor::ShowThumbnail to mark its UI element unavailable instead of binding the broken file.
TEST(ThumbnailServiceRouting, UndecodableImagesMarkElementUnavailableWithOneWarning)
{
    ServiceFixture fixture("undecodable-fallback");
    const auto garbage = fixture.Root / "Assets" / "garbage.png";
    const auto smallCorrupt = fixture.Root / "Assets" / "small-corrupt.png";
    std::filesystem::create_directories(garbage.parent_path());
    {
        std::ofstream out(garbage, std::ios::binary | std::ios::trunc);
        out << "not a real png";
    }
    ASSERT_TRUE(WriteTestPng(smallCorrupt, 64, 64));
    {
        std::vector<uint8_t> bytes;
        {
            std::ifstream in(smallCorrupt, std::ios::binary);
            ASSERT_TRUE(in);
            bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        ASSERT_GT(bytes.size(), 80u);
        bytes.resize(bytes.size() / 2);
        std::ofstream out(smallCorrupt, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        ASSERT_TRUE(out.good());
    }

    const std::string garbageUtf8 = GameEngine::PathToUtf8(garbage);
    const std::string smallCorruptUtf8 = GameEngine::PathToUtf8(smallCorrupt);
    std::vector<std::string> warnings;
    const GameEngine::TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);

    auto ui = std::make_unique<GameEngine::UIManager>(nullptr);
    auto root = std::make_unique<GameEngine::UIElement>();
    auto garbageBox = std::make_unique<GameEngine::UIElement>();
    auto corruptBox = std::make_unique<GameEngine::UIElement>();
    GameEngine::UIElement* garbageEl = garbageBox.get();
    GameEngine::UIElement* corruptEl = corruptBox.get();
    root->AddChild(std::move(garbageBox));
    root->AddChild(std::move(corruptBox));
    ui->SetRoot(std::move(root));

    GameEngine::Editor::ShowThumbnail(fixture.Service, 0, *garbageEl, garbage, 64);
    GameEngine::Editor::ShowThumbnail(fixture.Service, 0, *corruptEl, smallCorrupt, 64);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while ((garbageEl->HasClass(GameEngine::Editor::kThumbnailPendingClass) ||
            corruptEl->HasClass(GameEngine::Editor::kThumbnailPendingClass)) &&
           std::chrono::steady_clock::now() < deadline)
    {
        ui->DrainDeferredActionsOnce();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ui->DrainDeferredActionsOnce();

    EXPECT_FALSE(garbageEl->HasClass(GameEngine::Editor::kThumbnailPendingClass));
    EXPECT_TRUE(garbageEl->HasClass(GameEngine::Editor::kThumbnailUnavailableClass));
    EXPECT_FALSE(garbageEl->Style().Get(GameEngine::Style::BackgroundImage).has_value());

    EXPECT_FALSE(corruptEl->HasClass(GameEngine::Editor::kThumbnailPendingClass));
    EXPECT_TRUE(corruptEl->HasClass(GameEngine::Editor::kThumbnailUnavailableClass))
        << "small valid-header PNG with corrupt pixels must fall back to unavailable";
    EXPECT_FALSE(corruptEl->Style().Get(GameEngine::Style::BackgroundImage).has_value())
        << "undecodable small PNG must not bind its raw source path";

    // Larger requests (>128 px) for an undecodable image also answer empty instead of returning
    // the raw broken path.
    Recorder largerGarbage;
    EXPECT_TRUE(fixture.Service.GetOrRequest(garbage, 256, largerGarbage.Callback()).empty());
    ASSERT_TRUE(largerGarbage.WaitForCount(1));
    EXPECT_TRUE(largerGarbage.Results[0].empty());

    Recorder largerCorrupt;
    EXPECT_TRUE(fixture.Service.GetOrRequest(smallCorrupt, 256, largerCorrupt.Callback()).empty());
    ASSERT_TRUE(largerCorrupt.WaitForCount(1));
    EXPECT_TRUE(largerCorrupt.Results[0].empty());

    Logger::Log::Flush();
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(warnings, garbageUtf8), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(warnings, smallCorruptUtf8), 1u);
}

TEST(ThumbnailServiceRouting, AacFilesDoNotReceiveTheAudioThumbnailIcon)
{
    ServiceFixture fixture("aac-icon");
    const std::filesystem::path wavPath = fixture.Root / "Assets" / "track.wav";
    const std::filesystem::path aacPath = fixture.Root / "Assets" / "track.aac";
    const std::filesystem::path m4aPath = fixture.Root / "Assets" / "track.m4a";

    EXPECT_EQ(fixture.Service.GetOrRequest(wavPath, 64, nullptr), "Icons/music-note-icon@64px.svg");
    EXPECT_TRUE(fixture.Service.GetOrRequest(aacPath, 64, nullptr).empty());
    EXPECT_TRUE(fixture.Service.GetOrRequest(m4aPath, 64, nullptr).empty());
}

TEST(ThumbnailServiceRouting, FallbackIconsFollowAssetTypeExtensionMap)
{
    ServiceFixture fixture("fallback-ext-map");
    const std::filesystem::path assets = fixture.Root / "Assets";

    // Models follow AssetType::Model (.fbx, .blend) and exclude unmapped extensions (.dae, .3ds).
    EXPECT_EQ(fixture.Service.GetOrRequest(assets / "prop.fbx", 64, nullptr), "Icons/3d.svg");
    EXPECT_EQ(fixture.Service.GetOrRequest(assets / "prop.blend", 64, nullptr), "Icons/3d.svg");
    EXPECT_TRUE(fixture.Service.GetOrRequest(assets / "prop.dae", 64, nullptr).empty());
    EXPECT_TRUE(fixture.Service.GetOrRequest(assets / "prop.3ds", 64, nullptr).empty());

    // Video follows AssetType::Video.
    EXPECT_EQ(fixture.Service.GetOrRequest(assets / "clip.mp4", 64, nullptr), "Icons/videocam.svg");
    EXPECT_EQ(fixture.Service.GetOrRequest(assets / "clip.webm", 64, nullptr), "Icons/videocam.svg");

    // Large image previews (>128 px) follow AssetType::Texture (.ktx2, .exr) and exclude unmapped formats (.dds, .gif, .webp).
    EXPECT_EQ(fixture.Service.GetOrRequest(assets / "albedo.ktx2", 512, nullptr), "albedo.ktx2");
    EXPECT_EQ(fixture.Service.GetOrRequest(assets / "sky.exr", 512, nullptr), "sky.exr");
    EXPECT_TRUE(fixture.Service.GetOrRequest(assets / "albedo.dds", 512, nullptr).empty());
    EXPECT_TRUE(fixture.Service.GetOrRequest(assets / "albedo.dds", 64, nullptr).empty());
    EXPECT_TRUE(fixture.Service.GetOrRequest(assets / "anim.gif", 512, nullptr).empty());
    EXPECT_TRUE(fixture.Service.GetOrRequest(assets / "photo.webp", 512, nullptr).empty());
}
