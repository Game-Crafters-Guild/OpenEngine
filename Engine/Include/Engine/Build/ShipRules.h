#pragma once

#include "Types/FlatMap.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{

class AssetRegistry;
struct AssetManifest;

/// Whether an asset ships in a game export.
enum class ShipRule : uint8_t
{
    Inferred, ///< Ships when a built scene or another shipped asset uses it.
    Always,   ///< Ships on every platform with what it uses, also when nothing uses it.
    Never,    ///< Never ships. The export fails when a shipped asset uses it.
};

/// The ship rules of a source's asset root, all held in its asset database. An asset's own rule is the kv
/// key kAssetMetaKey. A folder's rule is a folder record, and sets the rule for everything under that folder.
/// The asset's own rule wins, then the nearest folder rule above it. With neither, the rule is Inferred.
class ShipRules
{
public:
    /// The asset database kv key of an asset's own rule: "always", "never" or "inferred".
    static constexpr std::string_view kAssetMetaKey = "assets.build.ship";

    /// What sets a resolved rule.
    enum class Source : uint8_t
    {
        Default, ///< No rule: Inferred.
        Asset,   ///< The asset's own kv rule.
        Folder,  ///< A folder rule: the folder's own, or the nearest one above.
    };

    /// The rule for one path and what sets it.
    struct Resolved
    {
        ShipRule Rule = ShipRule::Inferred;
        Source From = Source::Default;
        /// For Source::Folder, the root-relative folder whose rule applies ("Data/"; "" for the asset root).
        std::string Folder;
    };

    /// The folder rules that the store of `sourceAlias` holds. A stored text that is not a rule adds one
    /// sentence to `outErrors` that names the folder, and sets no rule.
    static ShipRules LoadFolderRules(const AssetRegistry& registry, std::string_view sourceAlias,
                                     std::vector<std::string>& outErrors);

    /// The folder rules and the own asset rules that the store of `sourceAlias` (mounted at `assetRoot`) holds,
    /// for an export. A stored text that is not a rule, and Always on content that never ships, add a sentence
    /// to `outErrors`.
    static ShipRules LoadForExport(const AssetRegistry& registry, std::string_view sourceAlias,
                                   const std::filesystem::path& assetRoot, std::vector<std::string>& outErrors);

    /// The rule for `relativePath`, relative to the asset root the rules were loaded from: its own rule
    /// (an asset's kv rule, or a folder's own rule), else the nearest folder rule above it.
    Resolved Resolve(std::string_view relativePath) const;

    /// The own rule of `relativePath`: an asset's kv rule, or a folder's own rule. Empty when it has none.
    std::optional<ShipRule> OwnRule(std::string_view relativePath) const;

    /// The rule `relativePath` gets from the folder rules above it, without its own rule.
    Resolved ResolveInherited(std::string_view relativePath) const;

    /// True when no asset rule and no folder rule sets a rule.
    bool IsEmpty() const { return m_Folders.Empty() && m_Assets.Empty(); }

    /// True when a folder rule or an asset's own rule sets Always.
    bool HasAlwaysRule() const;

    /// Adds one sentence to `outErrors` for each manifest entry whose source is under `assetRoot`
    /// and whose rule is Never: "<path> is set to Never ship (from its folder <folder>), but <consequence>"
    /// (DescribeNever).
    void ReportNeverEntries(const AssetManifest& manifest, const std::filesystem::path& assetRoot,
                            std::string_view consequence, std::vector<std::string>& outErrors) const;

    /// "<path> is set to Never ship (from its own rule)" for an asset's rule, or "(from <DescribeFolder>)" for a
    /// folder rule: the start of every Never error.
    static std::string DescribeNever(std::string_view relativePath, const Resolved& resolved);

    /// The folder of a folder rule in words: "its folder Data/", or "the asset root's folder rule".
    static std::string DescribeFolder(const Resolved& resolved);

    /// The rule a stored text names ("always", "never", "inferred"); empty for any other text.
    static std::optional<ShipRule> Parse(std::string_view text);

    /// The stored text of `rule`: "always", "never" or "inferred".
    static std::string_view ToText(ShipRule rule);

    /// The name the Inspector and the export messages show for `rule`: "Inferred", "Always" or "Never".
    static std::string_view Label(ShipRule rule);

    /// `file` relative to `assetRoot` in its spelling on disk, for messages; "" when it is outside the root.
    static std::string SpelledRelativePath(const std::filesystem::path& assetRoot, const std::filesystem::path& file);

private:
    // Adds the own asset rules that the store of `sourceAlias` holds.
    void LoadAssetRules(const AssetRegistry& registry, std::string_view sourceAlias,
                        const std::filesystem::path& assetRoot, std::vector<std::string>& outErrors);
    // Sets the own rule of the asset at `relativePath`.
    void SetAssetRule(std::string_view relativePath, ShipRule rule);

    FlatMap<std::string, Resolved> m_Folders; // Folded root-relative folder key ("" for the root).
    FlatMap<std::string, ShipRule> m_Assets;  // Folded root-relative asset key.
};

} // namespace GameEngine
