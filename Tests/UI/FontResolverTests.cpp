#include "Engine/UI/FontResolver.h"

#include "AssetCore/Asset.h"
#include "Assets/AssetRegistry.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Platform/SystemFonts.h"
#include "Rendering/Common/Utils.h"
#include "ScopedShippedContent.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/UIStyle.h"

#include <algorithm>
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
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Engine::UI;
namespace fs = std::filesystem;

namespace
{

// The resolver's names, not the style system's of the same names (UIStyle.h).
using Engine::UI::FontStyle;
using Engine::UI::FontVariant;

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

        AssetMetadata metadata;
        metadata.Guid = GUID::Generate();
        metadata.Type = AssetType::Font;
        metadata.Path = path;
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
        EXPECT_EQ(resolved, font.Path.OnDisk());
        EXPECT_EQ(guid, font.Guid);
    }

    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge_font_family")};
    AssetRegistry m_Registry;
};

TEST_F(FontResolverTests, SpacedFamilyUsesPreservedAssetName)
{
    const auto font = RegisterFont("robotomono-regular.ttf", "RobotoMono-Regular");
    ASSERT_EQ(font.Path.OnDisk().filename().string(), "robotomono-regular.ttf");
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

// An export ships every face of a family a style sheet names: the weight and style a text
// ends with come from other rules, so one matched face is not enough.
TEST_F(FontResolverTests, FamilyFacesAreEveryRegisteredFaceOfTheFamily)
{
    const auto regular = RegisterFont("gamesans-regular.ttf", "GameSans-Regular");
    const auto bold = RegisterFont("gamesans-bold.ttf", "GameSans-Bold");
    RegisterFont("other-regular.ttf", "Other-Regular");
    FontFamilyIndex index(m_Registry);
    index.Rebuild();

    std::vector<GUID> faces = index.FindFamilyFaces("GameSans");
    std::sort(faces.begin(), faces.end());
    std::vector<GUID> expected{regular.Guid, bold.Guid};
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(faces, expected);
    EXPECT_EQ(index.FindFamilyFaces("\"Game Sans\""), index.FindFamilyFaces("GameSans"))
        << "the spaced name gave other faces";
    EXPECT_TRUE(index.FindFamilyFaces("Missing").empty());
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

// A registered face whose file is in neither the packed file nor the disk stays out of the index: its weight resolves
// to the face that is there.
TEST_F(FontResolverTests, AFaceWhoseFileIsGoneStaysOutOfItsFamily)
{
    const AssetMetadata regular = RegisterFont("gamesans-regular.ttf", "GameSans-Regular");
    const AssetMetadata bold = RegisterFont("gamesans-bold.ttf", "GameSans-Bold");
    ASSERT_TRUE(fs::remove(bold.Path));
    FontFamilyIndex index(m_Registry);
    index.Rebuild();

    ExpectResolved(index, regular, "Game Sans", 700);
}

// What one resolve of a family gave its callback.
struct ResolvedFace
{
    GUID Guid;
    std::string Bytes;
    int Callbacks = 0;
};

// Resolves Game Sans at 400 and 700 with no file read queue, then through one; each arm builds its own resolver, so
// its family index is built from the registry again.
std::vector<ResolvedFace> ResolveGameSans(AssetRegistry& registry)
{
    constexpr std::array kWeights{400, 700};
    std::vector<ResolvedFace> faces;
    {
        FontResolver resolver(registry);
        resolver.SetAllowSystemFonts(false);
        for (const int weight : kWeights)
        {
            ResolvedFace& face = faces.emplace_back();
            resolver.ResolveAsync("Game Sans", weight, FontStyle::Normal, FontVariant::Normal,
                                  [&face](FontBytes font)
                                  {
                                      face.Guid = font.assetGuid;
                                      face.Bytes.assign(font.bytes.begin(), font.bytes.end());
                                      ++face.Callbacks;
                                  });
        }
    }
    // Declared before the pool and the resolver: a callback that comes late still finds them.
    std::array<std::promise<FontBytes>, kWeights.size()> delivered;
    std::array<std::atomic<int>, kWeights.size()> deliveries{};
    {
        ::JobSystem::WorkStealingThreadPool pool(1);
        GameEngine::FileSystem::FileReadQueue reads(pool);
        FontResolver resolver(registry, &reads);
        resolver.SetAllowSystemFonts(false);
        for (size_t weightIndex = 0; weightIndex < kWeights.size(); ++weightIndex)
        {
            std::future<FontBytes> future = delivered[weightIndex].get_future();
            resolver.ResolveAsync("Game Sans", kWeights[weightIndex], FontStyle::Normal, FontVariant::Normal,
                                  [&promise = delivered[weightIndex], &count = deliveries[weightIndex]](FontBytes font)
                                  {
                                      if (count.fetch_add(1) == 0)
                                          promise.set_value(std::move(font));
                                  });
            ResolvedFace& face = faces.emplace_back();
            if (future.wait_for(kPatience) != std::future_status::ready)
            {
                ADD_FAILURE() << "the queued resolve of weight " << kWeights[weightIndex] << " gave no answer";
                continue;
            }
            const FontBytes font = future.get();
            face.Guid = font.assetGuid;
            face.Bytes.assign(font.bytes.begin(), font.bytes.end());
        }
    }
    // The pool has stopped: every delivery of each queued resolve is counted.
    for (size_t weightIndex = 0; weightIndex < kWeights.size(); ++weightIndex)
        faces[kWeights.size() + weightIndex].Callbacks = deliveries[weightIndex].load();
    return faces;
}

// A game's own family resolves to the same faces and bytes when its files are only in the packed file, at the place
// they had on disk: the family index finds a packed face, with no queue and through the queue.
TEST_F(FontResolverTests, AFamilyOnlyInThePackedFileResolvesAsItDidLoose)
{
    const std::array fonts{RegisterFont("gamesans-regular.ttf", "GameSans-Regular"),
                           RegisterFont("gamesans-bold.ttf", "GameSans-Bold")};
    const std::vector<ResolvedFace> loose = ResolveGameSans(m_Registry);
    ASSERT_EQ(loose.size(), 4u);
    for (size_t resolveIndex = 0; resolveIndex < loose.size(); ++resolveIndex)
    {
        const ResolvedFace& face = loose[resolveIndex];
        EXPECT_EQ(face.Guid, fonts[resolveIndex % fonts.size()].Guid) << "loose resolve " << resolveIndex;
        EXPECT_EQ(face.Bytes, "font bytes") << "loose resolve " << resolveIndex;
        EXPECT_EQ(face.Callbacks, 1) << "loose resolve " << resolveIndex;
    }

    // The packed arm: each face moves into a packed file mounted alone at the faces' folder; the registry keeps its
    // records, as a shipped game's manifest lists them.
    GameEngine::FileSystem::ScopedShippedContent::Files files;
    for (const AssetMetadata& font : fonts)
        files.emplace_back(PathToUtf8(font.Path.OnDisk().filename()), Rendering::Utils::ReadFile(font.Path));
    for (const AssetMetadata& font : fonts)
        ASSERT_TRUE(fs::remove(font.Path)) << font.Path.Shown();
    const GameEngine::FileSystem::ScopedShippedContent packed(m_Root.Path() / "Content.gepak", m_Root.Path(), files);
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(m_Root.Path()))
        ASSERT_NE(entry.path().extension(), ".ttf") << "a face is still on disk: " << entry.path();
    // The mount serves each face at its registered path (the shared reader asks the content first).
    for (const AssetMetadata& font : fonts)
    {
        const std::vector<uint8_t> bytes = Rendering::Utils::ReadFile(font.Path);
        EXPECT_EQ(std::string(bytes.begin(), bytes.end()), "font bytes") << font.Path.Shown();
    }

    const std::vector<ResolvedFace> shipped = ResolveGameSans(m_Registry);
    ASSERT_EQ(shipped.size(), loose.size());
    for (size_t resolveIndex = 0; resolveIndex < shipped.size(); ++resolveIndex)
    {
        EXPECT_EQ(shipped[resolveIndex].Guid, loose[resolveIndex].Guid) << "packed resolve " << resolveIndex;
        EXPECT_EQ(shipped[resolveIndex].Bytes, loose[resolveIndex].Bytes) << "packed resolve " << resolveIndex;
        EXPECT_EQ(shipped[resolveIndex].Callbacks, 1) << "packed resolve " << resolveIndex;
    }
}

// A project in a folder whose name holds letters of two scripts outside the code page: its font, its layout and its
// style sheet load, and the sheet's import beside it resolves.
TEST_F(FontResolverTests, AFontALayoutAndAStyleSheetLoadFromAProjectInAFolderWithLettersOutsideTheCodePage)
{
    const fs::path project = m_Root.Path() / PathFromUtf8("\xCE\xA9\xD7\x90");
    ASSERT_TRUE(fs::create_directories(project));
    const std::array<std::pair<const char*, std::string_view>, 4> files{{
        {"gamesans-regular.ttf", "font bytes"},
        {"hud.uxml", "<UI id=\"hud\"><Label id=\"title\"/></UI>"},
        {"theme.css", "@import \"base.css\";\n.title { width: 3px; }"},
        {"base.css", ".hud { width: 2px; }"},
    }};
    for (const auto& [name, text] : files)
        std::ofstream(project / name, std::ios::binary) << text;

    AssetMetadata metadata;
    metadata.Guid = GUID::Generate();
    metadata.Type = AssetType::Font;
    metadata.Path = project / "gamesans-regular.ttf";
    metadata.Name = "GameSans-Regular";
    ASSERT_TRUE(m_Registry.RegisterAssetMetadata(metadata));
    FontResolver resolver(m_Registry);
    resolver.SetAllowSystemFonts(false);
    FontBytes font;
    resolver.ResolveAsync("Game Sans", 400, FontStyle::Normal, FontVariant::Normal,
                          [&font](FontBytes result) { font = std::move(result); });
    EXPECT_EQ(std::string(font.bytes.begin(), font.bytes.end()), "font bytes");
    EXPECT_EQ(font.assetGuid, metadata.Guid);

    UIManager ui(nullptr);
    ASSERT_TRUE(ui.LoadLayoutFromFile(project / "hud.uxml"));
    ASSERT_NE(ui.GetRootElement(), nullptr);
    EXPECT_EQ(ui.GetRootElement()->GetId(), "hud");

    ASSERT_TRUE(ui.AttachStyleFromFile(project / "theme.css"));
    const std::string sheetName = PathToUtf8(project / "theme.css");
    const std::vector<StylesheetHandle>& sheets = ui.GetStylesheets();
    const auto sheet = std::find_if(sheets.begin(), sheets.end(),
                                    [&sheetName](const StylesheetHandle& s) { return s && s->SourceName == sheetName; });
    ASSERT_NE(sheet, sheets.end());
    EXPECT_EQ((*sheet)->Rules.size(), 2u) << "the import's rule and the sheet's own";
}

// Each CSS generic family resolves through the platform backend to a font file on disk, and monospace
// resolves to another file than sans-serif.
TEST(SystemFontGenerics, EachGenericFamilyResolvesToAFontFileAndMonospaceIsNotTheSansFile)
{
#if defined(__EMSCRIPTEN__)
    GTEST_SKIP() << "the web platform has no system font files (SystemFonts_Web.cpp)";
#else
    for (const char* generic : {"sans-serif", "sansserif", "system-ui", "serif", "monospace", "ui-monospace"})
    {
        ASSERT_TRUE(Platform::FindGenericFontKind(generic).has_value()) << generic << " is not a generic family";
        Platform::SystemFontFile file;
        ASSERT_TRUE(Platform::TryResolveSystemFontFile(generic, 400, Platform::SystemFontStyle::Normal, file)) << generic;
        EXPECT_TRUE(fs::is_regular_file(file.path)) << generic << " resolved to " << file.path;
    }
    Platform::SystemFontFile sans;
    Platform::SystemFontFile mono;
    ASSERT_TRUE(Platform::TryResolveSystemFontFile("sans-serif", 400, Platform::SystemFontStyle::Normal, sans));
    ASSERT_TRUE(Platform::TryResolveSystemFontFile("monospace", 400, Platform::SystemFontStyle::Normal, mono));
    EXPECT_NE(fs::weakly_canonical(mono.path), fs::weakly_canonical(sans.path)) << "monospace resolved to " << mono.path;
#endif
}

} // namespace
