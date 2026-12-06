#include "Engine/Build/ShipRules.h"

#include "AssetCore/PathNormalization.h"
#include "AssetDatabase/AssetRecord.h"
#include "Assets/AssetRegistry.h"
#include "Engine/Build/AssetCollector.h"
#include "Types/PathUtils.h"

namespace GameEngine
{

namespace
{

std::string FoldedKey(std::string_view relativePath)
{
    return AssetPaths::FoldStorePathKey(AssetPaths::CanonicalizeStorePath(std::string(relativePath)));
}

// Removes the last segment of a folded key: "data/maps" becomes "data", "data" becomes "".
void ToParentKey(std::string& key)
{
    const size_t slash = key.rfind('/');
    key.resize(slash == std::string::npos ? 0 : slash);
}

// A stored folder as messages spell it on every platform: "Data/Maps" becomes "Data/Maps/", the root stays "".
std::string FolderDisplay(std::string_view storedFolder)
{
    std::string display(storedFolder);
    if (!display.empty())
        display.push_back('/');
    return display;
}

} // namespace

ShipRules ShipRules::LoadFolderRules(const AssetRegistry& registry, std::string_view sourceAlias,
                                     std::vector<std::string>& outErrors)
{
    ShipRules rules;
    // A rule the store cannot read is still the user's rule: the export must not go on without it.
    for (const std::string& line : registry.ListSourceUnreadableFolderShipRules(sourceAlias))
        outErrors.push_back("The asset database holds a folder ship rule that cannot be read: " + line +
                            ". A rule names a folder under the asset root and one of always, never or inferred. Fix or "
                            "delete the line in AssetDatabase.assetdb, then set Ship in builds on the folder again in the Inspector.");
    for (const AssetDatabase::FolderShipRuleRecord& record : registry.ListSourceFolderShipRules(sourceAlias))
    {
        std::string folderDisplay = FolderDisplay(record.folder);
        const std::optional<ShipRule> rule = Parse(record.ship);
        if (!rule)
        {
            outErrors.push_back("The ship rule stored for " +
                                (folderDisplay.empty() ? std::string("the asset root") : "the folder " + folderDisplay) +
                                " is \"" + record.ship + "\". Set it again in the Inspector.");
            continue;
        }
        rules.m_Folders.InsertOrAssign(AssetPaths::FoldStorePathKey(record.folder),
                                       Resolved{*rule, Source::Folder, std::move(folderDisplay)});
    }
    return rules;
}

ShipRules ShipRules::LoadForExport(const AssetRegistry& registry, std::string_view sourceAlias,
                                   const std::filesystem::path& assetRoot, std::vector<std::string>& outErrors)
{
    ShipRules rules = LoadFolderRules(registry, sourceAlias, outErrors);
    // A rule whose folder is gone applies to nothing, and nothing else shows it: the export stops on it.
    for (const auto& [key, folderRule] : rules.m_Folders)
    {
        std::error_code ec;
        if (folderRule.Folder.empty() || std::filesystem::is_directory(assetRoot / PathFromUtf8(folderRule.Folder), ec))
            continue;
        outErrors.push_back("The folder " + folderRule.Folder + " is set to " + std::string(Label(folderRule.Rule)) +
                            " ship, but the folder is gone. Set Ship in builds on the folder that replaced it, then "
                            "clear this rule: make the folder " + folderRule.Folder +
                            " again, clear Ship in builds in the Inspector, then delete the folder.");
    }
    rules.LoadAssetRules(registry, sourceAlias, assetRoot, outErrors);
    return rules;
}

void ShipRules::LoadAssetRules(const AssetRegistry& registry, std::string_view sourceAlias,
                               const std::filesystem::path& assetRoot, std::vector<std::string>& outErrors)
{
    const std::string metaKey(kAssetMetaKey);
    registry.VisitSourceStoreRecords(sourceAlias, [&](const AssetDatabase::AssetRecord& record)
    {
        const auto stored = record.kv.find(metaKey);
        if (record.missing || stored == record.kv.end())
            return;
        const std::optional<ShipRule> rule = Parse(stored->second);
        const std::filesystem::path file = PathFromUtf8(record.path);
        const std::string display = SpelledRelativePath(assetRoot, assetRoot / file);
        if (!rule)
            outErrors.push_back("The ship rule stored for " + display + " is \"" + stored->second +
                                "\". Set it again in the Inspector.");
        else if (*rule == ShipRule::Always && !AssetCollector::IsShippableContent(file))
            outErrors.push_back(display + " is set to Always ship, but source files, Editor/ folders and build "
                                          "output never ship. Clear the rule.");
        else
            SetAssetRule(record.path, *rule);
    });
}

void ShipRules::SetAssetRule(std::string_view relativePath, ShipRule rule)
{
    m_Assets.InsertOrAssign(FoldedKey(relativePath), rule);
}

ShipRules::Resolved ShipRules::Resolve(std::string_view relativePath) const
{
    if (IsEmpty())
        return {};
    const std::string key = FoldedKey(relativePath);
    if (const ShipRule* own = m_Assets.Find(key))
        return {*own, Source::Asset, {}};
    if (const Resolved* ownFolder = m_Folders.Find(key))
        return *ownFolder;
    return ResolveInherited(relativePath);
}

std::optional<ShipRule> ShipRules::OwnRule(std::string_view relativePath) const
{
    const std::string key = FoldedKey(relativePath);
    if (const ShipRule* own = m_Assets.Find(key))
        return *own;
    if (const Resolved* ownFolder = m_Folders.Find(key))
        return ownFolder->Rule;
    return std::nullopt;
}

ShipRules::Resolved ShipRules::ResolveInherited(std::string_view relativePath) const
{
    if (m_Folders.Empty())
        return {};
    std::string key = FoldedKey(relativePath);
    // The nearest folder first: the path's own folder, then each parent, then the root.
    while (!key.empty())
    {
        ToParentKey(key);
        if (const Resolved* found = m_Folders.Find(key))
            return *found;
    }
    return {};
}

bool ShipRules::HasAlwaysRule() const
{
    for (const auto& folder : m_Folders)
        if (folder.second.Rule == ShipRule::Always)
            return true;
    for (const auto& asset : m_Assets)
        if (asset.second == ShipRule::Always)
            return true;
    return false;
}

void ShipRules::ReportNeverEntries(const AssetManifest& manifest, const std::filesystem::path& assetRoot,
                                   std::string_view consequence, std::vector<std::string>& outErrors) const
{
    if (IsEmpty())
        return;
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        std::string relative;
        if (!AssetPaths::TryMakeCanonicalRelativePath(assetRoot, entry.sourcePath, relative))
            continue;
        const Resolved resolved = Resolve(relative);
        if (resolved.Rule == ShipRule::Never)
            outErrors.push_back(DescribeNever(SpelledRelativePath(assetRoot, entry.sourcePath), resolved) + ", but " +
                                std::string(consequence));
    }
}

std::string ShipRules::SpelledRelativePath(const std::filesystem::path& assetRoot, const std::filesystem::path& file)
{
    // The registry folds paths on case-insensitive file systems. fs::relative reads the spelling on disk.
    std::error_code ec;
    const std::filesystem::path relative = std::filesystem::relative(file, assetRoot, ec);
    if (!ec && !relative.empty() && *relative.begin() != "..")
        return PathToUtf8(relative);
    std::string canonical;
    return AssetPaths::TryMakeCanonicalRelativePath(assetRoot, file, canonical) ? canonical : std::string();
}

std::string ShipRules::DescribeNever(std::string_view relativePath, const Resolved& resolved)
{
    std::string sentence = std::string(relativePath) + " is set to Never ship";
    if (resolved.From == Source::Asset)
        sentence += " (from its own rule)";
    else if (resolved.From == Source::Folder)
        sentence += " (from " + DescribeFolder(resolved) + ")";
    return sentence;
}

std::string ShipRules::DescribeFolder(const Resolved& resolved)
{
    return resolved.Folder.empty() ? std::string("the asset root's folder rule") : "its folder " + resolved.Folder;
}

std::optional<ShipRule> ShipRules::Parse(std::string_view text)
{
    if (text == "always")
        return ShipRule::Always;
    if (text == "never")
        return ShipRule::Never;
    if (text == "inferred")
        return ShipRule::Inferred;
    return std::nullopt;
}

std::string_view ShipRules::ToText(ShipRule rule)
{
    switch (rule)
    {
    case ShipRule::Always:
        return "always";
    case ShipRule::Never:
        return "never";
    case ShipRule::Inferred:
        break;
    }
    return "inferred";
}

std::string_view ShipRules::Label(ShipRule rule)
{
    switch (rule)
    {
    case ShipRule::Always:
        return "Always";
    case ShipRule::Never:
        return "Never";
    case ShipRule::Inferred:
        break;
    }
    return "Inferred";
}

} // namespace GameEngine
