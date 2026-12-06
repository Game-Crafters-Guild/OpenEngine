#include "Inspectors/ShipRules/SetShipRuleCommand.h"

#include "AssetCore/Asset.h"
#include "AssetCore/PathNormalization.h"
#include "AssetDatabase/AssetRecord.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <utility>

namespace GameEngine::Editor
{

namespace
{

AssetRegistry& Registry()
{
    return EngineCore::GetInstance().GetAssetManager().GetRegistry();
}

// The asset's path in the registry; empty when the GUID does not resolve.
std::filesystem::path CurrentPath(const GUID& asset)
{
    AssetMetadata metadata{};
    if (asset.IsNull() || !Registry().TryGetAssetMetadata(asset, metadata))
        return {};
    return metadata.Path;
}

} // namespace

SetShipRuleCommand::SetShipRuleCommand(const std::vector<std::filesystem::path>& paths, std::optional<ShipRule> rule,
                                       std::function<void()> onWritten)
    : m_Rule(rule), m_OnWritten(std::move(onWritten))
{
    for (const std::filesystem::path& path : paths)
    {
        Target target;
        std::error_code ec;
        if (std::filesystem::is_directory(path, ec))
        {
            target.IsFolder = true;
            if (!Registry().TryFindSourceOf(path, target.SourceAlias, target.Folder))
                Logger::Log::Error("Ship rules: no mounted asset source holds the folder {}.", PathToUtf8(path));
        }
        else
            target.Asset = EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(path);
        m_Targets.push_back(std::move(target));
    }
}

void SetShipRuleCommand::Do()
{
    if (!m_PreviousCaptured)
    {
        for (Target& target : m_Targets)
            ReadPrevious(target);
        m_PreviousCaptured = true;
    }
    for (const Target& target : m_Targets)
    {
        std::optional<std::string> text;
        if (m_Rule)
            text = std::string(ShipRules::ToText(*m_Rule));
        Write(target, text);
    }
    if (m_OnWritten)
        m_OnWritten();
}

void SetShipRuleCommand::Undo()
{
    for (const Target& target : m_Targets)
    {
        // A folder record gets back its stored spelling too, so undo leaves the committed file as it was.
        Target previous = target;
        previous.Folder = target.PreviousFolder;
        Write(previous, target.Previous);
    }
    if (m_OnWritten)
        m_OnWritten();
}

void SetShipRuleCommand::ReadPrevious(Target& target)
{
    target.Previous.reset();
    target.PreviousFolder = target.Folder;
    if (target.IsFolder)
    {
        const std::string key = AssetPaths::FoldStorePathKey(target.Folder);
        for (const AssetDatabase::FolderShipRuleRecord& record : Registry().ListSourceFolderShipRules(target.SourceAlias))
        {
            if (AssetPaths::FoldStorePathKey(record.folder) != key)
                continue;
            target.Previous = record.ship;
            target.PreviousFolder = record.folder;
            return;
        }
        return;
    }
    const std::filesystem::path path = CurrentPath(target.Asset);
    std::string stored;
    if (!path.empty() && Registry().TryGetMetaValue(path, std::string(ShipRules::kAssetMetaKey), stored))
        target.Previous = std::move(stored);
}

void SetShipRuleCommand::Write(const Target& target, const std::optional<std::string>& text)
{
    if (target.IsFolder)
    {
        const bool folderWritten =
            !target.SourceAlias.empty() &&
            (text ? Registry().SetSourceFolderShipRule(target.SourceAlias, target.Folder, *text)
                  : Registry().ClearSourceFolderShipRule(target.SourceAlias, target.Folder));
        if (!folderWritten)
            Logger::Log::Error("Ship rules: cannot write the ship rule of the folder {} to the asset database. The "
                               "folder keeps its rule.",
                               target.Folder);
        return;
    }
    const std::filesystem::path path = CurrentPath(target.Asset);
    const std::string key(ShipRules::kAssetMetaKey);
    const bool written =
        !path.empty() && (text ? Registry().SetMetaValue(path, key, *text) : Registry().RemoveMetaValue(path, key));
    if (!written)
        Logger::Log::Error("Ship rules: cannot write the ship rule of {} to the asset database. The asset keeps its "
                           "rule.",
                           path.empty() ? target.Asset.ToString() : PathToUtf8(path));
}

} // namespace GameEngine::Editor
