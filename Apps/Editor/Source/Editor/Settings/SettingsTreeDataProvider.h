#pragma once

#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/Types.h"
#include "UI/Controls/TreeView.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine {

enum class SettingsCategory : uint64_t;

// Data provider for the settings tree
class SettingsTreeDataProvider : public TreeChangeTrackingProvider {
public:
    SettingsTreeDataProvider();

    int GetRootCount() const override;
    TreeId GetRootId(int index) const override;
    int GetChildCount(TreeId parent) const override;
    TreeId GetChildId(TreeId parent, int index) const override;
    /** The pointer is valid until the next call into this provider. */
    const char* GetLabel(TreeId id) const override;
    bool IsExpandable(TreeId id) const override;

    /** Returns set of tree ids that should be expanded so every node whose label contains \p query (case-insensitive) is visible. */
    FlatSet<TreeId> GetAncestorIdsToExpandForSearch(const std::string& query) const;

    /** Returns set of tree ids that should be expanded so every node in \p nodeIds is visible (ancestors of each node). */
    FlatSet<TreeId> GetAncestorIdsToExpandForNodes(const FlatSet<TreeId>& nodeIds) const;

    /**
     * Appends categories for tree nodes whose titles match \p lowerQuery (already lowercased),
     * in DFS order from roots. Skips ids already present in \p seen (typically curated search hits).
     */
    void AppendCategoriesMatchingTreeLabels(const std::string& lowerQuery,
                                            std::vector<SettingsCategory>& outCategories,
                                            FlatSet<SettingsCategory>& seen) const;

    /** Row class of each registered category, indexed by its id minus kRegistrySettingsCategoryBase;
     *  empty where the category declares none. Each refresh fills it before a registry id reaches the tree. */
    const std::vector<std::string>& GetRegistryRowClasses() const { return m_RegistryRowClasses; }

    /** Resolves a Settings page id (registered in EditorSettingsRegistry, built
     *  into the Settings tree, or a registered VCS provider tab) to its
     *  SettingsCategory, or std::nullopt when no page has that id. */
    static std::optional<SettingsCategory> ResolvePageId(std::string_view pageId);

    /** Every valid Settings page id accepted by ResolvePageId, sorted and deduplicated. */
    static std::vector<std::string> ListPageIds();

private:
    struct TreeNode {
        std::string Label;
        std::vector<TreeId> Children;
        bool Expandable = false;
    };

    struct RegistryParentLink {
        std::string CategoryId;
        std::string ParentCategoryId;
        uint32_t Group = 0;
    };

    // Orders tree ids by label.
    struct LabelOrder {
        const SettingsTreeDataProvider* Provider = nullptr;
        bool operator()(TreeId a, TreeId b) const;
    };

    // Visits `id` and then its descendants, depth first. Appends each category whose label
    // contains `lowerQuery` and that is not in `seen`.
    void AppendCategoriesMatchingSubtree(TreeId id, const std::string& lowerQuery,
                                         std::vector<SettingsCategory>& outCategories,
                                         FlatSet<SettingsCategory>& seen) const;

    // Collects every ancestor of `nodeIds` from the current `m_Nodes`/`m_Roots` graph,
    // breaking any parent cycle and logging one warning per cycle per provider.
    FlatSet<TreeId> CollectAncestorIdsToExpand(const FlatSet<TreeId>& nodeIds) const;

    // Rebuilds the dynamic per-provider VCS tab nodes from the
    // EditorVcsProviderRegistry so tabs registered after construction (package
    // modules load at project open) appear on the next tree query.
    void RefreshVcsProviderNodes() const;

    // Same for categories registered through Editor::EditorSettingsRegistry:
    // upserts one node per snapshot entry and re-merges each root's children.
    void RefreshRegistryNodes() const;

    mutable FastHashMap<TreeId, TreeNode> m_Nodes;
    mutable std::vector<std::string> m_RegistryRowClasses;
    std::vector<TreeId> m_Roots;
    // Hand-built children per root, captured at construction; registered
    // categories merge into these on every refresh.
    mutable FlatMap<TreeId, std::vector<TreeId>> m_LegacyRootChildren;
    // Last observed registered category parent links; changes reset m_ReportedCycleKeys.
    mutable std::vector<RegistryParentLink> m_LastRegistryLinks;
    // Canonical cycle keys (minimum TreeId in each cycle) already warned by this provider.
    mutable FlatSet<TreeId> m_ReportedCycleKeys;
};

} // namespace GameEngine
