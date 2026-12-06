#include "Engine/UI/FontResolver.h"

#include "AssetCore/Asset.h"
#include "Assets/AssetRegistry.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestTempDir.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Engine::UI;
namespace fs = std::filesystem;

namespace
{

class FontResolverTests : public ::testing::Test
{
  protected:
    void SetUp() override { ASSERT_TRUE(m_Registry.Initialize()); }
    void TearDown() override { m_Registry.Shutdown(); }

    AssetMetadata RegisterFont(const char* filename, const char* name)
    {
        const fs::path path = m_Root.Path() / filename;
        std::ofstream file(path, std::ios::binary);
        file << "font bytes";
        file.close();
        EXPECT_TRUE(file.good());

        AssetMetadata metadata(GUID::Generate(), AssetType::Font, path);
        metadata.Name = name;
        EXPECT_TRUE(m_Registry.RegisterAssetMetadata(metadata));
        AssetMetadata registered;
        EXPECT_TRUE(m_Registry.TryGetAssetMetadata(metadata.Guid, registered));
        EXPECT_EQ(registered.Name, name);
        EXPECT_TRUE(fs::exists(registered.Path));
        return registered;
    }

    void ExpectResolved(const FontFamilyIndex& index, const AssetMetadata& font,
                        const std::string& family, int weight = 400,
                        FontStyle style = FontStyle::Normal)
    {
        fs::path resolved;
        GUID guid;
        ASSERT_TRUE(index.TryResolveFontAssetPath(family, weight, style, resolved, nullptr, &guid))
            << family;
        EXPECT_EQ(resolved, font.Path);
        EXPECT_EQ(guid, font.Guid);
    }

    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge_font_family")};
    AssetRegistry m_Registry;
};

TEST_F(FontResolverTests, SpacedFamilyUsesPreservedAssetName)
{
    const auto font = RegisterFont("robotomono-regular.ttf", "RobotoMono-Regular");
    ASSERT_EQ(font.Path.filename().string(), "robotomono-regular.ttf");
    FontFamilyIndex index(m_Registry);
    index.Rebuild();

    ExpectResolved(index, font, "Roboto Mono");
    ExpectResolved(index, font, "  \"ROBOTO   MONO\"  ");
    ExpectResolved(index, font, "RobotoMono");
    ExpectResolved(index, font, "RobotoMono-Regular");
}

TEST_F(FontResolverTests, MixedCasePathResolvesTheSameFamilyAliases)
{
    const auto font = RegisterFont("RobotoMono-Regular.ttf", "RobotoMono-Regular");
    FontFamilyIndex index(m_Registry);
    index.Rebuild();

    ExpectResolved(index, font, "Roboto Mono");
    ExpectResolved(index, font, "RobotoMono");
    ExpectResolved(index, font, "RobotoMono-Regular");
}

TEST_F(FontResolverTests, SpacedFamilySelectsTheRequestedWeightAndStyle)
{
    const std::array fonts{
        RegisterFont("robotomono-regular.ttf", "RobotoMono-Regular"),
        RegisterFont("robotomono-bold.ttf", "RobotoMono-Bold"),
        RegisterFont("robotomono-italic.ttf", "RobotoMono-Italic"),
        RegisterFont("robotomono-bolditalic.ttf", "RobotoMono-BoldItalic")};
    FontFamilyIndex index(m_Registry);
    index.Rebuild();

    ExpectResolved(index, fonts[0], "Roboto Mono", 400, FontStyle::Normal);
    ExpectResolved(index, fonts[1], "Roboto Mono", 700, FontStyle::Normal);
    ExpectResolved(index, fonts[2], "Roboto Mono", 400, FontStyle::Italic);
    ExpectResolved(index, fonts[3], "Roboto Mono", 700, FontStyle::Italic);
}

TEST_F(FontResolverTests, ResolverReadsTheRegisteredFileForASpacedFamily)
{
    const auto font = RegisterFont("robotomono-regular.ttf", "RobotoMono-Regular");
    FontResolver resolver(m_Registry);
    resolver.SetAllowSystemFonts(false);
    EXPECT_TRUE(resolver.TryIsFamilyResolvable("Roboto Mono"));

    FontBytes bytes;
    int callbackCount = 0;
    resolver.ResolveAsync("Roboto Mono", 400, FontStyle::Normal, FontVariant::Normal,
                          [&bytes, &callbackCount](FontBytes result)
                          {
                              bytes = std::move(result);
                              ++callbackCount;
                          });

    EXPECT_EQ(callbackCount, 1);
    EXPECT_EQ(std::string(bytes.bytes.begin(), bytes.bytes.end()), "font bytes");
    EXPECT_EQ(bytes.assetGuid, font.Guid);
    EXPECT_EQ(bytes.faceIndex, 0);
}

// Only ends a failed run: the tests wait on events, never on a clock.
constexpr std::chrono::seconds kPatience{30};

// Holds the font read in the file read queue's test hook and keeps what the callback got.
class HeldFontRead
{
  public:
    void Hold(const ::JobSystem::WorkStealingThreadPool& pool)
    {
        std::unique_lock lock(m_Mutex);
        m_Entered = true;
        m_EnteredOnComputeWorker = ::JobSystem::WorkStealingThreadPool::IsComputeWorkerOf(&pool);
        m_Changed.notify_all();
        m_Changed.wait(lock, [this] { return m_Released; });
    }

    void Release()
    {
        std::lock_guard lock(m_Mutex);
        m_Released = true;
        m_Changed.notify_all();
    }

    void Deliver(const FontBytes& font)
    {
        std::lock_guard lock(m_Mutex);
        ++m_Callbacks;
        m_Bytes.assign(font.bytes.begin(), font.bytes.end());
        m_Changed.notify_all();
    }

    bool WaitForReadOrCallback()
    {
        std::unique_lock lock(m_Mutex);
        return m_Changed.wait_for(lock, kPatience, [this] { return m_Entered || m_Callbacks > 0; });
    }

    bool WaitForCallback()
    {
        std::unique_lock lock(m_Mutex);
        return m_Changed.wait_for(lock, kPatience, [this] { return m_Callbacks > 0; });
    }

    bool Entered()
    {
        std::lock_guard lock(m_Mutex);
        return m_Entered;
    }

    bool EnteredOnComputeWorker()
    {
        std::lock_guard lock(m_Mutex);
        return m_EnteredOnComputeWorker;
    }

    int Callbacks()
    {
        std::lock_guard lock(m_Mutex);
        return m_Callbacks;
    }

    std::string Bytes()
    {
        std::lock_guard lock(m_Mutex);
        return m_Bytes;
    }

  private:
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    bool m_Entered = false;
    bool m_EnteredOnComputeWorker = false;
    bool m_Released = false;
    int m_Callbacks = 0;
    std::string m_Bytes;
};

// Lets the held read go when a test ends early, so the queue's blocking thread does not wait forever.
struct ReleaseAtExit
{
    HeldFontRead& Read;
    ~ReleaseAtExit() { Read.Release(); }
};

// The font read is a request to the file read queue: while the queue holds the read, the pool's
// only compute worker runs other work, and the bytes arrive after the read is let go.
TEST_F(FontResolverTests, FontReadWaitsInTheFileReadQueueNotOnAComputeWorker)
{
    RegisterFont("robotomono-regular.ttf", "RobotoMono-Regular");

    // Declared before the pool: its jobs use them.
    HeldFontRead held;
    std::promise<void> otherJobRan;
    ::JobSystem::WorkStealingThreadPool pool(1);
    GameEngine::FileSystem::FileReadQueue reads(pool);
    reads.SetBeforeReadHookForTests([&held, &pool](const GameEngine::FileSystem::FileRead&) { held.Hold(pool); });
    ReleaseAtExit releaseAtExit{held};
    FontResolver resolver(m_Registry, &reads);
    resolver.SetAllowSystemFonts(false);

    resolver.ResolveAsync("Roboto Mono", 400, FontStyle::Normal, FontVariant::Normal,
                          [&held](FontBytes font) { held.Deliver(font); });

    ASSERT_TRUE(held.WaitForReadOrCallback());
    ASSERT_TRUE(held.Entered()) << "the font was read outside the file read queue";
    EXPECT_FALSE(held.EnteredOnComputeWorker()) << "the queue read the font on a compute worker";
    pool.EnqueueWork([&otherJobRan] { otherJobRan.set_value(); });
    EXPECT_EQ(otherJobRan.get_future().wait_for(kPatience), std::future_status::ready)
        << "the held font read kept the only compute worker";
    EXPECT_EQ(held.Callbacks(), 0) << "the callback ran before the read was let go";

    held.Release();
    ASSERT_TRUE(held.WaitForCallback());
    EXPECT_EQ(held.Callbacks(), 1);
    EXPECT_EQ(held.Bytes(), "font bytes");
}

// A resolver destroyed while its read is held gives the waiting callback no bytes at once, and the
// read that ends after it gives the callback no second call.
TEST_F(FontResolverTests, ResolverDestroyedWithItsReadHeldGivesNoBytesOnce)
{
    RegisterFont("robotomono-regular.ttf", "RobotoMono-Regular");

    HeldFontRead held;
    {
        ::JobSystem::WorkStealingThreadPool pool(1);
        GameEngine::FileSystem::FileReadQueue reads(pool);
        reads.SetBeforeReadHookForTests([&held, &pool](const GameEngine::FileSystem::FileRead&) { held.Hold(pool); });
        ReleaseAtExit releaseAtExit{held};
        {
            FontResolver resolver(m_Registry, &reads);
            resolver.SetAllowSystemFonts(false);
            resolver.ResolveAsync("Roboto Mono", 400, FontStyle::Normal, FontVariant::Normal,
                                  [&held](FontBytes font) { held.Deliver(font); });
            ASSERT_TRUE(held.WaitForReadOrCallback());
            ASSERT_TRUE(held.Entered()) << "the font was read outside the file read queue";
        }
        EXPECT_EQ(held.Callbacks(), 1) << "the destroyed resolver left its callback waiting";
        EXPECT_EQ(held.Bytes(), "");
        held.Release();
    }
    // The pool's destructor returns only after the read job and its continuation ran. A call into the
    // destroyed resolver that makes no second callback is seen only by a sanitizer run.
    EXPECT_EQ(held.Callbacks(), 1) << "the read that ended later gave the callback a second call";
}

// Holds the two plain reads at Paths in the file read queue's test hook, so they take both read slots,
// and notes whether the queue opened the font file.
class HeldPlainReads
{
  public:
    std::array<fs::path, 2> Paths;

    void BeforeRead(const GameEngine::FileSystem::FileRead& read)
    {
        std::unique_lock lock(m_Mutex);
        if (read.Path->filename() == "robotomono-regular.ttf")
            m_FontRead = true;
        for (std::size_t index = 0; index < Paths.size(); ++index)
            if (read.Path == &Paths[index])
            {
                ++m_Held;
                m_Changed.notify_all();
                m_Changed.wait(lock, [this, index] { return m_Released[index]; });
            }
    }

    bool WaitForBothHeld()
    {
        std::unique_lock lock(m_Mutex);
        return m_Changed.wait_for(lock, kPatience, [this] { return m_Held == 2; });
    }

    void Release(std::size_t index)
    {
        std::lock_guard lock(m_Mutex);
        m_Released[index] = true;
        m_Changed.notify_all();
    }

    bool FontRead()
    {
        std::lock_guard lock(m_Mutex);
        return m_FontRead;
    }

  private:
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    int m_Held = 0;
    std::array<bool, 2> m_Released{};
    bool m_FontRead = false;
};

// A resolver destroyed before the queue starts its read cancels the read: the queue never opens the font
// file, and the callback gets no bytes once. One held plain read keeps one slot, so the font's read job
// ends before a later Background read's job starts.
TEST_F(FontResolverTests, ResolverDestroyedBeforeItsReadStartsCancelsTheRead)
{
    using GameEngine::FileSystem::FileRead;
    using GameEngine::FileSystem::FileReadResult;
    RegisterFont("robotomono-regular.ttf", "RobotoMono-Regular");
    const fs::path plainFile = m_Root.Path() / "plain.bin";
    std::ofstream(plainFile, std::ios::binary) << "plain";

    // Declared before the pool: its jobs use them.
    HeldFontRead font;
    HeldPlainReads plain;
    plain.Paths = {plainFile, plainFile};
    std::array<FileRead, 3> reads{FileRead{&plain.Paths[0], 0, 5}, FileRead{&plain.Paths[1], 0, 5}, FileRead{&plainFile, 0, 5}};
    std::array<FileReadResult, 3> results;
    std::promise<void> lastReadEnded;
    std::future<void> lastReadEndedFuture = lastReadEnded.get_future();
    {
        ::JobSystem::WorkStealingThreadPool pool(1);
        GameEngine::FileSystem::FileReadQueue queue(pool);
        queue.SetBeforeReadHookForTests([&plain](const FileRead& read) { plain.BeforeRead(read); });
        struct ReleasePlainAtExit
        {
            HeldPlainReads& Reads;
            ~ReleasePlainAtExit()
            {
                Reads.Release(0);
                Reads.Release(1);
            }
        } releaseAtExit{plain};
        queue.Submit({&reads[0], 1}, {&results[0], 1}, ::JobSystem::JobPriority::Normal, nullptr, [] {});
        queue.Submit({&reads[1], 1}, {&results[1], 1}, ::JobSystem::JobPriority::Normal, nullptr, [] {});
        ASSERT_TRUE(plain.WaitForBothHeld()) << "the two plain reads did not take both read slots";
        {
            FontResolver resolver(m_Registry, &queue);
            resolver.SetAllowSystemFonts(false);
            resolver.ResolveAsync("Roboto Mono", 400, FontStyle::Normal, FontVariant::Normal,
                                  [&font](FontBytes bytes) { font.Deliver(bytes); });
        }
        EXPECT_EQ(font.Callbacks(), 1) << "the destroyed resolver left its callback waiting";

        queue.Submit({&reads[2], 1}, {&results[2], 1}, ::JobSystem::JobPriority::Background, nullptr,
                     [&lastReadEnded] { lastReadEnded.set_value(); });
        plain.Release(0);
        ASSERT_EQ(lastReadEndedFuture.wait_for(kPatience), std::future_status::ready);
        EXPECT_FALSE(plain.FontRead()) << "the queue read the font file of a destroyed resolver";
    }
    EXPECT_EQ(font.Callbacks(), 1) << "the cancelled read gave the callback a second call";
    EXPECT_EQ(font.Bytes(), "");
}

// After the job system's shutdown a read and its continuation run inside Submit, on the calling thread.
// A callback that resolves again there must find no lock of the resolver still held.
TEST_F(FontResolverTests, CallbackThatResolvesAgainAfterTheJobSystemShutdownReturns)
{
    RegisterFont("robotomono-regular.ttf", "RobotoMono-Regular");
    RegisterFont("robotomono-bold.ttf", "RobotoMono-Bold");
    ::JobSystem::WorkStealingThreadPool pool(1);
    GameEngine::FileSystem::FileReadQueue reads(pool);
    FontResolver resolver(m_Registry, &reads);
    resolver.SetAllowSystemFonts(false);
    pool.Shutdown();

    // A thread that waits on a lock it holds cannot unwind: the watchdog ends the process with the failure.
    std::promise<void> returned;
    std::thread watchdog(
        [done = returned.get_future()]
        {
            if (done.wait_for(kPatience) == std::future_status::ready)
                return;
            std::fprintf(stderr, "FAILED: a callback that resolved again found the resolver's read lock held\n");
            std::_Exit(1);
        });
    int boldCallbacks = 0;
    resolver.ResolveAsync("Roboto Mono", 400, FontStyle::Normal, FontVariant::Normal,
                          [&resolver, &boldCallbacks](FontBytes)
                          {
                              resolver.ResolveAsync("Roboto Mono", 700, FontStyle::Normal, FontVariant::Normal,
                                                    [&boldCallbacks](FontBytes) { ++boldCallbacks; });
                          });
    returned.set_value();
    watchdog.join();
    EXPECT_EQ(boldCallbacks, 1) << "the callback's own request gave no answer";
}

TEST_F(FontResolverTests, AssetNameKeepsDotsInTheFamily)
{
    const auto font = RegisterFont("example.font-regular.ttf", "Example.Font-Regular");
    FontFamilyIndex index(m_Registry);
    index.Rebuild();

    ExpectResolved(index, font, "Example.Font");
    fs::path resolved;
    EXPECT_FALSE(index.TryResolveFontAssetPath("Example", 400, FontStyle::Normal, resolved));
}

TEST_F(FontResolverTests, UnrelatedWordBoundariesDoNotMatch)
{
    RegisterFont("robotomono-regular.ttf", "RobotoMono-Regular");
    FontFamilyIndex index(m_Registry);
    index.Rebuild();

    fs::path resolved;
    EXPECT_FALSE(index.TryResolveFontAssetPath("Robo to Mono", 400, FontStyle::Normal, resolved));
}

} // namespace
