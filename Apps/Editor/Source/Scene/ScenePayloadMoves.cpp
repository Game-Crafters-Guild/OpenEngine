#include "Scene/ScenePayloadMoves.h"

#include "Assets/AssetPathKey.h"
#include "Components/Terrain/Terrain.h"
#include "ECS/ECSTemplates.h"
#include "Scene/SceneBackupRecovery.h"
#include "Terrain/TerrainZonePayloadSaver.h"

#include <algorithm>
#include <string>

namespace GameEngine::Editor
{

void ScenePayloadMoves::Record(std::span<const PlacedScenePayload> placed, const std::filesystem::path& savedScenePath,
                               const std::optional<std::filesystem::path>& openScenePath)
{
    for (const PlacedScenePayload& payload : placed)
    {
        if (payload.Kind == ECS::GetComponentTypeId<Components::Terrain>() || payload.Before.IsNull()
            || payload.After.IsNull() || payload.Before == payload.After)
            continue;
        // A chain of saves resolves in one step: every reference that resolved to Before resolves to After now.
        for (auto& [replaced, current] : m_Replaced)
        {
            if (current == payload.Before)
                current = payload.After;
        }
        m_Replaced.InsertOrAssign(payload.Before, payload.After);
    }

    const std::string savedZones = AssetPathKey(SceneZonesFolderFor(savedScenePath));
    std::erase_if(m_FormerZonesFolders,
                  [&savedZones](const std::filesystem::path& folder) { return AssetPathKey(folder) == savedZones; });
    if (!openScenePath.has_value() || openScenePath->empty())
        return;
    std::filesystem::path openZones = SceneZonesFolderFor(*openScenePath);
    const std::string openKey = AssetPathKey(openZones);
    if (openKey != savedZones
        && std::ranges::none_of(m_FormerZonesFolders, [&openKey](const std::filesystem::path& folder)
                                { return AssetPathKey(folder) == openKey; }))
        m_FormerZonesFolders.push_back(std::move(openZones));
}

GUID ScenePayloadMoves::Resolve(const GUID& guid) const
{
    const GUID* current = m_Replaced.Find(guid);
    return current ? *current : guid;
}

} // namespace GameEngine::Editor
