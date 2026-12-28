// The editor's global search palette must answer queries and build its project
// code index without stalling the UI thread. UniversalSearchProvider runs both
// as JobSystem jobs, and its destructor waits for any job still running.

#include "UI/UniversalSearchProvider.h"

#include "AssetCore/Asset.h"
#include "Assets/AssetRegistry.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <clocale>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using GameEngine::SearchResultItem;
using GameEngine::UniversalSearchEntry;
using GameEngine::UniversalSearchKind;
using GameEngine::UniversalSearchProvider;

namespace
{

constexpr auto kSearchTimeout = std::chrono::seconds(10);
constexpr auto kCodeIndexPollInterval = std::chrono::milliseconds(20);
// Time the destroying thread gets to reach its wait while the drain job is
// parked. A shorter head start can only hide a teardown-order defect; it
// cannot fail a correct destructor.
constexpr auto kDestroyerHeadStart = std::chrono::milliseconds(100);

// The provider's destructor waits for its jobs, so the pool must outlive it:
// member order here is the lifetime contract.
struct ProviderHarness
{
    JobSystem::WorkStealingThreadPool Pool{2};
    UniversalSearchProvider Provider{Pool};
};

// Collects the labels a search delivers; the sink runs on a pool thread.
struct SearchOutcome
{
    std::mutex Mutex;
    std::condition_variable Cv;
    std::vector<std::string> Labels;
    bool Complete = false;
};

std::vector<std::string> RunSearch(UniversalSearchProvider& provider, const std::string& query)
{
    auto outcome = std::make_shared<SearchOutcome>();
    provider.CancelSearch();
    provider.BeginSearch(query, [outcome](std::vector<SearchResultItem> batch, bool isComplete)
    {
        std::lock_guard lock(outcome->Mutex);
        for (const SearchResultItem& item : batch)
            outcome->Labels.push_back(item.Label);
        outcome->Complete = outcome->Complete || isComplete;
        outcome->Cv.notify_all();
    });
    std::unique_lock lock(outcome->Mutex);
    EXPECT_TRUE(outcome->Cv.wait_for(lock, kSearchTimeout, [&]() { return outcome->Complete; }))
        << "search for '" << query << "' never completed";
    return outcome->Labels;
}

bool Contains(const std::vector<std::string>& labels, const std::string& label)
{
    return std::find(labels.begin(), labels.end(), label) != labels.end();
}

std::filesystem::path MakeTempRoot(const char* label)
{
    static std::atomic<uint32_t> counter{0};
    const auto threadHash = static_cast<uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    std::filesystem::path root = std::filesystem::temp_directory_path() /
        ("ge-universal-search-" + std::string(label) + "-" + std::to_string(threadHash) + "-" +
         std::to_string(counter.fetch_add(1)));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    return root;
}

UniversalSearchEntry MakeCommand(const std::string& label)
{
    UniversalSearchEntry entry;
    entry.Kind = UniversalSearchKind::Command;
    entry.Label = label;
    entry.Provider = "Test";
    return entry;
}

UniversalSearchEntry MakePanelEntry(const std::string& label)
{
    UniversalSearchEntry entry;
    entry.Kind = UniversalSearchKind::Panel;
    entry.Label = label;
    entry.Provider = "Test";
    return entry;
}

// A project folder that holds one code file; the folder goes with the object.
struct CodeProject
{
    CodeProject(const char* label, const std::string& fileName, const std::string& text)
        : Root(MakeTempRoot(label))
    {
        std::ofstream source(Root / fileName, std::ios::binary);
        source << text;
    }

    ~CodeProject()
    {
        std::error_code ec;
        std::filesystem::remove_all(Root, ec);
    }

    std::filesystem::path Root;
};

// The labels that `query` finds once the code index of `root` holds `expected`; the labels of the last
// search when the index does not hold it before the timeout.
std::vector<std::string> SearchCodeIndex(ProviderHarness& harness, const std::filesystem::path& root,
                                         const std::string& query, const std::string& expected)
{
    harness.Provider.StartCodeIndex(root);
    std::vector<std::string> labels;
    const auto deadline = std::chrono::steady_clock::now() + kSearchTimeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        harness.Provider.RefreshRuntimeEntries();
        labels = RunSearch(harness.Provider, query);
        if (Contains(labels, expected))
            break;
        std::this_thread::sleep_for(kCodeIndexPollInterval);
    }
    return labels;
}

// Parks the lexical drain job the first time it copies a gated action off the
// test thread, until Release(). Copies on the test thread pass through.
struct DrainJobGate
{
    std::thread::id TestThread = std::this_thread::get_id();
    std::mutex Mutex;
    std::condition_variable Cv;
    bool Parked = false;
    bool Released = false;

    void ParkOnceOffTestThread()
    {
        if (std::this_thread::get_id() == TestThread)
            return;
        std::unique_lock lock(Mutex);
        if (Parked)
            return;
        Parked = true;
        Cv.notify_all();
        Cv.wait(lock, [this]() { return Released; });
    }

    bool WaitUntilParked()
    {
        std::unique_lock lock(Mutex);
        return Cv.wait_for(lock, kSearchTimeout, [this]() { return Parked; });
    }

    void Release()
    {
        std::lock_guard lock(Mutex);
        Released = true;
        Cv.notify_all();
    }
};

// An entry action whose copy runs the gate. The drain job copies each matching
// entry's action into its result after the query-cache lookup and before the
// cache store, so the gate parks it between two reads of the provider's
// lexical state.
struct GatedAction
{
    explicit GatedAction(std::shared_ptr<DrainJobGate> gate)
        : Gate(std::move(gate))
    {
    }

    GatedAction(const GatedAction& other)
        : Gate(other.Gate)
    {
        Gate->ParkOnceOffTestThread();
    }

    void operator()() const {}

    std::shared_ptr<DrainJobGate> Gate;
};

} // namespace

TEST(UniversalSearchProvider, LexicalSearchDeliversMatches)
{
    ProviderHarness harness;
    harness.Provider.AddEntry(MakeCommand("Frobnicate Widgets"));
    harness.Provider.AddEntry(MakeCommand("Open Settings"));

    const std::vector<std::string> labels = RunSearch(harness.Provider, "frobnicate");

    EXPECT_TRUE(Contains(labels, "Frobnicate Widgets"));
    EXPECT_FALSE(Contains(labels, "Open Settings"));
}

TEST(UniversalSearchProvider, CodeIndexJobPublishesProjectFiles)
{
    const std::filesystem::path root = MakeTempRoot("code-index");
    {
        std::ofstream source(root / "WidgetFactory.cpp");
        source << "int MakeWidget() { return 1; }\n";
    }

    {
        ProviderHarness harness;
        harness.Provider.StartCodeIndex(root);

        bool found = false;
        const auto deadline = std::chrono::steady_clock::now() + kSearchTimeout;
        while (!found && std::chrono::steady_clock::now() < deadline)
        {
            harness.Provider.RefreshRuntimeEntries();
            found = Contains(RunSearch(harness.Provider, "file:WidgetFactory"), "WidgetFactory.cpp");
            if (!found)
                std::this_thread::sleep_for(kCodeIndexPollInterval);
        }
        EXPECT_TRUE(found) << "the code index job never published WidgetFactory.cpp";
    }

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(UniversalSearchProvider, SpacesBeforeTheKindSignKeepTheKind)
{
    ProviderHarness harness;
    harness.Provider.AddEntry(MakeCommand("Frobnicate Widgets"));
    harness.Provider.AddEntry(MakePanelEntry("Frobnicate Panel"));

    const std::vector<std::string> labels = RunSearch(harness.Provider, "  >frob");

    EXPECT_TRUE(Contains(labels, "Frobnicate Widgets"));
    EXPECT_FALSE(Contains(labels, "Frobnicate Panel"));
}

TEST(UniversalSearchProvider, AnIndentedCommentLineIsIndexedAsAComment)
{
    const CodeProject project("indented-comment", "Notes.cpp", "int a = 0;\n    // the widget cache warms here\n");
    ProviderHarness harness;

    const std::vector<std::string> labels =
        SearchCodeIndex(harness, project.Root, "comment:widget cache warms", "the widget cache warms here");

    EXPECT_TRUE(Contains(labels, "the widget cache warms here"));
}

TEST(UniversalSearchProvider, AKindPrefixInCapitalsKeepsItsKind)
{
    const CodeProject project("file-prefix", "WidgetFactory.cpp", "int MakeWidget() { return 1; }\n");
    ProviderHarness harness;
    harness.Provider.AddEntry(MakeCommand("WidgetFactory Command"));

    const std::vector<std::string> labels =
        SearchCodeIndex(harness, project.Root, "FILE:WidgetFactory", "WidgetFactory.cpp");

    EXPECT_TRUE(Contains(labels, "WidgetFactory.cpp"));
    EXPECT_FALSE(Contains(labels, "WidgetFactory Command"));
}

TEST(UniversalSearchProvider, TheCodePrefixInCapitalsKeepsTheCodeKinds)
{
    const CodeProject project("code-prefix", "WidgetFactory.cpp", "int MakeWidget() { return 1; }\n");
    ProviderHarness harness;
    harness.Provider.AddEntry(MakeCommand("WidgetFactory Command"));

    const std::vector<std::string> labels =
        SearchCodeIndex(harness, project.Root, "CODE:WidgetFactory", "WidgetFactory.cpp");

    EXPECT_TRUE(Contains(labels, "WidgetFactory.cpp"));
    EXPECT_FALSE(Contains(labels, "WidgetFactory Command"));
}

// An identifier holds ASCII letters, digits and '_' only, so a byte over 127 ends it.
TEST(UniversalSearchProvider, AFunctionNameInTheCodeIndexEndsAtAByteOverAscii)
{
    ASSERT_STREQ(std::setlocale(LC_CTYPE, nullptr), "C");
    const CodeProject project("function-name", "Cafe.cpp", "int Caf\xC3\xA9Run() { return 1; }\n");
    ProviderHarness harness;

    const std::vector<std::string> labels = SearchCodeIndex(harness, project.Root, "function:Run", "Run");

    EXPECT_TRUE(Contains(labels, "Run"));
}

TEST(UniversalSearchProvider, AClassNameInTheCodeIndexEndsAtAByteOverAscii)
{
    ASSERT_STREQ(std::setlocale(LC_CTYPE, nullptr), "C");
    const CodeProject project("class-name", "Cafe.h", "class Caf\xC3\xA9Widget {\n};\n");
    ProviderHarness harness;

    const std::vector<std::string> labels = SearchCodeIndex(harness, project.Root, "class:Caf", "Caf");

    EXPECT_TRUE(Contains(labels, "Caf"));
}

// An asset in a folder whose name holds Hebrew letters, with a CJK letter and Hebrew letters in its own name: no
// single-byte Windows code page holds them together. The search lists it by its UTF-8 name and does not throw.
TEST(UniversalSearchProvider, AnAssetNamedOutsideTheCodePageIsListedInUtf8)
{
    const std::filesystem::path root = MakeTempRoot("asset-outside-code-page");
    // The folder: four Hebrew letters. The file: "Hud", a CJK letter and four Hebrew letters. The search matches
    // ASCII letters only, so the query is "hud".
    const std::string nameStart = "Hud\xE4\xB8\xAD\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D";
    const std::filesystem::path asset = root / GameEngine::PathFromUtf8("\xD7\x90\xD7\x91\xD7\x92\xD7\x93") /
                                        GameEngine::PathFromUtf8(nameStart + ".css");
    JobSystem::WorkStealingThreadPool registryPool{1};
    GameEngine::AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(&registryPool));
    GameEngine::AssetMetadata metadata;
    metadata.Guid = GameEngine::GUID::Generate();
    metadata.Path = asset;
    ASSERT_TRUE(registry.RegisterAssetMetadata(metadata));

    {
        ProviderHarness harness;
        harness.Provider.SetAssetRegistry(&registry);
        harness.Provider.RefreshRuntimeEntries();

        const std::vector<std::string> labels = RunSearch(harness.Provider, "hud");

        EXPECT_TRUE(std::any_of(labels.begin(), labels.end(), [&nameStart](const std::string& label)
                                { return label.starts_with(nameStart); }))
            << "no entry for the asset among " << labels.size() << " results";
    }

    registry.Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(UniversalSearchProvider, DestructionWaitsForQueuedSearches)
{
    std::atomic<int> deliveries{0};
    {
        ProviderHarness harness;
        for (int i = 0; i < 64; ++i)
            harness.Provider.AddEntry(MakeCommand("Command " + std::to_string(i)));
        for (int i = 0; i < 32; ++i)
        {
            harness.Provider.CancelSearch();
            harness.Provider.BeginSearch("command", [&deliveries](std::vector<SearchResultItem>, bool)
            {
                deliveries.fetch_add(1, std::memory_order_relaxed);
            });
        }
    }
    // Reaching here without a crash is the contract: the drain job finished
    // before the provider's state was destroyed. Latest-wins coalescing may
    // drop superseded requests, so only an upper bound is fixed.
    EXPECT_LE(deliveries.load(), 32);
}

TEST(UniversalSearchProvider, DestructionWaitsForTheRunningSearchBeforeTeardown)
{
    auto gate = std::make_shared<DrainJobGate>();
    JobSystem::WorkStealingThreadPool pool{2};
    auto provider = std::make_unique<UniversalSearchProvider>(pool);
    UniversalSearchEntry entry = MakeCommand("Gated Command");
    entry.Execute = GatedAction(gate);
    provider->AddEntry(std::move(entry));
    provider->BeginSearch("gated", [](std::vector<SearchResultItem>, bool) {});
    EXPECT_TRUE(gate->WaitUntilParked()) << "the drain job never copied the gated action";

    std::atomic<bool> destroyed{false};
    std::thread destroyer([&provider, &destroyed]()
    {
        provider.reset();
        destroyed.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(kDestroyerHeadStart);
    EXPECT_FALSE(destroyed.load(std::memory_order_acquire))
        << "the destructor returned while the drain job was still running";

    // The parked job resumes into the rest of its search; it must find the
    // provider's lexical state alive.
    gate->Release();
    destroyer.join();
    EXPECT_TRUE(destroyed.load(std::memory_order_acquire));
}
