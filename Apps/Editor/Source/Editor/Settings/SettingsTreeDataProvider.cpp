#include "Editor/Settings/SettingsTreeDataProvider.h"

#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "Panels/SettingsPanel.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <string_view>

namespace GameEngine
{

SettingsTreeDataProvider::SettingsTreeDataProvider()
{
    // Project Settings with children
    m_Nodes[static_cast<TreeId>(SettingsCategory::ProjectSettings)] = {
        "Project Settings",
        {
            static_cast<TreeId>(SettingsCategory::AudioSettings),
            static_cast<TreeId>(SettingsCategory::Camera),
            static_cast<TreeId>(SettingsCategory::Animation),
            static_cast<TreeId>(SettingsCategory::Input),
            static_cast<TreeId>(SettingsCategory::Physics),
            static_cast<TreeId>(SettingsCategory::AssetImport),
            static_cast<TreeId>(SettingsCategory::Rendering),
            static_cast<TreeId>(SettingsCategory::HDROutput),
            static_cast<TreeId>(SettingsCategory::Tags),
            static_cast<TreeId>(SettingsCategory::VersionControl),
        },
        true  // has children, expandable
    };

    // Version Control children are dynamic: one tab per registered VCS
    // provider (EditorVcsProviderRegistry), refreshed on every tree query so
    // package-provided tabs appear after project open.
    m_Nodes[static_cast<TreeId>(SettingsCategory::VersionControl)] = {
        "Version Control",
        {},
        true  // has children, expandable
    };
    RefreshVcsProviderNodes();

    // User Settings with children
    m_Nodes[static_cast<TreeId>(SettingsCategory::UserSettings)] = {
        "User Settings",
        {
            static_cast<TreeId>(SettingsCategory::UI),
            static_cast<TreeId>(SettingsCategory::Script),
            static_cast<TreeId>(SettingsCategory::Shortcuts),
            static_cast<TreeId>(SettingsCategory::Gizmo),
            static_cast<TreeId>(SettingsCategory::GridAndSnapping),
            static_cast<TreeId>(SettingsCategory::Performance),
        },
        true  // has children, expandable
    };

    // Project Settings children (leaf nodes)
    m_Nodes[static_cast<TreeId>(SettingsCategory::AudioSettings)] = {"Audio Settings", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::Physics)] = {"Physics", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::Camera)] = {"Scene View", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::Animation)] = {"Animation", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::Input)] = {"Input", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::AssetImport)] = {"Asset Import", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::Rendering)] = {"Rendering", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::HDROutput)] = {"HDR Output", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::Tags)] = {"Tags", {}, false};
    // User Settings children
    m_Nodes[static_cast<TreeId>(SettingsCategory::Script)] = {"Script", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::UI)] = {
        "UI",
        {
            static_cast<TreeId>(SettingsCategory::UIAppearance),
            static_cast<TreeId>(SettingsCategory::UIFontSizes),
            static_cast<TreeId>(SettingsCategory::UITrees),
            static_cast<TreeId>(SettingsCategory::UIAssets),
            static_cast<TreeId>(SettingsCategory::UIInspector),
            static_cast<TreeId>(SettingsCategory::UIHiDpi),
        },
        true
    };
    m_Nodes[static_cast<TreeId>(SettingsCategory::UIAppearance)] = {"Appearance", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::UIFontSizes)] = {"Font Rendering", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::UITrees)] = {"Trees", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::UIAssets)] = {"Assets", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::UIInspector)] = {"Inspector", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::UIHiDpi)] = {"HiDPI", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::Shortcuts)] = {"Keyboard Shortcuts", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::Gizmo)] = {"Gizmo", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::GridAndSnapping)] = {"Grid & Snapping", {}, false};
    m_Nodes[static_cast<TreeId>(SettingsCategory::Performance)] = {"Performance", {}, false};

    // Root items shown at top level of tree
    m_Roots = {
        static_cast<TreeId>(SettingsCategory::ProjectSettings),
        static_cast<TreeId>(SettingsCategory::UserSettings)
    };

    // Children and roots sort by label; under User Settings, UI stays first.
    // LabelOrder reads m_Nodes and never GetLabel, which can refresh and move the labels.
    const LabelOrder byLabel{this};
    const TreeId userSettingsId = static_cast<TreeId>(SettingsCategory::UserSettings);
    const TreeId uiId = static_cast<TreeId>(SettingsCategory::UI);
    for (auto& pair : m_Nodes)
    {
        if (pair.first == userSettingsId)
        {
            auto& children = pair.second.Children;
            auto uiIt = std::find(children.begin(), children.end(), uiId);
            if (uiIt != children.end())
                children.erase(uiIt);
            std::sort(children.begin(), children.end(), byLabel);
            children.insert(children.begin(), uiId);
        }
        else
        {
            std::sort(pair.second.Children.begin(), pair.second.Children.end(), byLabel);
        }
    }
    std::sort(m_Roots.begin(), m_Roots.end(), byLabel);

    // Categories registered through Editor::EditorSettingsRegistry merge into
    // the root children on every refresh; capture the hand-built children
    // first so refreshes can recompose them.
    m_LegacyRootChildren.InsertOrAssign(static_cast<TreeId>(SettingsCategory::ProjectSettings),
                                        m_Nodes[static_cast<TreeId>(SettingsCategory::ProjectSettings)].Children);
    m_LegacyRootChildren.InsertOrAssign(static_cast<TreeId>(SettingsCategory::UserSettings),
                                        m_Nodes[static_cast<TreeId>(SettingsCategory::UserSettings)].Children);
    m_LegacyRootChildren.InsertOrAssign(static_cast<TreeId>(SettingsCategory::UI),
                                        m_Nodes[static_cast<TreeId>(SettingsCategory::UI)].Children);
    RefreshRegistryNodes();
}

int SettingsTreeDataProvider::GetRootCount() const
{
    return static_cast<int>(m_Roots.size());
}

TreeId SettingsTreeDataProvider::GetRootId(int index) const
{
    if (index < 0 || index >= static_cast<int>(m_Roots.size()))
        return 0;
    return m_Roots[index];
}

void SettingsTreeDataProvider::RefreshVcsProviderNodes() const
{
    const auto providers = Editor::EditorVcsProviderRegistry::Get().Snapshot();
    const size_t count =
        std::min(providers.size(), static_cast<size_t>(kVcsProviderCategoryMaxCount));

    std::vector<TreeId> children;
    children.reserve(count);
    for (size_t i = 0; i < count; ++i)
        children.push_back(static_cast<TreeId>(kVcsProviderCategoryBase + i));

    // Provider tabs are this root's hand-built half; RefreshRegistryNodes
    // composes them with any provider-neutral pages registered against the
    // Version Control group.
    auto& providerChildren =
        m_LegacyRootChildren.GetOrInsert(static_cast<TreeId>(SettingsCategory::VersionControl));
    if (providerChildren != children)
    {
        for (TreeId stale : providerChildren)
            m_Nodes.erase(stale);
        providerChildren = children;
    }
    // Labels can change on module replace-forward; refresh unconditionally.
    for (size_t i = 0; i < count; ++i)
        m_Nodes[children[i]] = {providers[i].DisplayName, {}, false};
    RefreshRegistryNodes();
}

void SettingsTreeDataProvider::RefreshRegistryNodes() const
{
    const auto categories = Editor::EditorSettingsRegistry::Get().Snapshot();
    const size_t count =
        std::min(categories.size(), static_cast<size_t>(kRegistrySettingsCategoryMaxCount));

    FastHashMap<std::string_view, TreeId> idByCategoryId;
    m_RegistryRowClasses.resize(count);
    for (size_t i = 0; i < count; ++i)
    {
        idByCategoryId.emplace(categories[i].CategoryId,
                               static_cast<TreeId>(kRegistrySettingsCategoryBase + i));
        m_RegistryRowClasses[i] = categories[i].TreeRowClass;
    }

    // A category with a ParentCategoryId hangs under that page. Until the parent
    // registers, the category stays under its group root.
    FlatMap<TreeId, std::vector<TreeId>> registeredPerRoot;
    FlatMap<TreeId, std::vector<TreeId>> registeredPerParent;
    for (size_t i = 0; i < count; ++i)
    {
        const TreeId id = static_cast<TreeId>(kRegistrySettingsCategoryBase + i);
        // Labels can change on module replace-forward; refresh unconditionally.
        m_Nodes[id] = {categories[i].Title, {}, false};
        // VersionControl-, UIAppearance- and SceneView-group categories render
        // inline on their host pages rather than as tree children; they
        // contribute no node.
        if (categories[i].Group == Editor::SettingsCategoryGroup::VersionControl ||
            categories[i].Group == Editor::SettingsCategoryGroup::UIAppearance ||
            categories[i].Group == Editor::SettingsCategoryGroup::SceneView)
            continue;

        TreeId parent = 0;
        if (categories[i].Group == Editor::SettingsCategoryGroup::UI)
            parent = static_cast<TreeId>(SettingsCategory::UI);
        if (!categories[i].ParentCategoryId.empty())
        {
            const auto parentIt = idByCategoryId.find(categories[i].ParentCategoryId);
            if (parentIt != idByCategoryId.end() && parentIt->second != id)
                parent = parentIt->second;
        }
        if (parent != 0)
        {
            // UI-group pages compose with the hand-built UI children (Appearance,
            // Font, …) via m_LegacyRootChildren[UI], same as root merge. Other
            // ParentCategoryId pages replace that parent's children.
            if (parent == static_cast<TreeId>(SettingsCategory::UI) &&
                categories[i].ParentCategoryId.empty())
            {
                registeredPerRoot.GetOrInsert(parent).push_back(id);
                continue;
            }
            registeredPerParent.GetOrInsert(parent).push_back(id);
            continue;
        }

        const TreeId root = static_cast<TreeId>(
            categories[i].Group == Editor::SettingsCategoryGroup::ProjectSettings
                ? SettingsCategory::ProjectSettings
                : SettingsCategory::UserSettings);
        registeredPerRoot.GetOrInsert(root).push_back(id);
    }

    // Recompose each root's children: hand-built + registered, re-sorted with
    // the construction-time rules (UI stays pinned first under User Settings).
    const LabelOrder byLabel{this};
    const TreeId uiId = static_cast<TreeId>(SettingsCategory::UI);
    for (const auto& [root, legacy] : m_LegacyRootChildren)
    {
        std::vector<TreeId> children = legacy;
        if (const std::vector<TreeId>* registered = registeredPerRoot.Find(root))
            children.insert(children.end(), registered->begin(), registered->end());
        const bool pinUi = root == static_cast<TreeId>(SettingsCategory::UserSettings);
        if (pinUi)
        {
            if (auto uiIt = std::find(children.begin(), children.end(), uiId); uiIt != children.end())
                children.erase(uiIt);
        }
        std::sort(children.begin(), children.end(), byLabel);
        if (pinUi)
            children.insert(children.begin(), uiId);
        m_Nodes[root].Children = std::move(children);
    }

    // Registered sub-pages: the parent becomes expandable and owns them in
    // registration order, which is how the owning module orders its platforms
    // or providers — alphabetical sorting belongs to the group roots only.
    for (auto& [parent, children] : registeredPerParent)
    {
        auto& node = m_Nodes[parent];
        node.Children = std::move(children);
        node.Expandable = !node.Children.empty();
    }
}

int SettingsTreeDataProvider::GetChildCount(TreeId parent) const
{
    if (parent == static_cast<TreeId>(SettingsCategory::VersionControl))
        RefreshVcsProviderNodes();
    if (parent == static_cast<TreeId>(SettingsCategory::ProjectSettings) ||
        parent == static_cast<TreeId>(SettingsCategory::UserSettings) ||
        parent == static_cast<TreeId>(SettingsCategory::UI) ||
        IsRegistrySettingsCategory(static_cast<SettingsCategory>(parent)))
        RefreshRegistryNodes();
    auto it = m_Nodes.find(parent);
    if (it == m_Nodes.end())
        return 0;
    return static_cast<int>(it->second.Children.size());
}

TreeId SettingsTreeDataProvider::GetChildId(TreeId parent, int index) const
{
    if (parent == static_cast<TreeId>(SettingsCategory::VersionControl))
        RefreshVcsProviderNodes();
    if (parent == static_cast<TreeId>(SettingsCategory::ProjectSettings) ||
        parent == static_cast<TreeId>(SettingsCategory::UserSettings) ||
        parent == static_cast<TreeId>(SettingsCategory::UI) ||
        IsRegistrySettingsCategory(static_cast<SettingsCategory>(parent)))
        RefreshRegistryNodes();
    auto it = m_Nodes.find(parent);
    if (it == m_Nodes.end())
        return 0;
    if (index < 0 || index >= static_cast<int>(it->second.Children.size()))
        return 0;
    return it->second.Children[index];
}

const char* SettingsTreeDataProvider::GetLabel(TreeId id) const
{
    if (IsVcsProviderCategory(static_cast<SettingsCategory>(id)))
        RefreshVcsProviderNodes();
    if (IsRegistrySettingsCategory(static_cast<SettingsCategory>(id)))
        RefreshRegistryNodes();
    auto it = m_Nodes.find(id);
    if (it == m_Nodes.end())
        return "";
    return it->second.Label.c_str();
}

bool SettingsTreeDataProvider::IsExpandable(TreeId id) const
{
    if (IsRegistrySettingsCategory(static_cast<SettingsCategory>(id)))
        RefreshRegistryNodes();
    auto it = m_Nodes.find(id);
    if (it == m_Nodes.end())
        return false;
    return it->second.Expandable;
}

FlatSet<TreeId> SettingsTreeDataProvider::GetAncestorIdsToExpandForSearch(const std::string& query) const
{
    FlatSet<TreeId> toExpand;
    if (query.empty())
        return toExpand;
    const std::string lowerQuery = ToLowerAscii(query);

    // Build parent map (child id -> parent id)
    FastHashMap<TreeId, TreeId> parentOf;
    for (const auto& pair : m_Nodes)
    {
        for (TreeId childId : pair.second.Children)
            parentOf[childId] = pair.first;
    }
    for (TreeId rootId : m_Roots)
        parentOf[rootId] = 0; // roots have no parent

    // Find all node ids whose label contains the query
    std::vector<TreeId> matches;
    for (const auto& pair : m_Nodes)
    {
        const std::string lowerLabel = ToLowerAscii(pair.second.Label);
        if (lowerLabel.find(lowerQuery) != std::string::npos)
            matches.push_back(pair.first);
    }

    // For each match, add all ancestors to toExpand so the match is visible
    for (TreeId id : matches)
    {
        for (TreeId p = parentOf.count(id) ? parentOf.find(id)->second : 0; p != 0; )
        {
            toExpand.Insert(p);
            auto it = parentOf.find(p);
            p = (it != parentOf.end()) ? it->second : 0;
        }
    }
    // Also expand matching nodes that have children so their children are visible
    for (TreeId id : matches)
    {
        if (IsExpandable(id))
            toExpand.Insert(id);
    }
    return toExpand;
}

FlatSet<TreeId> SettingsTreeDataProvider::GetAncestorIdsToExpandForNodes(const FlatSet<TreeId>& nodeIds) const
{
    FlatSet<TreeId> toExpand;
    if (nodeIds.Empty())
        return toExpand;
    // Build parent map (child id -> parent id)
    FastHashMap<TreeId, TreeId> parentOf;
    for (const auto& pair : m_Nodes)
    {
        for (TreeId childId : pair.second.Children)
            parentOf[childId] = pair.first;
    }
    for (TreeId rootId : m_Roots)
        parentOf[rootId] = 0;
    // For each node, add all ancestors so the node is visible
    for (TreeId id : nodeIds)
    {
        for (TreeId p = parentOf.count(id) ? parentOf.find(id)->second : 0; p != 0; )
        {
            toExpand.Insert(p);
            auto it = parentOf.find(p);
            p = (it != parentOf.end()) ? it->second : 0;
        }
    }
    return toExpand;
}

void SettingsTreeDataProvider::AppendCategoriesMatchingTreeLabels(const std::string& lowerQuery,
                                                                std::vector<SettingsCategory>& outCategories,
                                                                FlatSet<SettingsCategory>& seen) const
{
    if (lowerQuery.empty())
        return;

    for (TreeId rootId : m_Roots)
        AppendCategoriesMatchingSubtree(rootId, lowerQuery, outCategories, seen);
}

void SettingsTreeDataProvider::AppendCategoriesMatchingSubtree(TreeId id, const std::string& lowerQuery,
                                                               std::vector<SettingsCategory>& outCategories,
                                                               FlatSet<SettingsCategory>& seen) const
{
    auto it = m_Nodes.find(id);
    if (it == m_Nodes.end())
        return;
    const std::string lowerLabel = ToLowerAscii(it->second.Label);
    if (lowerLabel.find(lowerQuery) != std::string::npos)
    {
        const auto category = static_cast<SettingsCategory>(id);
        if (seen.Insert(category))
            outCategories.push_back(category);
    }
    for (TreeId childId : it->second.Children)
        AppendCategoriesMatchingSubtree(childId, lowerQuery, outCategories, seen);
}

bool SettingsTreeDataProvider::LabelOrder::operator()(TreeId a, TreeId b) const
{
    const auto& nodes = Provider->m_Nodes;
    const auto aIt = nodes.find(a);
    const auto bIt = nodes.find(b);
    const std::string_view aLabel = aIt != nodes.end() ? aIt->second.Label : std::string_view{};
    const std::string_view bLabel = bIt != nodes.end() ? bIt->second.Label : std::string_view{};
    return aLabel < bLabel;
}

} // namespace GameEngine
