#include "Editor/Settings/SettingsTreeDataProvider.h"

#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "Logger/Logger.h"
#include "Panels/SettingsPanel.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace GameEngine
{

namespace
{

struct BuiltInSettingsNode
{
    SettingsCategory Category;
    std::string_view PageId;
    const char* Label;
    SettingsCategory Parent;
    bool Expandable = false;
};

constexpr std::string_view kVcsProviderPageIdPrefix = "versionControl.";
constexpr size_t kInitialAncestorWalkReserve = 8;

// Single source of truth for hand-built Settings tree nodes and their page ids.
// Every built-in row in the Settings tree lives here so tree layout and
// `open_settings` page resolution cannot drift apart.
constexpr BuiltInSettingsNode kBuiltInSettingsNodes[] = {
    {SettingsCategory::ProjectSettings, "projectSettings", "Project Settings", SettingsCategory::Root, true},
    {SettingsCategory::UserSettings, "userSettings", "User Settings", SettingsCategory::Root, true},
    // Project Settings children
    {SettingsCategory::AudioSettings, "audio", "Audio Settings", SettingsCategory::ProjectSettings, false},
    {SettingsCategory::Camera, "sceneView", "Scene View", SettingsCategory::ProjectSettings, false},
    {SettingsCategory::Animation, "animation", "Animation", SettingsCategory::ProjectSettings, false},
    {SettingsCategory::Input, "input", "Input", SettingsCategory::ProjectSettings, false},
    {SettingsCategory::Physics, "physics", "Physics", SettingsCategory::ProjectSettings, false},
    {SettingsCategory::AssetImport, "assetImport", "Asset Import", SettingsCategory::ProjectSettings, false},
    {SettingsCategory::Rendering, "rendering", "Rendering", SettingsCategory::ProjectSettings, false},
    {SettingsCategory::HDROutput, "hdrOutput", "HDR Output", SettingsCategory::ProjectSettings, false},
    {SettingsCategory::Tags, "tags", "Tags", SettingsCategory::ProjectSettings, false},
    {SettingsCategory::VersionControl, "versionControl", "Version Control", SettingsCategory::ProjectSettings, true},
    // User Settings children
    {SettingsCategory::UI, "ui", "UI", SettingsCategory::UserSettings, true},
    {SettingsCategory::Script, "script", "Script", SettingsCategory::UserSettings, false},
    {SettingsCategory::Shortcuts, "shortcuts", "Keyboard Shortcuts", SettingsCategory::UserSettings, false},
    {SettingsCategory::Gizmo, "gizmo", "Gizmo", SettingsCategory::UserSettings, false},
    {SettingsCategory::GridAndSnapping, "gridAndSnapping", "Grid & Snapping", SettingsCategory::UserSettings, false},
    {SettingsCategory::Performance, "performance", "Performance", SettingsCategory::UserSettings, false},
    // UI children
    {SettingsCategory::UIAppearance, "ui.appearance", "Appearance", SettingsCategory::UI, false},
    {SettingsCategory::UIFontSizes, "ui.fontRendering", "Font Rendering", SettingsCategory::UI, false},
    {SettingsCategory::UITrees, "ui.trees", "Trees", SettingsCategory::UI, false},
    {SettingsCategory::UIAssets, "ui.assets", "Assets", SettingsCategory::UI, false},
    {SettingsCategory::UIInspector, "ui.inspector", "Inspector", SettingsCategory::UI, false},
    {SettingsCategory::UIHiDpi, "ui.hidpi", "HiDPI", SettingsCategory::UI, false},
};

SettingsCategory ResolveRegistryCategoryTarget(const Editor::SettingsCategoryDescriptor& descriptor, size_t index)
{
    if (descriptor.Group == Editor::SettingsCategoryGroup::VersionControl)
        return SettingsCategory::VersionControl;
    if (descriptor.Group == Editor::SettingsCategoryGroup::UIAppearance)
        return SettingsCategory::UIAppearance;
    if (descriptor.Group == Editor::SettingsCategoryGroup::SceneView)
        return SettingsCategory::Camera;
    return static_cast<SettingsCategory>(kRegistrySettingsCategoryBase + index);
}

TreeId FindSettingsTreeParent(const FastHashMap<TreeId, TreeId>& parentOf, TreeId id)
{
    const auto it = parentOf.find(id);
    return it != parentOf.end() ? it->second : 0;
}

std::string ResolveSettingsPageIdForLog(
    TreeId id,
    const std::vector<Editor::SettingsCategoryDescriptor>& registered,
    const std::vector<Editor::EditorVcsProviderDescriptor>& providers)
{
    const auto category = static_cast<SettingsCategory>(id);
    if (IsRegistrySettingsCategory(category))
    {
        const size_t registeredCount =
            std::min(registered.size(), static_cast<size_t>(kRegistrySettingsCategoryMaxCount));
        const size_t index = static_cast<size_t>(id - kRegistrySettingsCategoryBase);
        if (index < registeredCount && !registered[index].CategoryId.empty())
            return registered[index].CategoryId;
    }
    for (const BuiltInSettingsNode& entry : kBuiltInSettingsNodes)
    {
        if (entry.Category == category)
            return std::string(entry.PageId);
    }
    if (IsVcsProviderCategory(category))
    {
        const size_t providerCount =
            std::min(providers.size(), static_cast<size_t>(kVcsProviderCategoryMaxCount));
        const size_t index = static_cast<size_t>(id - kVcsProviderCategoryBase);
        if (index < providerCount && !providers[index].TypeId.empty())
            return std::string(kVcsProviderPageIdPrefix) + providers[index].TypeId;
    }
    return std::to_string(id);
}

void LogSettingsParentCycleWarning(std::span<const TreeId> cycleIds)
{
    if (cycleIds.empty())
        return;

    const auto registered = Editor::EditorSettingsRegistry::Get().Snapshot();
    const auto providers = Editor::EditorVcsProviderRegistry::Get().Snapshot();

    std::string chain;
    for (TreeId cycleId : cycleIds)
    {
        if (!chain.empty())
            chain += " -> ";
        chain += ResolveSettingsPageIdForLog(cycleId, registered, providers);
    }
    chain += " -> ";
    chain += ResolveSettingsPageIdForLog(cycleIds.front(), registered, providers);

    Logger::Log::Warning(
        "SettingsTreeDataProvider: parent cycle detected among settings pages: {} "
        "(break the ParentCategoryId cycle so these pages appear in the Settings tree)",
        chain);
}

} // namespace

SettingsTreeDataProvider::SettingsTreeDataProvider()
{
    for (const BuiltInSettingsNode& entry : kBuiltInSettingsNodes)
        m_Nodes[static_cast<TreeId>(entry.Category)] = {entry.Label, {}, entry.Expandable};

    for (const BuiltInSettingsNode& entry : kBuiltInSettingsNodes)
    {
        const TreeId id = static_cast<TreeId>(entry.Category);
        if (entry.Parent == SettingsCategory::Root)
            m_Roots.push_back(id);
        else
            m_Nodes[static_cast<TreeId>(entry.Parent)].Children.push_back(id);
    }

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
    // first so refreshes can recompose them. RefreshVcsProviderNodes populates
    // VersionControl's dynamic children and triggers RefreshRegistryNodes.
    m_LegacyRootChildren.InsertOrAssign(static_cast<TreeId>(SettingsCategory::ProjectSettings),
                                        m_Nodes[static_cast<TreeId>(SettingsCategory::ProjectSettings)].Children);
    m_LegacyRootChildren.InsertOrAssign(static_cast<TreeId>(SettingsCategory::UserSettings),
                                        m_Nodes[static_cast<TreeId>(SettingsCategory::UserSettings)].Children);
    m_LegacyRootChildren.InsertOrAssign(static_cast<TreeId>(SettingsCategory::UI),
                                        m_Nodes[static_cast<TreeId>(SettingsCategory::UI)].Children);
    RefreshVcsProviderNodes();
}

std::optional<SettingsCategory> SettingsTreeDataProvider::ResolvePageId(std::string_view pageId)
{
    if (pageId.empty())
        return std::nullopt;

    const auto registered = Editor::EditorSettingsRegistry::Get().Snapshot();
    const size_t registeredCount =
        std::min(registered.size(), static_cast<size_t>(kRegistrySettingsCategoryMaxCount));
    for (size_t i = 0; i < registeredCount; ++i)
    {
        if (registered[i].CategoryId == pageId)
            return ResolveRegistryCategoryTarget(registered[i], i);
    }

    for (const BuiltInSettingsNode& entry : kBuiltInSettingsNodes)
    {
        if (entry.PageId == pageId)
            return entry.Category;
    }

    if (pageId.starts_with(kVcsProviderPageIdPrefix))
    {
        const std::string_view providerTypeId = pageId.substr(kVcsProviderPageIdPrefix.size());
        if (!providerTypeId.empty())
        {
            const auto providers = Editor::EditorVcsProviderRegistry::Get().Snapshot();
            const size_t providerCount =
                std::min(providers.size(), static_cast<size_t>(kVcsProviderCategoryMaxCount));
            for (size_t i = 0; i < providerCount; ++i)
            {
                if (providers[i].TypeId == providerTypeId)
                    return static_cast<SettingsCategory>(kVcsProviderCategoryBase + i);
            }
        }
    }

    return std::nullopt;
}

std::vector<std::string> SettingsTreeDataProvider::ListPageIds()
{
    const auto registered = Editor::EditorSettingsRegistry::Get().Snapshot();
    const size_t registeredCount =
        std::min(registered.size(), static_cast<size_t>(kRegistrySettingsCategoryMaxCount));
    const auto providers = Editor::EditorVcsProviderRegistry::Get().Snapshot();
    const size_t providerCount =
        std::min(providers.size(), static_cast<size_t>(kVcsProviderCategoryMaxCount));

    std::vector<std::string> ids;
    ids.reserve(std::size(kBuiltInSettingsNodes) + providerCount + registeredCount);

    for (const BuiltInSettingsNode& entry : kBuiltInSettingsNodes)
        ids.emplace_back(entry.PageId);
    for (size_t i = 0; i < providerCount; ++i)
    {
        if (!providers[i].TypeId.empty())
            ids.push_back(std::string(kVcsProviderPageIdPrefix) + providers[i].TypeId);
    }
    for (size_t i = 0; i < registeredCount; ++i)
    {
        if (!registered[i].CategoryId.empty())
            ids.push_back(registered[i].CategoryId);
    }

    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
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

    bool registryLinksChanged = (m_LastRegistryLinks.size() != count);
    if (!registryLinksChanged)
    {
        for (size_t i = 0; i < count; ++i)
        {
            const RegistryParentLink& previous = m_LastRegistryLinks[i];
            if (previous.CategoryId != categories[i].CategoryId ||
                previous.ParentCategoryId != categories[i].ParentCategoryId ||
                previous.Group != static_cast<uint32_t>(categories[i].Group))
            {
                registryLinksChanged = true;
                break;
            }
        }
    }
    if (registryLinksChanged)
    {
        m_LastRegistryLinks.resize(count);
        for (size_t i = 0; i < count; ++i)
        {
            m_LastRegistryLinks[i] = {categories[i].CategoryId,
                                      categories[i].ParentCategoryId,
                                      static_cast<uint32_t>(categories[i].Group)};
        }
        m_ReportedCycleKeys.Clear();
    }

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

FlatSet<TreeId> SettingsTreeDataProvider::CollectAncestorIdsToExpand(const FlatSet<TreeId>& nodeIds) const
{
    FlatSet<TreeId> toExpand;
    if (nodeIds.Empty())
        return toExpand;

    // Build parent map (child id -> parent id).
    FastHashMap<TreeId, TreeId> parentOf;
    parentOf.reserve(m_Nodes.size());
    for (const auto& pair : m_Nodes)
    {
        for (TreeId childId : pair.second.Children)
            parentOf[childId] = pair.first;
    }
    for (TreeId rootId : m_Roots)
        parentOf[rootId] = 0; // roots have no parent

    std::vector<TreeId> walkPath;
    walkPath.reserve(kInitialAncestorWalkReserve);
    for (TreeId id : nodeIds)
    {
        walkPath.clear();
        walkPath.push_back(id);
        for (TreeId p = FindSettingsTreeParent(parentOf, id); p != 0; p = FindSettingsTreeParent(parentOf, p))
        {
            const auto cycleIt = std::find(walkPath.begin(), walkPath.end(), p);
            if (cycleIt != walkPath.end())
            {
                toExpand.Insert(p);
                const TreeId cycleKey = *std::min_element(cycleIt, walkPath.end());
                if (m_ReportedCycleKeys.Insert(cycleKey))
                    LogSettingsParentCycleWarning(std::span<const TreeId>(cycleIt, walkPath.end()));
                break;
            }
            if (!toExpand.Insert(p))
                break;
            walkPath.push_back(p);
        }
    }
    return toExpand;
}

FlatSet<TreeId> SettingsTreeDataProvider::GetAncestorIdsToExpandForSearch(const std::string& query) const
{
    if (query.empty())
        return {};
    RefreshVcsProviderNodes();
    const std::string lowerQuery = ToLowerAscii(query);

    // Find all node ids whose label contains the query.
    FlatSet<TreeId> matches;
    for (const auto& pair : m_Nodes)
    {
        const std::string lowerLabel = ToLowerAscii(pair.second.Label);
        if (lowerLabel.find(lowerQuery) != std::string::npos)
            matches.Insert(pair.first);
    }

    FlatSet<TreeId> toExpand = CollectAncestorIdsToExpand(matches);
    // Also expand matching nodes that have children so their children are visible.
    for (TreeId id : matches)
    {
        const auto it = m_Nodes.find(id);
        if (it != m_Nodes.end() && it->second.Expandable)
            toExpand.Insert(id);
    }
    return toExpand;
}

FlatSet<TreeId> SettingsTreeDataProvider::GetAncestorIdsToExpandForNodes(const FlatSet<TreeId>& nodeIds) const
{
    if (nodeIds.Empty())
        return {};
    RefreshVcsProviderNodes();
    return CollectAncestorIdsToExpand(nodeIds);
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
