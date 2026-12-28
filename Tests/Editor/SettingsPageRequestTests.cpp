// The `category` -> SettingsCategory mapping of `open_settings`.
//
// `open_settings` must accept every page the Settings tree shows — built-in
// categories (such as "tags"), dynamic VCS provider tabs, and pages registered
// through EditorSettingsRegistry — and refuse unknown or mistyped ids with the
// complete list of accepted ids.

#include <gtest/gtest.h>

#include "DebugServer/SettingsPageRequest.h"
#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Editor/Settings/SettingsTreeDataProvider.h"
#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "Panels/SettingsPanel.h"
#include "ScopedTestModule.h"
#include "Types/FlatSet.h"
#include "VCSIntegration/IVCSIntegration.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
namespace SettingsPageRequestTestDetail
{

using GameEngine::FlatSet;
using GameEngine::IsRegistrySettingsCategory;
using GameEngine::IsVcsProviderCategory;
using GameEngine::SettingsCategory;
using GameEngine::SettingsTreeDataProvider;
using GameEngine::TreeId;
using GameEngine::Editor::EditorSettingsRegistry;
using GameEngine::Editor::EditorVcsProviderDescriptor;
using GameEngine::Editor::EditorVcsProviderRegistry;
using GameEngine::Editor::SettingsPageRequest;
using GameEngine::Editor::SettingsCategoryDescriptor;
using GameEngine::Editor::SettingsCategoryGroup;
using GameEngine::EditorTesting::ScopedTestModule;
using json = nlohmann::json;

class DummyVcsIntegration final : public GameEngine::IVCSIntegration
{
  public:
    bool Initialize(const std::filesystem::path&, GameEngine::VCSStatusPollHost&, const std::filesystem::path&) override
    {
        return false;
    }
    void Shutdown() override {}
    bool IsAvailable() const override { return true; }
    bool IsRepository() const override { return false; }
    GameEngine::VCSFileStatus GetFileStatus(const std::filesystem::path&) override
    {
        return GameEngine::VCSFileStatus::Clean;
    }
    bool Add(const std::filesystem::path&) override { return true; }
    bool Remove(const std::filesystem::path&) override { return true; }
    bool Move(const std::filesystem::path&, const std::filesystem::path&) override { return true; }
    bool Commit(const std::string&) override { return true; }
    GameEngine::VCSOperationResult Update(const std::atomic<bool>&) override
    {
        return {GameEngine::VCSOperationOutcome::Succeeded, {}};
    }
    bool Revert(const std::filesystem::path&) override { return true; }
    bool IsIgnored(const std::filesystem::path&) override { return false; }
    void RefreshStatus(const std::filesystem::path&) override {}
    std::filesystem::path GetRepositoryRoot() const override { return {}; }
    std::string GetCurrentBranch() const override { return {}; }
    std::vector<GameEngine::VCSLogEntry> GetLog(const std::filesystem::path&, int) override { return {}; }
    std::filesystem::path GetExecutable() const override { return {}; }
    void SetStatusChangedCallback(StatusChangedCallback) override {}
};

SettingsPageRequest Parse(std::string_view category)
{
    return SettingsPageRequest(json{{"category", std::string(category)}});
}

void RegisterPage(std::string categoryId, std::string title, SettingsCategoryGroup group,
                  std::string parentCategoryId = {})
{
    SettingsCategoryDescriptor descriptor;
    descriptor.CategoryId = std::move(categoryId);
    descriptor.Title = std::move(title);
    descriptor.Group = group;
    descriptor.ParentCategoryId = std::move(parentCategoryId);
    EditorSettingsRegistry::Get().RegisterCategory(std::move(descriptor));
}

void CollectBuiltInTreeCategories(const SettingsTreeDataProvider& provider, TreeId nodeId,
                                  FlatSet<SettingsCategory>& outCategories)
{
    const auto category = static_cast<SettingsCategory>(nodeId);
    if (!IsRegistrySettingsCategory(category) && !IsVcsProviderCategory(category))
        outCategories.Insert(category);
    const int childCount = provider.GetChildCount(nodeId);
    for (int i = 0; i < childCount; ++i)
        CollectBuiltInTreeCategories(provider, provider.GetChildId(nodeId, i), outCategories);
}

std::vector<std::string> ParseListedPagesFromError(const std::string& error)
{
    constexpr std::string_view kMarker = "; the pages: ";
    const size_t pos = error.find(kMarker);
    if (pos == std::string::npos)
        return {};
    const std::string_view tail(error.data() + pos + kMarker.size(), error.size() - pos - kMarker.size());
    std::vector<std::string> pages;
    size_t start = 0;
    while (start < tail.size())
    {
        const size_t comma = tail.find(", ", start);
        const size_t end = comma == std::string_view::npos ? tail.size() : comma;
        const std::string_view token = tail.substr(start, end - start);
        if (!token.empty())
            pages.emplace_back(token);
        if (comma == std::string_view::npos)
            break;
        start = comma + 2;
    }
    return pages;
}

TEST(SettingsPageRequestTests, TagsResolvesToBuiltInTagsCategory)
{
    const SettingsPageRequest request = Parse("tags");
    ASSERT_TRUE(request.Error().empty()) << request.Error();
    ASSERT_TRUE(request.Category().has_value());
    EXPECT_EQ(*request.Category(), SettingsCategory::Tags);
    EXPECT_EQ(request.PageId(), "tags");
}

TEST(SettingsPageRequestTests, EveryBuiltInTreeNodeIsListedAndReachable)
{
    const SettingsTreeDataProvider provider;
    FlatSet<SettingsCategory> treeBuiltInCategories;
    for (int i = 0; i < provider.GetRootCount(); ++i)
        CollectBuiltInTreeCategories(provider, provider.GetRootId(i), treeBuiltInCategories);
    ASSERT_FALSE(treeBuiltInCategories.Empty());

    const SettingsPageRequest probe = Parse("nonexistent-page");
    ASSERT_FALSE(probe.Error().empty());
    const std::vector<std::string> listedPages = ParseListedPagesFromError(probe.Error());
    ASSERT_FALSE(listedPages.empty()) << probe.Error();

    FlatSet<SettingsCategory> reachableCategories;
    for (const std::string& pageId : listedPages)
    {
        const SettingsPageRequest resolved = Parse(pageId);
        EXPECT_TRUE(resolved.Error().empty()) << "listed page '" << pageId << "' was refused: " << resolved.Error();
        if (resolved.Category().has_value())
            reachableCategories.Insert(*resolved.Category());
    }

    for (SettingsCategory category : treeBuiltInCategories)
    {
        EXPECT_TRUE(reachableCategories.Contains(category))
            << "built-in Settings tree node '" << provider.GetLabel(static_cast<TreeId>(category)) << "' (id "
            << static_cast<uint64_t>(category) << ") is not reachable via open_settings";
    }
}

TEST(SettingsPageRequestTests, RegisteredPagesSubPagesAndInlineGroupsResolve)
{
    const ScopedTestModule module("OpenSettingsRegistryTestModule", 1);
    RegisterPage("osrTopPage", "OSR Top Page", SettingsCategoryGroup::ProjectSettings);
    RegisterPage("osrTopPage.Sub", "OSR Sub Page", SettingsCategoryGroup::ProjectSettings, "osrTopPage");
    RegisterPage("osrInlineVcs", "OSR Inline VCS", SettingsCategoryGroup::VersionControl);
    RegisterPage("osrInlineAppearance", "OSR Inline Appearance", SettingsCategoryGroup::UIAppearance);
    RegisterPage("osrInlineSceneView", "OSR Inline Scene View", SettingsCategoryGroup::SceneView);

    const auto snapshot = EditorSettingsRegistry::Get().Snapshot();
    const auto findRegistryCategory = [&](std::string_view id) -> SettingsCategory
    {
        for (size_t i = 0; i < snapshot.size(); ++i)
        {
            if (snapshot[i].CategoryId == id)
                return static_cast<SettingsCategory>(GameEngine::kRegistrySettingsCategoryBase + i);
        }
        return SettingsCategory::Root;
    };

    const SettingsPageRequest top = Parse("osrTopPage");
    ASSERT_TRUE(top.Error().empty()) << top.Error();
    ASSERT_TRUE(top.Category().has_value());
    EXPECT_EQ(*top.Category(), findRegistryCategory("osrTopPage"));
    EXPECT_EQ(top.PageId(), "osrTopPage");

    const SettingsPageRequest sub = Parse("osrTopPage.Sub");
    ASSERT_TRUE(sub.Error().empty()) << sub.Error();
    ASSERT_TRUE(sub.Category().has_value());
    EXPECT_EQ(*sub.Category(), findRegistryCategory("osrTopPage.Sub"));

    const SettingsPageRequest vcs = Parse("osrInlineVcs");
    ASSERT_TRUE(vcs.Error().empty()) << vcs.Error();
    ASSERT_TRUE(vcs.Category().has_value());
    EXPECT_EQ(*vcs.Category(), SettingsCategory::VersionControl);

    const SettingsPageRequest appearance = Parse("osrInlineAppearance");
    ASSERT_TRUE(appearance.Error().empty()) << appearance.Error();
    ASSERT_TRUE(appearance.Category().has_value());
    EXPECT_EQ(*appearance.Category(), SettingsCategory::UIAppearance);

    const SettingsPageRequest sceneView = Parse("osrInlineSceneView");
    ASSERT_TRUE(sceneView.Error().empty()) << sceneView.Error();
    ASSERT_TRUE(sceneView.Category().has_value());
    EXPECT_EQ(*sceneView.Category(), SettingsCategory::Camera);
}

TEST(SettingsPageRequestTests, RegisteredVcsProviderResolvesUnderVersionControlPrefix)
{
    static DummyVcsIntegration dummyVcs;
    {
        const ScopedTestModule module("OpenSettingsVcsTestModule", 1);
        EditorVcsProviderDescriptor provider;
        provider.TypeId = "osrTestVcs";
        provider.DisplayName = "OSR Test VCS";
        provider.Detect = [](const std::filesystem::path&) { return false; };
        provider.Integration = []() -> GameEngine::IVCSIntegration& { return dummyVcs; };
        provider.Initialize = [](const std::filesystem::path&, GameEngine::VCSStatusPollHost&,
                                 std::function<void()>) { return false; };
        EditorVcsProviderRegistry::Get().RegisterProvider(std::move(provider));

        const auto providers = EditorVcsProviderRegistry::Get().Snapshot();
        size_t expectedIndex = providers.size();
        for (size_t i = 0; i < providers.size(); ++i)
        {
            if (providers[i].TypeId == "osrTestVcs")
            {
                expectedIndex = i;
                break;
            }
        }
        ASSERT_LT(expectedIndex, providers.size());

        const SettingsPageRequest request = Parse("versionControl.osrTestVcs");
        ASSERT_TRUE(request.Error().empty()) << request.Error();
        ASSERT_TRUE(request.Category().has_value());
        EXPECT_EQ(*request.Category(),
                  static_cast<SettingsCategory>(GameEngine::kVcsProviderCategoryBase + expectedIndex));
        EXPECT_EQ(request.PageId(), "versionControl.osrTestVcs");

        const std::vector<std::string> listedIds = SettingsTreeDataProvider::ListPageIds();
        EXPECT_NE(std::find(listedIds.begin(), listedIds.end(), "versionControl.osrTestVcs"), listedIds.end());

        const SettingsPageRequest unknownProbe = Parse("nonexistent-vcs-page");
        ASSERT_FALSE(unknownProbe.Error().empty());
        const std::vector<std::string> listedFromRefusal = ParseListedPagesFromError(unknownProbe.Error());
        EXPECT_NE(std::find(listedFromRefusal.begin(), listedFromRefusal.end(), "versionControl.osrTestVcs"),
                  listedFromRefusal.end())
            << unknownProbe.Error();

        const SettingsPageRequest barePrefix = Parse("versionControl.");
        EXPECT_FALSE(barePrefix.Error().empty());
        EXPECT_FALSE(barePrefix.Category().has_value());
        EXPECT_TRUE(barePrefix.PageId().empty());
    }

    const SettingsPageRequest afterPurge = Parse("versionControl.osrTestVcs");
    EXPECT_FALSE(afterPurge.Error().empty());
    EXPECT_FALSE(afterPurge.Category().has_value());
}

TEST(SettingsPageRequestTests, UnknownPageIsRefusedAndListsBuiltInAndRegisteredPages)
{
    const ScopedTestModule module("OpenSettingsRefusalTestModule", 1);
    RegisterPage("osrListedPage", "OSR Listed Page", SettingsCategoryGroup::UserSettings);

    const SettingsPageRequest request = Parse("nonexistent-page");
    ASSERT_FALSE(request.Error().empty());
    EXPECT_FALSE(request.Category().has_value());
    EXPECT_TRUE(request.PageId().empty());
    EXPECT_NE(request.Error().find("open_settings: no settings page 'nonexistent-page'"), std::string::npos);

    const std::vector<std::string> listed = ParseListedPagesFromError(request.Error());
    EXPECT_NE(std::find(listed.begin(), listed.end(), "tags"), listed.end()) << request.Error();
    EXPECT_NE(std::find(listed.begin(), listed.end(), "rendering"), listed.end()) << request.Error();
    EXPECT_NE(std::find(listed.begin(), listed.end(), "ui.appearance"), listed.end()) << request.Error();
    EXPECT_NE(std::find(listed.begin(), listed.end(), "performance"), listed.end()) << request.Error();
    EXPECT_NE(std::find(listed.begin(), listed.end(), "osrListedPage"), listed.end()) << request.Error();
}

TEST(SettingsPageRequestTests, PageMatchingIsExact)
{
    for (const char* nearMiss : {"Tags", "TAGS", ""})
    {
        const SettingsPageRequest request = Parse(nearMiss);
        EXPECT_FALSE(request.Error().empty()) << "expected refusal for '" << nearMiss << "'";
        EXPECT_FALSE(request.Category().has_value());
        EXPECT_TRUE(request.PageId().empty());
    }
}

TEST(SettingsPageRequestTests, MissingNullOrNonStringCategoryIsRefusedWithoutThrowing)
{
    struct Case
    {
        json Input;
        std::string_view ExpectedPrefix;
    };
    const Case cases[] = {
        {json::object(), "open_settings: missing 'category'"},
        {json::array(), "open_settings: missing 'category'"},
        {json{{"category", nullptr}}, "open_settings: missing 'category'"},
        {json{{"category", 42}}, "open_settings: 'category' must be a string"},
        {json{{"category", true}}, "open_settings: 'category' must be a string"},
        {json{{"category", json::array()}}, "open_settings: 'category' must be a string"},
        {json{{"category", json::object()}}, "open_settings: 'category' must be a string"},
    };
    for (const Case& testCase : cases)
    {
        const SettingsPageRequest request(testCase.Input);
        ASSERT_FALSE(request.Error().empty()) << testCase.Input.dump();
        EXPECT_TRUE(request.Error().starts_with(testCase.ExpectedPrefix))
            << "input=" << testCase.Input.dump() << " error=" << request.Error();
        EXPECT_FALSE(request.Category().has_value());
        EXPECT_TRUE(request.PageId().empty());
        const std::vector<std::string> listed = ParseListedPagesFromError(request.Error());
        EXPECT_NE(std::find(listed.begin(), listed.end(), "tags"), listed.end()) << request.Error();
    }
}

} // namespace SettingsPageRequestTestDetail
} // namespace
