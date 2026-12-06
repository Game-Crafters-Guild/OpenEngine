#include "Terrain/TerrainZonePayloadSaver.h"

#include "Scene/SceneBackupRecovery.h"

#include "Assets/AssetRegistry.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainZonePayload.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <string>
#include <system_error>
#include <tuple>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

// Points the zone component of kind `typeId` on `entity` at `guid`.
void SetZonePayloadRef(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId, const GUID& guid)
{
    TerrainECS::ForEachZoneKind([&]<typename TZone>()
    {
        if (typeId != ECS::GetComponentTypeId<TZone>())
            return;
        if (const auto* c = world.GetComponent<TZone>(entity))
        {
            TZone updated = *c;
            updated.PayloadRef.Set(guid);
            world.AddComponentImmediate(entity, updated);
        }
    });
}
// Writes `payload` as the whole of `target` through FileSystem::ReplaceFileContents, so a crash during the write
// keeps the last good file.
bool WritePayloadFile(const std::filesystem::path& target, const TerrainECS::TerrainZonePayload& payload)
{
    const std::vector<uint8> bytes = TerrainECS::EncodeZonePayload(payload);
    if (FileSystem::ReplaceFileContents(target, {reinterpret_cast<const char*>(bytes.data()), bytes.size()}))
        return true;
    Logger::Log::Warning("Terrain zone payload: {} was not written: its temporary file beside it did not write, or "
                         "the move onto it failed. Check write access to the folder and the length of the path.",
                         PathToUtf8(target));
    return false;
}

// Records every entry of `staged` in the scene's backup manifest in one write, then writes each staged file.
// `payloads[i]` is the payload of `staged[i]`. Returns the number of staged files written.
uint32_t WriteStagedPayloads(const std::filesystem::path& scenePath, const std::vector<StagedZonePayload>& staged,
                             const std::vector<const TerrainECS::TerrainZonePayload*>& payloads,
                             ZonePayloadStagingLedger& ledger)
{
    if (staged.empty() || !RecordStagedZonePayloads(scenePath, staged))
        return 0;
    uint32_t written = 0;
    for (size_t i = 0; i < staged.size(); ++i)
    {
        const std::filesystem::path stagedTarget =
            StagedZonePayloadPathFor(scenePath, staged[i].Guid, staged[i].LivePath);
        std::error_code ec;
        std::filesystem::create_directories(stagedTarget.parent_path(), ec);
        if (!WritePayloadFile(stagedTarget, *payloads[i]))
            continue;
        ledger.StagedDataVersions[staged[i].Guid] = payloads[i]->DataVersion;
        ++written;
    }
    return written;
}
} // namespace

uint32_t FlushDirtyZonePayloads(ECS::World& world, const std::filesystem::path& scenePath,
                                AssetRegistry& registry, TerrainECS::TerrainService& service,
                                ZonePayloadFlushMode mode, ZonePayloadStagingLedger* stagingLedger)
{
    const bool staging = mode == ZonePayloadFlushMode::BackupExistingOnly;
    if (staging && !stagingLedger)
    {
        Logger::Log::Warning("Terrain zone payload: backup staging requires a ledger — skipped");
        return 0;
    }

    // Companion payload folder next to the scene (under the asset root, so the
    // scene's [resource] paths resolve relative to it).
    const std::filesystem::path zonesDir = SceneZonesFolderFor(scenePath);

    // Collect zones first — the swap below mutates components, so don't iterate
    // and mutate in the same pass. (entity, payload GUID, zone kind).
    std::vector<std::tuple<ECS::EntityHandle, GUID, ECS::ComponentTypeId>> zones;
    TerrainECS::ForEachZoneKind([&]<typename TZone>()
    {
        world.Query<ECS::Read<TZone>>().IncludeDisabled().Each(
            [&](ECS::EntityHandle e, const TZone& z)
            { zones.emplace_back(e, z.PayloadRef.ToGuid(), ECS::GetComponentTypeId<TZone>()); });
    });

    uint32_t written = 0;
    std::vector<StagedZonePayload> staged;
    std::vector<const TerrainECS::TerrainZonePayload*> stagedPayloads;
    for (const auto& [entity, guid, kind] : zones)
    {
        if (guid.IsNull())
            continue;
        const TerrainECS::TerrainZonePayload* payload = service.GetZonePayload(guid);
        if (!payload || !payload->NeedsSave)
            continue;
        GUID savedGuid = guid;

        // An existing file-backed .tzone for this GUID is the write anchor
        // (keeps the GUID stable across re-saves).
        std::filesystem::path liveTarget;
        bool hasExisting = false;
        AssetMetadata meta{};
        if (registry.TryGetAssetMetadata(guid, meta) && !meta.Path.empty()
            && LowerCaseExtension(meta.Path) == ".tzone")
        {
            liveTarget = meta.Path;
            hasExisting = true;
        }

        if (!hasExisting)
        {
            // The backup timer never mints a file (nor the ref-swap it would
            // force); an unsaved zone waits for the next explicit Save.
            if (staging)
                continue;
            std::error_code ec;
            std::filesystem::create_directories(zonesDir, ec);
            liveTarget = zonesDir / (guid.ToString() + ".tzone");
        }

        if (staging)
        {
            // Idempotent per stroke: skip zones whose payload hasn't changed
            // since the last staging tick.
            const auto it = stagingLedger->StagedDataVersions.find(guid);
            if ((it != stagingLedger->StagedDataVersions.end() && it->second == payload->DataVersion)
                || std::ranges::find(staged, guid, &StagedZonePayload::Guid) != staged.end())
                continue;
            // NeedsSave stays set: the live .tzone is still unwritten and the
            // next explicit Save must persist it.
            staged.push_back({guid, liveTarget});
            stagedPayloads.push_back(payload);
            continue;
        }

        if (!WritePayloadFile(liveTarget, *payload))
            continue;

        // The live bytes now supersede any staged autosave sibling; a stale
        // sibling left behind would be offered as recovery after a later crash.
        {
            std::error_code ec;
            std::filesystem::remove(StagedZonePayloadPathFor(scenePath, guid, liveTarget), ec);
        }
        if (stagingLedger)
            stagingLedger->StagedDataVersions.erase(guid);

        if (mode == ZonePayloadFlushMode::SaveMintAndSwap)
        {
            // RegisterAssetByPath normalizes + registers + resolves in one step: a
            // raw GetAssetGUID on the absolute live path returns null on web, which
            // would leave the component on the minted GUID no reload can resolve.
            const auto registered = registry.RegisterAssetByPath(liveTarget);
            const GUID fileGuid = registered.IsOk() ? registered.Value() : GUID::Null();
            if (!fileGuid.IsNull() && fileGuid != guid)
            {
                // Swap the component reference + re-key the store to the file-backed
                // (derived) GUID so a reload resolves it from the path.
                SetZonePayloadRef(world, entity, kind, fileGuid);
                TerrainECS::TerrainZonePayload moved = *payload;
                service.SetZonePayload(fileGuid, std::move(moved));
                service.EvictZonePayload(guid);
                savedGuid = fileGuid;
            }
        }

        service.MarkZonePayloadSaved(savedGuid);
        ++written;
    }
    if (staging)
        written = WriteStagedPayloads(scenePath, staged, stagedPayloads, *stagingLedger);

    if (written > 0)
        Logger::Log::Info("Terrain zone payloads: {} {} .tzone {} {}", staging ? "staged" : "wrote", written,
                          staging ? "backup(s) in the backup folder of" : "file(s) for",
                          PathToUtf8(scenePath.filename()));
    return written;
}

void AssignSavedSceneToTerrains(ECS::World& world, const std::optional<std::filesystem::path>& previousScenePath,
                                const std::filesystem::path& scenePath, AssetRegistry& registry)
{
    const GUID previousScene = previousScenePath ? registry.GetOrCreateAssetGUID(*previousScenePath) : GUID{};
    const GUID savedScene = registry.GetOrCreateAssetGUID(scenePath);
    // A null identity is a terrain added since the last save: it belongs to the document.
    world.Query<ECS::Write<Components::Terrain>>().Each(
        [&previousScene, &savedScene](Components::Terrain& terrain)
        {
            if (terrain.BakeOriginScene.IsNull() || terrain.BakeOriginScene == previousScene)
                terrain.BakeOriginScene = savedScene;
        });
}

} // namespace GameEngine::Editor
