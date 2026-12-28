// The Settings panel's tree model: which pages it shows, in which order, under
// which parent, and what a search expands. The registries are process-wide, so
// each test registers pages under ids of its own and asserts on those pages.

#include "ECS/ModuleRegistration.h"
#include "Editor/Registries/EditorModuleRegistries.h"
#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Editor/Settings/SettingsTreeDataProvider.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Panels/SettingsPanel.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using GameEngine::FlatSet;
using GameEngine::SettingsCategory;
using GameEngine::SettingsTreeDataProvider;
using GameEngine::TreeId;
using GameEngine::Editor::EditorModuleRegistries;
using GameEngine::Editor::EditorSettingsRegistry;
using GameEngine::Editor::SettingsCategoryDescriptor;
using GameEngine::Editor::SettingsCategoryGroup;

namespace
{

constexpr TreeId Id(SettingsCategory category)
{
    return static_cast<TreeId>(category);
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

std::vector<TreeId> ChildrenOf(const SettingsTreeDataProvider& provider, TreeId parent)
{
    std::vector<TreeId> children;
    const int count = provider.GetChildCount(parent);
    for (int i = 0; i < count; ++i)
        children.push_back(provider.GetChildId(parent, i));
    return children;
}

std::vector<std::string> LabelsOf(const SettingsTreeDataProvider& provider, const std::vector<TreeId>& ids)
{
    std::vector<std::string> labels;
    for (TreeId id : ids)
        labels.emplace_back(provider.GetLabel(id));
    return labels;
}

// The id of the child of `parent` labeled `label`, or 0 when no child has it.
TreeId ChildLabeled(const SettingsTreeDataProvider& provider, TreeId parent, std::string_view label)
{
    for (TreeId child : ChildrenOf(provider, parent))
    {
        if (label == provider.GetLabel(child))
            return child;
    }
    return 0;
}

FlatSet<TreeId> SetOf(std::initializer_list<TreeId> ids)
{
    FlatSet<TreeId> set;
    for (TreeId id : ids)
        set.Insert(id);
    return set;
}

// FlatSet iterates in key order, so two sets hold the same ids when their vectors are equal.
std::vector<TreeId> IdsOf(const FlatSet<TreeId>& set)
{
    return {set.begin(), set.end()};
}

class ScopedModulePurge
{
  public:
    ScopedModulePurge(std::string_view moduleId, std::uint64_t generation)
        : m_ModuleId(moduleId)
        , m_Generation(generation)
    {
        GameEngine::ECS::SetActiveRegistrationModule(m_ModuleId, m_Generation);
    }

    ~ScopedModulePurge()
    {
        GameEngine::ECS::ClearActiveRegistrationModule();
        EditorModuleRegistries::PurgeModuleRegistrations(m_ModuleId, m_Generation);
    }

    ScopedModulePurge(const ScopedModulePurge&) = delete;
    ScopedModulePurge& operator=(const ScopedModulePurge&) = delete;

  private:
    std::string m_ModuleId;
    std::uint64_t m_Generation = 0;
};

std::vector<std::string> CycleWarningsIn(const std::vector<Logger::LogMessage>& records)
{
    std::vector<std::string> warnings;
    for (const Logger::LogMessage& record : records)
    {
        if (record.Level == Logger::LogLevel::Warning &&
            record.Message.find("SettingsTreeDataProvider") != std::string::npos)
            warnings.push_back(record.Message);
    }
    return warnings;
}

} // namespace

// Project Settings comes before User Settings; children sort by label, except
// that UI stays first under User Settings; sub-pages keep registration order.
TEST(SettingsTreeDataProviderTest, ShowsRootsSortedChildrenAndSubPagesInRegistrationOrder)
{
    RegisterPage("stpOrderHost", "Stp Order Host", SettingsCategoryGroup::ProjectSettings);
    RegisterPage("stpOrderZeta", "Zeta Platform", SettingsCategoryGroup::ProjectSettings, "stpOrderHost");
    RegisterPage("stpOrderAlpha", "Alpha Platform", SettingsCategoryGroup::ProjectSettings, "stpOrderHost");
    const SettingsTreeDataProvider provider;

    ASSERT_EQ(provider.GetRootCount(), 2);
    EXPECT_EQ(provider.GetRootId(0), Id(SettingsCategory::ProjectSettings));
    EXPECT_EQ(provider.GetRootId(1), Id(SettingsCategory::UserSettings));

    const std::vector<std::string> projectLabels =
        LabelsOf(provider, ChildrenOf(provider, Id(SettingsCategory::ProjectSettings)));
    EXPECT_TRUE(std::is_sorted(projectLabels.begin(), projectLabels.end()));
    EXPECT_NE(std::find(projectLabels.begin(), projectLabels.end(), "Stp Order Host"), projectLabels.end());

    const std::vector<TreeId> userChildren = ChildrenOf(provider, Id(SettingsCategory::UserSettings));
    ASSERT_FALSE(userChildren.empty());
    EXPECT_EQ(userChildren.front(), Id(SettingsCategory::UI));
    const std::vector<std::string> userLabels = LabelsOf(provider, userChildren);
    EXPECT_TRUE(std::is_sorted(userLabels.begin() + 1, userLabels.end()));

    const TreeId host = ChildLabeled(provider, Id(SettingsCategory::ProjectSettings), "Stp Order Host");
    ASSERT_NE(host, 0u);
    EXPECT_EQ(LabelsOf(provider, ChildrenOf(provider, host)),
              (std::vector<std::string>{"Zeta Platform", "Alpha Platform"}));
}

TEST(SettingsTreeDataProviderTest, GetLabelGivesEachNodesLabel)
{
    RegisterPage("stpLabelPage", "Stp Label Page", SettingsCategoryGroup::UserSettings);
    const SettingsTreeDataProvider provider;

    EXPECT_STREQ(provider.GetLabel(Id(SettingsCategory::ProjectSettings)), "Project Settings");
    EXPECT_STREQ(provider.GetLabel(Id(SettingsCategory::Camera)), "Scene View");
    EXPECT_STREQ(provider.GetLabel(Id(SettingsCategory::GridAndSnapping)), "Grid & Snapping");
    EXPECT_NE(ChildLabeled(provider, Id(SettingsCategory::UserSettings), "Stp Label Page"), 0u);
    EXPECT_STREQ(provider.GetLabel(0), "");
}

// A search expands the ancestors of each match, and a match that has children.
TEST(SettingsTreeDataProviderTest, SearchExpandsTheAncestorsOfADeepMatchOnly)
{
    RegisterPage("stpSearchHost", "Stp Search Host", SettingsCategoryGroup::ProjectSettings);
    RegisterPage("stpSearchLeaf", "Stp Deepleafmatch", SettingsCategoryGroup::ProjectSettings, "stpSearchHost");
    const SettingsTreeDataProvider provider;
    const TreeId host = ChildLabeled(provider, Id(SettingsCategory::ProjectSettings), "Stp Search Host");
    ASSERT_NE(host, 0u);

    const std::vector<TreeId> projectAndHost = IdsOf(SetOf({Id(SettingsCategory::ProjectSettings), host}));
    EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForSearch("DeepLeafMatch")), projectAndHost);
    EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForSearch("stp search host")), projectAndHost);
    EXPECT_TRUE(provider.GetAncestorIdsToExpandForSearch("").Empty());
}

TEST(SettingsTreeDataProviderTest, ExpandForNodesGivesEveryAncestorOfEachNode)
{
    const SettingsTreeDataProvider provider;

    EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForNodes(
                  SetOf({Id(SettingsCategory::UIHiDpi), Id(SettingsCategory::Tags)}))),
              IdsOf(SetOf({Id(SettingsCategory::UI), Id(SettingsCategory::UserSettings),
                           Id(SettingsCategory::ProjectSettings)})));
    EXPECT_TRUE(provider.GetAncestorIdsToExpandForNodes({}).Empty());
}

// Matches come in tree order from the roots; a category already in `seen` is not added again.
TEST(SettingsTreeDataProviderTest, LabelMatchesAddCategoriesInTreeOrderOnce)
{
    RegisterPage("stpAppendUserA", "Aa Stpappendmatch", SettingsCategoryGroup::UserSettings);
    RegisterPage("stpAppendUserM", "Mm Stpappendmatch", SettingsCategoryGroup::UserSettings);
    RegisterPage("stpAppendProjectZ", "Zz Stpappendmatch", SettingsCategoryGroup::ProjectSettings);
    const SettingsTreeDataProvider provider;
    const auto userA = static_cast<SettingsCategory>(
        ChildLabeled(provider, Id(SettingsCategory::UserSettings), "Aa Stpappendmatch"));
    const auto userM = static_cast<SettingsCategory>(
        ChildLabeled(provider, Id(SettingsCategory::UserSettings), "Mm Stpappendmatch"));
    const auto projectZ = static_cast<SettingsCategory>(
        ChildLabeled(provider, Id(SettingsCategory::ProjectSettings), "Zz Stpappendmatch"));

    std::vector<SettingsCategory> found;
    FlatSet<SettingsCategory> seen;
    seen.Insert(userM);
    provider.AppendCategoriesMatchingTreeLabels("stpappendmatch", found, seen);

    EXPECT_EQ(found, (std::vector<SettingsCategory>{projectZ, userA}));
    EXPECT_TRUE(seen.Contains(projectZ));
    EXPECT_TRUE(seen.Contains(userA));
}

// A page or a sub-page registered or purged after the provider is built shows
// or goes on the next query, and its parent is expandable only while it has one.
TEST(SettingsTreeDataProviderTest, RefreshShowsRegisteredAndRemovedPages)
{
    const SettingsTreeDataProvider provider;
    const TreeId project = Id(SettingsCategory::ProjectSettings);
    const TreeId user = Id(SettingsCategory::UserSettings);
    ASSERT_EQ(ChildLabeled(provider, project, "Stp Refresh Host"), 0u);

    RegisterPage("stpRefreshHost", "Stp Refresh Host", SettingsCategoryGroup::ProjectSettings);
    const TreeId host = ChildLabeled(provider, project, "Stp Refresh Host");
    ASSERT_NE(host, 0u);
    EXPECT_FALSE(provider.IsExpandable(host));

    constexpr std::string_view kModule = "StpRefreshPack";
    constexpr std::uint64_t kGeneration = 1;
    GameEngine::ECS::SetActiveRegistrationModule(kModule, kGeneration);
    RegisterPage("stpRefreshSub", "Stp Refresh Sub", SettingsCategoryGroup::ProjectSettings, "stpRefreshHost");
    RegisterPage("stpRefreshPage", "Stp Refresh Page", SettingsCategoryGroup::UserSettings);
    GameEngine::ECS::ClearActiveRegistrationModule();
    EXPECT_TRUE(provider.IsExpandable(host));
    EXPECT_EQ(LabelsOf(provider, ChildrenOf(provider, host)), (std::vector<std::string>{"Stp Refresh Sub"}));
    EXPECT_NE(ChildLabeled(provider, user, "Stp Refresh Page"), 0u);

    EditorModuleRegistries::PurgeModuleRegistrations(kModule, kGeneration);
    EXPECT_TRUE(ChildrenOf(provider, host).empty());
    EXPECT_FALSE(provider.IsExpandable(host));
    EXPECT_EQ(ChildLabeled(provider, user, "Stp Refresh Page"), 0u);
}

// ResolvePageId and ListPageIds expose built-in and registered pages without
// duplicates; a registered page with a built-in id wins cleanly on migration.
TEST(SettingsTreeDataProviderTest, ResolveAndListPageIdsCoverBuiltInAndRegisteredPages)
{
    EXPECT_EQ(SettingsTreeDataProvider::ResolvePageId("tags"), SettingsCategory::Tags);
    EXPECT_EQ(SettingsTreeDataProvider::ResolvePageId("sceneView"), SettingsCategory::Camera);
    EXPECT_EQ(SettingsTreeDataProvider::ResolvePageId("ui.appearance"), SettingsCategory::UIAppearance);
    EXPECT_EQ(SettingsTreeDataProvider::ResolvePageId("performance"), SettingsCategory::Performance);
    EXPECT_FALSE(SettingsTreeDataProvider::ResolvePageId("").has_value());
    EXPECT_FALSE(SettingsTreeDataProvider::ResolvePageId("noSuchPage").has_value());

    {
        const ScopedModulePurge module("StpPageIdTestModule", 1);
        RegisterPage("stpUniquePage", "Stp Unique Page", SettingsCategoryGroup::UserSettings);
        RegisterPage("tags", "Migrated Tags", SettingsCategoryGroup::ProjectSettings);

        const std::vector<std::string> ids = SettingsTreeDataProvider::ListPageIds();
        EXPECT_TRUE(std::is_sorted(ids.begin(), ids.end()));
        EXPECT_EQ(std::adjacent_find(ids.begin(), ids.end()), ids.end());
        EXPECT_NE(std::find(ids.begin(), ids.end(), "tags"), ids.end());
        EXPECT_NE(std::find(ids.begin(), ids.end(), "stpUniquePage"), ids.end());

        const auto migratedTags = SettingsTreeDataProvider::ResolvePageId("tags");
        ASSERT_TRUE(migratedTags.has_value());
        EXPECT_TRUE(GameEngine::IsRegistrySettingsCategory(*migratedTags));
    }

    EXPECT_EQ(SettingsTreeDataProvider::ResolvePageId("tags"), SettingsCategory::Tags);
    EXPECT_FALSE(SettingsTreeDataProvider::ResolvePageId("stpUniquePage").has_value());
}

// GetAncestorIdsToExpandForNodes refreshes dynamic nodes so late-registered
// sub-pages expand both their registered parent and their group root.
TEST(SettingsTreeDataProviderTest, ExpandForNodesCoversLateRegisteredSubPageAndPerformance)
{
    const SettingsTreeDataProvider provider;

    EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForNodes(SetOf({Id(SettingsCategory::Performance)}))),
              IdsOf(SetOf({Id(SettingsCategory::UserSettings)})));

    const ScopedModulePurge module("StpExpandLateSubPageModule", 1);
    RegisterPage("stpExpandHost", "Stp Expand Host", SettingsCategoryGroup::ProjectSettings);
    RegisterPage("stpExpandSub", "Stp Expand Sub", SettingsCategoryGroup::ProjectSettings, "stpExpandHost");

    const auto host = SettingsTreeDataProvider::ResolvePageId("stpExpandHost");
    const auto sub = SettingsTreeDataProvider::ResolvePageId("stpExpandSub");
    ASSERT_TRUE(host.has_value());
    ASSERT_TRUE(sub.has_value());
    EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForNodes(SetOf({Id(*sub)}))),
              IdsOf(SetOf({Id(SettingsCategory::ProjectSettings), Id(*host)})));
}

// A cyclic ParentCategoryId chain terminates cleanly and logs one warning per cycle per
// provider naming only the cyclic page ids.
TEST(SettingsTreeDataProviderTest, ExpandForNodesTerminatesOnParentCycle)
{
    const SettingsTreeDataProvider provider;
    {
        const ScopedModulePurge module("StpExpandCycleModule", 1);
        RegisterPage("stpCycleA", "Stp Cycle A", SettingsCategoryGroup::ProjectSettings, "stpCycleB");
        RegisterPage("stpCycleB", "Stp Cycle B", SettingsCategoryGroup::ProjectSettings, "stpCycleA");
        RegisterPage("stpCycleChild", "Stp Cycle Child", SettingsCategoryGroup::ProjectSettings, "stpCycleA");

        RegisterPage("stpTriCycleA", "Stp Tri Cycle A", SettingsCategoryGroup::ProjectSettings, "stpTriCycleB");
        RegisterPage("stpTriCycleB", "Stp Tri Cycle B", SettingsCategoryGroup::ProjectSettings, "stpTriCycleC");
        RegisterPage("stpTriCycleC", "Stp Tri Cycle C", SettingsCategoryGroup::ProjectSettings, "stpTriCycleA");
        RegisterPage("stpTriCycleMid", "Stp Tri Cycle Mid", SettingsCategoryGroup::ProjectSettings, "stpTriCycleA");
        RegisterPage("stpTriCycleLeaf", "Stp Tri Cycle Leaf", SettingsCategoryGroup::ProjectSettings, "stpTriCycleMid");

        const auto cycleA = SettingsTreeDataProvider::ResolvePageId("stpCycleA");
        const auto cycleB = SettingsTreeDataProvider::ResolvePageId("stpCycleB");
        const auto cycleChild = SettingsTreeDataProvider::ResolvePageId("stpCycleChild");
        const auto triCycleA = SettingsTreeDataProvider::ResolvePageId("stpTriCycleA");
        const auto triCycleB = SettingsTreeDataProvider::ResolvePageId("stpTriCycleB");
        const auto triCycleC = SettingsTreeDataProvider::ResolvePageId("stpTriCycleC");
        const auto triCycleMid = SettingsTreeDataProvider::ResolvePageId("stpTriCycleMid");
        const auto triCycleLeaf = SettingsTreeDataProvider::ResolvePageId("stpTriCycleLeaf");
        ASSERT_TRUE(cycleA.has_value());
        ASSERT_TRUE(cycleB.has_value());
        ASSERT_TRUE(cycleChild.has_value());
        ASSERT_TRUE(triCycleA.has_value());
        ASSERT_TRUE(triCycleB.has_value());
        ASSERT_TRUE(triCycleC.has_value());
        ASSERT_TRUE(triCycleMid.has_value());
        ASSERT_TRUE(triCycleLeaf.has_value());

        {
            std::vector<Logger::LogMessage> records;
            const GameEngine::TestLog::ScopedEngineLogCapture capture(&records, Logger::LogLevel::Warning);

            EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForNodes(SetOf({Id(*cycleA)}))),
                      IdsOf(SetOf({Id(*cycleA), Id(*cycleB)})));
            Logger::Log::Flush();
            const std::vector<std::string> firstWarnings = CycleWarningsIn(records);
            ASSERT_EQ(firstWarnings.size(), 1u);
            EXPECT_NE(firstWarnings[0].find("stpCycleA"), std::string::npos);
            EXPECT_NE(firstWarnings[0].find("stpCycleB"), std::string::npos);

            // Repeated walks through the same cycle on one provider emit no new warnings.
            EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForNodes(SetOf({Id(*cycleA), Id(*cycleB)}))),
                      IdsOf(SetOf({Id(*cycleA), Id(*cycleB)})));
            Logger::Log::Flush();
            EXPECT_EQ(CycleWarningsIn(records).size(), 1u);

            EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForNodes(SetOf({Id(*cycleChild)}))),
                      IdsOf(SetOf({Id(*cycleA), Id(*cycleB)})));
            Logger::Log::Flush();
            EXPECT_EQ(CycleWarningsIn(records).size(), 1u);
        }

        // A fresh provider entering from a descendant logs one warning naming only the cyclic pages,
        // excluding immediate children and multi-hop non-cyclic prefixes.
        {
            const SettingsTreeDataProvider freshProvider;
            std::vector<Logger::LogMessage> records;
            const GameEngine::TestLog::ScopedEngineLogCapture capture(&records, Logger::LogLevel::Warning);

            EXPECT_EQ(IdsOf(freshProvider.GetAncestorIdsToExpandForNodes(SetOf({Id(*cycleChild)}))),
                      IdsOf(SetOf({Id(*cycleA), Id(*cycleB)})));
            Logger::Log::Flush();
            const std::vector<std::string> twoNodeWarnings = CycleWarningsIn(records);
            ASSERT_EQ(twoNodeWarnings.size(), 1u);
            EXPECT_NE(twoNodeWarnings[0].find("stpCycleA"), std::string::npos);
            EXPECT_NE(twoNodeWarnings[0].find("stpCycleB"), std::string::npos);
            EXPECT_EQ(twoNodeWarnings[0].find("stpCycleChild"), std::string::npos);

            EXPECT_EQ(IdsOf(freshProvider.GetAncestorIdsToExpandForNodes(SetOf({Id(*triCycleLeaf)}))),
                      IdsOf(SetOf({Id(*triCycleMid), Id(*triCycleA), Id(*triCycleB), Id(*triCycleC)})));
            Logger::Log::Flush();
            const std::vector<std::string> allWarnings = CycleWarningsIn(records);
            ASSERT_EQ(allWarnings.size(), 2u);
            EXPECT_NE(allWarnings[1].find("stpTriCycleA"), std::string::npos);
            EXPECT_NE(allWarnings[1].find("stpTriCycleB"), std::string::npos);
            EXPECT_NE(allWarnings[1].find("stpTriCycleC"), std::string::npos);
            EXPECT_EQ(allWarnings[1].find("stpTriCycleLeaf"), std::string::npos);
            EXPECT_EQ(allWarnings[1].find("stpTriCycleMid"), std::string::npos);

            // Entering the 3-node cycle at a different node on the same provider emits no new warning.
            EXPECT_EQ(IdsOf(freshProvider.GetAncestorIdsToExpandForNodes(SetOf({Id(*triCycleB)}))),
                      IdsOf(SetOf({Id(*triCycleA), Id(*triCycleB), Id(*triCycleC)})));
            Logger::Log::Flush();
            EXPECT_EQ(CycleWarningsIn(records).size(), 2u);
        }
    }

    // After registrations change, the same provider reports a newly registered cycle once even when
    // it reuses the freed registry TreeId slots.
    {
        const ScopedModulePurge reloadedModule("StpExpandCycleReloadModule", 2);
        RegisterPage("stpReloadCycleA", "Stp Reload Cycle A", SettingsCategoryGroup::ProjectSettings,
                     "stpReloadCycleB");
        RegisterPage("stpReloadCycleB", "Stp Reload Cycle B", SettingsCategoryGroup::ProjectSettings,
                     "stpReloadCycleA");

        const auto reloadA = SettingsTreeDataProvider::ResolvePageId("stpReloadCycleA");
        const auto reloadB = SettingsTreeDataProvider::ResolvePageId("stpReloadCycleB");
        ASSERT_TRUE(reloadA.has_value());
        ASSERT_TRUE(reloadB.has_value());

        std::vector<Logger::LogMessage> records;
        {
            const GameEngine::TestLog::ScopedEngineLogCapture capture(&records, Logger::LogLevel::Warning);
            EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForNodes(SetOf({Id(*reloadA)}))),
                      IdsOf(SetOf({Id(*reloadA), Id(*reloadB)})));
            EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForNodes(SetOf({Id(*reloadB)}))),
                      IdsOf(SetOf({Id(*reloadA), Id(*reloadB)})));
        }
        const std::vector<std::string> reloadWarnings = CycleWarningsIn(records);
        ASSERT_EQ(reloadWarnings.size(), 1u);
        EXPECT_NE(reloadWarnings[0].find("stpReloadCycleA"), std::string::npos);
        EXPECT_NE(reloadWarnings[0].find("stpReloadCycleB"), std::string::npos);
    }
}

// Search ancestor expansion shares the same cycle guard and logs one warning per cycle across repeated queries.
TEST(SettingsTreeDataProviderTest, ExpandForSearchTerminatesOnParentCycle)
{
    const ScopedModulePurge module("StpSearchCycleModule", 1);
    RegisterPage("stpSearchCycleA", "Stp Search Cycle A", SettingsCategoryGroup::ProjectSettings, "stpSearchCycleB");
    RegisterPage("stpSearchCycleB", "Stp Search Cycle B", SettingsCategoryGroup::ProjectSettings, "stpSearchCycleA");

    const auto cycleA = SettingsTreeDataProvider::ResolvePageId("stpSearchCycleA");
    const auto cycleB = SettingsTreeDataProvider::ResolvePageId("stpSearchCycleB");
    ASSERT_TRUE(cycleA.has_value());
    ASSERT_TRUE(cycleB.has_value());

    const SettingsTreeDataProvider provider;
    std::vector<Logger::LogMessage> records;
    {
        const GameEngine::TestLog::ScopedEngineLogCapture capture(&records, Logger::LogLevel::Warning);
        // Progressive keystrokes narrow onto the same cyclic pages; unchanged refreshes do not re-warn.
        EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForSearch("Stp Search Cyc")),
                  IdsOf(SetOf({Id(*cycleA), Id(*cycleB)})));
        EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForSearch("Stp Search Cycle")),
                  IdsOf(SetOf({Id(*cycleA), Id(*cycleB)})));
    }
    const std::vector<std::string> logged = CycleWarningsIn(records);
    ASSERT_EQ(logged.size(), 1u);
    EXPECT_NE(logged[0].find("stpSearchCycleA"), std::string::npos);
    EXPECT_NE(logged[0].find("stpSearchCycleB"), std::string::npos);
}

// Non-cyclic sibling pages that share ancestors expand cleanly without logging a cycle warning.
TEST(SettingsTreeDataProviderTest, SharedAncestorsLogNoCycleWarning)
{
    const ScopedModulePurge module("StpSharedAncestorModule", 1);
    RegisterPage("stpSharedHost", "Stp Shared Host", SettingsCategoryGroup::ProjectSettings);
    RegisterPage("stpSharedLeafA", "Stp Shared Leaf A", SettingsCategoryGroup::ProjectSettings, "stpSharedHost");
    RegisterPage("stpSharedLeafB", "Stp Shared Leaf B", SettingsCategoryGroup::ProjectSettings, "stpSharedHost");

    const auto host = SettingsTreeDataProvider::ResolvePageId("stpSharedHost");
    ASSERT_TRUE(host.has_value());

    const SettingsTreeDataProvider provider;
    std::vector<Logger::LogMessage> records;
    {
        const GameEngine::TestLog::ScopedEngineLogCapture capture(&records, Logger::LogLevel::Warning);
        Logger::Log::Warning("stpSharedAncestorProbe");

        EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForNodes(
                      SetOf({Id(SettingsCategory::AudioSettings), Id(SettingsCategory::Tags)}))),
                  IdsOf(SetOf({Id(SettingsCategory::ProjectSettings)})));
        EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForNodes(
                      SetOf({Id(SettingsCategory::UI), Id(SettingsCategory::UIAppearance),
                             Id(SettingsCategory::UIHiDpi)}))),
                  IdsOf(SetOf({Id(SettingsCategory::UserSettings), Id(SettingsCategory::UI)})));
        EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForSearch("Stp Shared Leaf")),
                  IdsOf(SetOf({Id(SettingsCategory::ProjectSettings), Id(*host)})));
        EXPECT_EQ(IdsOf(provider.GetAncestorIdsToExpandForSearch("Stp Shared")),
                  IdsOf(SetOf({Id(SettingsCategory::ProjectSettings), Id(*host)})));
    }

    ASSERT_TRUE(std::any_of(records.begin(), records.end(), [](const Logger::LogMessage& record) {
        return record.Level == Logger::LogLevel::Warning &&
               record.Message.find("stpSharedAncestorProbe") != std::string::npos;
    })) << "log capture saw no warning";
    EXPECT_TRUE(CycleWarningsIn(records).empty());
}
