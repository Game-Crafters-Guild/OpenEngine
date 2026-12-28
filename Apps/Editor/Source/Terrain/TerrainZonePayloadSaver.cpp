#include "Terrain/TerrainZonePayloadSaver.h"

#include "Editor/Entities/EntityDisplayName.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneIO.h"
#include "Scene/ScenePayloadMoves.h"
#include "Scene/ScenePayloadRoot.h"
#include "Terrain/ChangedTerrainFile.h"

#include "Assets/AssetRegistry.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainZonePayload.h"
#include "Types/FlatMap.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <format>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

constexpr const char* kZoneExtension = ".tzone";

// StagedZonePayload::LiveWriteTime of strokes that began from no file. No file has this time, so a restore does not write
// over a file that is there. Not file_time_type::min(): the manifest keeps 64 bits, and that value has more on macOS.
constexpr std::filesystem::file_time_type kBeganFromNoFile{
    std::filesystem::file_time_type::duration{std::numeric_limits<int64>::min()}};

struct Zone
{
    ECS::EntityHandle Entity;
    GUID Payload; // the reference
    ECS::ComponentTypeId Kind = 0;
    // No save writes a new reference of this zone (Scene::IsEntityOfSubscene), so it keeps its payload file.
    bool InSubscene = false;
};

// Every zone of `world`, disabled ones too, those of the open scene before those of its subscenes. A caller that changes
// the components collects them first, so it does not change a component during the query.
std::vector<Zone> CollectZones(ECS::World& world)
{
    std::vector<Zone> zones;
    TerrainECS::ForEachZoneKind([&]<typename TZone>()
    {
        world.Query<ECS::Read<TZone>>().IncludeDisabled().Each(
            [&](ECS::EntityHandle e, const TZone& z)
            { zones.push_back({e, z.PayloadRef.ToGuid(), ECS::GetComponentTypeId<TZone>()}); });
    });
    for (Zone& zone : zones)
        zone.InSubscene = Scene::IsEntityOfSubscene(world, zone.Entity);
    std::ranges::stable_sort(zones, {}, &Zone::InSubscene);
    return zones;
}

// True when a zone that came with a subscene names `payload`, so the texels and their unsaved changes are its own.
bool IsPayloadOfSubscene(std::span<const Zone> zones, const GUID& payload)
{
    return std::ranges::any_of(zones,
                               [&payload](const Zone& zone) { return zone.InSubscene && zone.Payload == payload; });
}

// The .tzone file that `payload` is read from; empty when it has none.
std::filesystem::path ZoneFileOf(const AssetRegistry& registry, const GUID& payload)
{
    AssetMetadata meta{};
    if (!payload.IsNull() && registry.TryGetAssetMetadata(payload, meta) &&
        LowerCaseExtension(meta.Path) == kZoneExtension)
        return meta.Path;
    return {};
}

// The .tzone file that a save to `root` writes in place with the unsaved changes of `zone`; empty when it writes a new
// file or none.
std::filesystem::path FileSavedInPlace(const Zone& zone, const ScenePayloadRoot& root, const AssetRegistry& registry,
                                       const TerrainECS::TerrainService& service)
{
    const TerrainECS::TerrainZonePayload* payload = service.GetZonePayload(zone.Payload);
    if (!payload || !payload->NeedsSave)
        return {};
    std::filesystem::path file = ZoneFileOf(registry, zone.Payload);
    return !zone.InSubscene && root.Moves(file) ? std::filesystem::path{} : file;
}

// Writes `payload` as the whole of `target` through FileSystem::ReplaceFileContents, so a crash during the write
// keeps the last good file. Empty when it is written, else the reason.
std::string WritePayloadFile(const std::filesystem::path& target, const TerrainECS::TerrainZonePayload& payload)
{
    const std::vector<uint8> bytes = TerrainECS::EncodeZonePayload(payload);
    std::string reason;
    if (FileSystem::ReplaceFileContents(target, {reinterpret_cast<const char*>(bytes.data()), bytes.size()}, &reason))
        return {};
    Logger::Log::Warning("Terrain zone payload: {} was not written: {}. Check write access to the folder and the length "
                         "of the path.",
                         PathToUtf8(target), reason);
    return reason;
}

// Records every entry of `staged` in the scene's backup manifest in one write, then writes each staged file.
// `payloads[i]` is the payload of `staged[i]`. Returns the number of staged files written.
uint32_t WriteStagedPayloads(const std::filesystem::path& scenePath, const std::vector<StagedZonePayload>& staged,
                             const std::vector<const TerrainECS::TerrainZonePayload*>& payloads,
                             ZonePayloadStagingLedger& ledger)
{
    if (staged.empty())
        return 0;
    if (!RecordStagedZonePayloads(scenePath, staged))
    {
        ledger.UnstagedFile = staged.front().LivePath;
        return 0;
    }
    uint32_t written = 0;
    for (size_t i = 0; i < staged.size(); ++i)
    {
        const std::filesystem::path stagedTarget =
            StagedZonePayloadPathFor(scenePath, staged[i].Guid, staged[i].LivePath);
        if (!WritePayloadFile(stagedTarget, *payloads[i]).empty())
        {
            ledger.UnstagedFile = staged[i].LivePath;
            continue;
        }
        ledger.StagedZones.InsertOrAssign(staged[i].Guid,
                                          DescribeStagedCopy(payloads[i]->DataVersion, stagedTarget,
                                                             staged[i].LivePath));
        ++written;
    }
    return written;
}

// The write time of the file from which the unsaved strokes on the payload `guid` began: the one that the editor saw when
// it last read or wrote the file. A file that another program wrote since then has another time. kBeganFromNoFile when
// the editor did not read a file.
std::filesystem::file_time_type StrokesBeganFrom(const TerrainECS::TerrainService& service, const GUID& guid)
{
    const FileSystem::FileFacts* noted = service.FindZonePayloadFile(guid);
    return noted ? std::filesystem::file_time_type(std::filesystem::file_time_type::duration(noted->WriteTime))
                 : kBeganFromNoFile;
}

} // namespace

void SetPayloadReference(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId, const GUID& guid)
{
    if (typeId == ECS::GetComponentTypeId<Components::Terrain>())
    {
        if (const auto* terrain = world.GetComponent<Components::Terrain>(entity))
        {
            Components::Terrain updated = *terrain;
            updated.HeightLayerGuid.Set(guid);
            world.AddComponentImmediate(entity, updated);
        }
        return;
    }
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

StagedTerrainCopy DescribeStagedCopy(uint64_t version, const std::filesystem::path& file,
                                     const std::filesystem::path& liveFile)
{
    return {.Version = version, .File = file, .WriteTime = WriteTimeOf(file), .LiveWriteTime = WriteTimeOf(liveFile)};
}

void MarkStagedCopies(const std::filesystem::path& scenePath, ZonePayloadStagingLedger& ledger)
{
    if (ledger.StagedZones.Empty() && ledger.StagedHeightLayers.Empty())
        return;
    // The next manifest does not name a copy that has no entry now, so autosave must write such a copy again.
    const SceneRecoveryScan scan = ScanForSceneRecovery(scenePath);
    const std::vector<std::filesystem::path> found =
        scan.PlacedByName ? std::vector<std::filesystem::path>{} : scan.StagedPayloads;
    const auto stateOf = [&found](const StagedTerrainCopy& copy)
    {
        // The backup folder can have moved with its scene. The file keeps its name and its write time.
        const auto file = std::ranges::find(found, copy.File.filename(), &std::filesystem::path::filename);
        if (file == found.end())
            return StagedCopyState::Gone;
        return !copy.WriteTime || WriteTimeOf(*file) == copy.WriteTime ? StagedCopyState::Present
                                                                       : StagedCopyState::Replaced;
    };
    for (auto& [zone, copy] : ledger.StagedZones)
        copy.State = stateOf(copy);
    for (auto& [planet, copy] : ledger.StagedHeightLayers)
        copy.State = stateOf(copy);
}

bool NeedsStagedCopy(ZonePayloadStagingLedger& ledger, StagedTerrainCopy* copy, uint64_t version,
                     const std::filesystem::path& liveFile)
{
    if (!copy || copy->Version != version)
        return true;
    if (copy->State == StagedCopyState::Present)
        return false;
    const std::optional<std::filesystem::file_time_type> liveWriteTime = WriteTimeOf(liveFile);
    const bool isSavedSince = liveWriteTime && liveWriteTime != copy->LiveWriteTime;
    if (copy->State == StagedCopyState::Gone && !isSavedSince)
        return true;
    ledger.MissesStrokesForAnotherEditor = true;
    if (std::exchange(copy->ReportedLiveWriteTime, liveWriteTime) != liveWriteTime)
        Logger::Log::Warning(
            "Scene backup: another editor {} its own changes to '{}' after the last autosave of yours. Your changes to "
            "it are in no backup until you change it again. {}",
            isSavedSince ? "saved" : "autosaved", PathToUtf8(liveFile),
            isSavedSince ? "Save Scene asks before it writes them over the saved ones."
                         : "Save the scene to keep them.");
    return false;
}

bool CopyScenePayloadFile(const std::filesystem::path& from, const std::filesystem::path& to)
{
    if (!FileSystem::CopyFileContents(from, to))
        return false;
    // The next save writes the copy, also when version control keeps its source read-only.
    std::filesystem::path extended;
    std::error_code ignored;
    std::filesystem::permissions(FileSystem::SystemPathOf(to, extended), std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add, ignored);
    return true;
}

std::string UnwrittenPayloadReason(const std::filesystem::path& file, std::string_view reason)
{
    return std::format("the payload file '{}' was not written: {}. Check that the file and its folder can be written",
                       PathToUtf8(file), reason);
}

std::string ChangedPayloadReason(const std::filesystem::path& file)
{
    return std::format("another program changed '{}', and that file stays as it is", PathToUtf8(file));
}

std::string UncopiedPayloadReason(const std::filesystem::path& from, const std::filesystem::path& to)
{
    return std::format("the payload file '{}' was not copied to '{}'; check that the first file is on the disk and that "
                       "the folder of the second can be written",
                       PathToUtf8(from), PathToUtf8(to));
}

void RemoveEmptiedPayloadFiles(const ScenePayloadPlacements& placements)
{
    for (const std::filesystem::path& file : placements.EmptiedFiles)
    {
        std::filesystem::path extended;
        std::error_code ec;
        std::filesystem::remove(FileSystem::SystemPathOf(file, extended), ec);
    }
}

std::string UnregisteredPayloadReason(const std::filesystem::path& file)
{
    return std::format("the project does not keep the files of the folder of '{}' as assets; save the scene in another "
                       "folder",
                       PathToUtf8(file));
}

void ZonePayloadStagingLedger::BeginFlush()
{
    UnstagedFile.clear();
    MissesEmptiedSculpt = false;
    MissesStrokesForAnotherEditor = false;
    WithoutBackup.clear();
    for (StagedNewPayload& payload : NewPayloads)
        payload.Used = false;
}

const StagedNewPayload& StageForNewFile(ZonePayloadStagingLedger& ledger, const ScenePayloadRoot& root,
                                        AssetRegistry& registry, ECS::EntityHandle entity, ECS::ComponentTypeId kind,
                                        const GUID& reference, const char* extension)
{
    const bool isPlanet = kind == ECS::GetComponentTypeId<Components::Terrain>();
    const StagedNewPayload* shared = nullptr;
    for (StagedNewPayload& known : ledger.NewPayloads)
    {
        if (known.Kind != kind || known.Reference != reference || !root.IsInZonesFolder(known.File))
            continue;
        if (known.Entity == entity)
        {
            known.Used = true;
            return known;
        }
        if (!isPlanet)
            shared = &known;
    }
    StagedNewPayload payload{.Entity = entity, .Kind = kind, .Reference = reference, .Used = true};
    payload.File = shared ? shared->File : root.FileFor({}, GUID::Generate().ToString() + extension);
    payload.FileGuid = shared ? shared->FileGuid : registry.GetOrCreateAssetGUID(payload.File);
    return ledger.NewPayloads.emplace_back(std::move(payload));
}

// True when the last flush used `payload` and its staged copy is on the disk.
static bool HasStagedCopy(const StagedNewPayload& payload, const std::filesystem::path& scenePath)
{
    std::filesystem::path extended;
    std::error_code ec;
    const std::filesystem::path staged = StagedZonePayloadPathFor(scenePath, payload.FileGuid, payload.File);
    return payload.Used && std::filesystem::is_regular_file(FileSystem::SystemPathOf(staged, extended), ec);
}

BackupPayloadReferences::BackupPayloadReferences(ECS::World& world, const ZonePayloadStagingLedger& ledger,
                                                 const std::filesystem::path& scenePath)
    : m_World(world)
{
    std::ranges::copy_if(ledger.NewPayloads, std::back_inserter(m_Named),
                         [&scenePath](const StagedNewPayload& payload) { return HasStagedCopy(payload, scenePath); });
    for (const StagedNewPayload& payload : m_Named)
        SetPayloadReference(m_World, payload.Entity, payload.Kind, payload.FileGuid);
}

BackupPayloadReferences::~BackupPayloadReferences()
{
    for (const StagedNewPayload& payload : m_Named)
        SetPayloadReference(m_World, payload.Entity, payload.Kind, payload.Reference);
}

void RecordBackupSceneOfPayloads(ZonePayloadStagingLedger& ledger, const std::filesystem::path& scenePath)
{
    for (StagedNewPayload& payload : ledger.NewPayloads)
        payload.InBackupScene = HasStagedCopy(payload, scenePath);
    ledger.BackupSceneTime = WriteTimeOf(SceneBackupPathFor(scenePath));
}

bool BackupSceneMissesPayload(const ZonePayloadStagingLedger& ledger, const std::filesystem::path& scenePath)
{
    const auto isStaged = [&scenePath](const StagedNewPayload& payload) { return HasStagedCopy(payload, scenePath); };
    if (std::ranges::none_of(ledger.NewPayloads, isStaged))
        return false;
    return WriteTimeOf(SceneBackupPathFor(scenePath)) != ledger.BackupSceneTime
           || std::ranges::any_of(ledger.NewPayloads, [&isStaged](const StagedNewPayload& payload)
                                  { return !payload.InBackupScene && isStaged(payload); });
}

void RemoveUnusedStagedPayloads(ZonePayloadStagingLedger& ledger, const std::filesystem::path& scenePath)
{
    std::vector<StagedNewPayload> used;
    std::ranges::copy_if(ledger.NewPayloads, std::back_inserter(used), &StagedNewPayload::Used);
    for (const StagedNewPayload& payload : ledger.NewPayloads)
    {
        if (std::ranges::find(used, payload.FileGuid, &StagedNewPayload::FileGuid) != used.end())
            continue;
        RemoveSupersededStagedPayload(scenePath, payload.FileGuid, payload.File);
        ledger.StagedZones.Erase(payload.FileGuid);
    }
    ledger.NewPayloads = std::move(used);
    // The name of a staged copy is the GUID of its file, the extension of that file and one more extension.
    for (const std::filesystem::path& copy : ledger.ReplacedCopies)
    {
        const auto hasThisCopy = [&copy](const auto& planet)
        { return planet.second.File.filename() == copy.filename(); };
        if (std::ranges::none_of(ledger.StagedHeightLayers, hasThisCopy))
            RemoveSupersededStagedPayload(scenePath, GUID(PathToUtf8(copy.stem().stem())), copy.stem());
    }
    ledger.ReplacedCopies.clear();
}

uint32_t FlushDirtyZonePayloads(ECS::World& world, const ScenePayloadRoot& root, AssetRegistry& registry,
                                TerrainECS::TerrainService& service, ZonePayloadFlushMode mode,
                                ZonePayloadStagingLedger* stagingLedger, ScenePayloadPlacements* placements)
{
    const bool staging = mode != ZonePayloadFlushMode::SaveMintAndSwap;
    if (staging && !stagingLedger)
    {
        Logger::Log::Warning("Terrain zone payload: backup staging requires a ledger — skipped");
        return 0;
    }
    const std::filesystem::path& scenePath = root.SavedScenePath();

    const std::vector<Zone> zones = CollectZones(world);

    uint32_t written = 0;
    std::vector<StagedZonePayload> staged;
    std::vector<const TerrainECS::TerrainZonePayload*> stagedPayloads;
    // The payloads that this save wrote, by their reference before it: a second zone of the open scene that names one
    // takes its result.
    FlatMap<GUID, PlacedScenePayload> savedPayloads;
    for (const auto& [entity, guid, kind, inSubscene] : zones)
    {
        if (guid.IsNull())
            continue;
        if (const PlacedScenePayload* saved = inSubscene ? nullptr : savedPayloads.Find(guid))
        {
            if (saved->After != guid)
            {
                SetPayloadReference(world, entity, kind, saved->After);
                if (placements)
                    placements->Placed.push_back({.Entity = entity,
                                                  .Kind = kind,
                                                  .Before = guid,
                                                  .After = saved->After,
                                                  .BeforeUnsaved = saved->BeforeUnsaved});
            }
            continue;
        }
        const TerrainECS::TerrainZonePayload* payload = service.GetZonePayload(guid);
        const bool unsaved = payload && payload->NeedsSave;

        // The file that the reference names. A Save writes it in place, so the GUID stays the same; a file that
        // ScenePayloadRoot::Moves goes to the new file that ScenePayloadRoot::FileFor gives.
        const std::filesystem::path currentFile = ZoneFileOf(registry, guid);
        const bool moves = !staging && !inSubscene && root.Moves(currentFile);
        if (!unsaved && !moves)
            continue;
        if (inSubscene && currentFile.empty())
        {
            if (staging)
                stagingLedger->WithoutBackup.push_back({entity, SculptBackupGap::FileOfSubscene});
            else if (placements)
                placements->Unsaved.push_back({entity, guid, currentFile,
                                               "it came with a subscene and has no data file. Open the scene of the "
                                               "subscene and make them there"});
            continue;
        }
        if (!staging && !moves && root.Leaves(currentFile))
        {
            if (placements)
                placements->Unsaved.push_back({entity, guid, currentFile, ChangedPayloadReason(currentFile)});
            continue;
        }

        if (staging)
        {
            StagedZonePayload file{guid, currentFile, StrokesBeganFrom(service, guid)};
            if (currentFile.empty() || (!inSubscene && root.Moves(currentFile)))
            {
                const StagedNewPayload& made =
                    StageForNewFile(*stagingLedger, root, registry, entity, kind, guid, kZoneExtension);
                file = {.Guid = made.FileGuid, .LivePath = made.File, .IsNew = true};
            }
            // Idempotent per stroke: skip zones whose payload hasn't changed since the last staging tick.
            if (std::ranges::find(staged, file.Guid, &StagedZonePayload::Guid) != staged.end()
                || !NeedsStagedCopy(*stagingLedger, stagingLedger->StagedZones.Find(file.Guid), payload->DataVersion,
                                    file.LivePath))
                continue;
            if (mode == ZonePayloadFlushMode::FindUnstaged)
            {
                stagingLedger->UnstagedFile = file.LivePath;
                return 0;
            }
            // NeedsSave stays set: the live .tzone is still unwritten and the
            // next explicit Save must persist it.
            staged.push_back(std::move(file));
            stagedPayloads.push_back(payload);
            continue;
        }

        const std::filesystem::path liveTarget =
            inSubscene ? currentFile : root.FileFor(currentFile, guid.ToString() + kZoneExtension);
        std::error_code ec;
        const bool created = !FileSystem::IsNameTaken(liveTarget);
        std::filesystem::create_directories(FileSystem::ExtendedLengthPath(liveTarget.parent_path()), ec);
        // A moved payload with no unsaved change takes the bytes of its file: they are the saved payload.
        std::string stop;
        if (!unsaved && !CopyScenePayloadFile(currentFile, liveTarget))
            stop = UncopiedPayloadReason(currentFile, liveTarget);
        else if (const std::string reason = unsaved ? WritePayloadFile(liveTarget, *payload) : std::string();
                 !reason.empty())
            stop = UnwrittenPayloadReason(liveTarget, reason);
        if (!stop.empty())
        {
            if (!placements)
                continue;
            placements->StopReason = std::move(stop);
            return written;
        }
        const std::optional<FileSystem::FileFacts> writtenFile = FileSystem::ReadFileFacts(liveTarget);

        if (created && placements)
            placements->CreatedFiles.push_back(liveTarget);
        RemoveSupersededStagedPayload(scenePath, guid, liveTarget);
        if (stagingLedger)
            stagingLedger->StagedZones.Erase(guid);

        GUID savedGuid = guid;
        if (mode == ZonePayloadFlushMode::SaveMintAndSwap)
        {
            // RegisterAssetByPath normalizes + registers + resolves in one step: a
            // raw GetAssetGUID on the absolute live path returns null on web, which
            // would leave the component on the minted GUID no reload can resolve.
            const auto registered = registry.RegisterAssetByPath(liveTarget);
            if (!registered.IsOk() && placements)
            {
                placements->StopReason = UnregisteredPayloadReason(liveTarget);
                return written;
            }
            const GUID fileGuid = registered.IsOk() ? registered.Value() : GUID::Null();
            if (!fileGuid.IsNull() && fileGuid != guid)
            {
                if (placements)
                    placements->Placed.push_back({.Entity = entity,
                                                  .Kind = kind,
                                                  .Before = guid,
                                                  .After = fileGuid,
                                                  .BeforeUnsaved = unsaved});
                // Swap the component reference + re-key the store to the file-backed
                // (derived) GUID so a reload resolves it from the path.
                SetPayloadReference(world, entity, kind, fileGuid);
                // A payload with no unsaved change is not moved: the new file is a copy of the old file, which can be
                // newer than the payload, so the next read takes the payload from the new file.
                if (unsaved)
                {
                    TerrainECS::TerrainZonePayload moved = *payload;
                    service.SetZonePayload(fileGuid, std::move(moved));
                }
                if (!IsPayloadOfSubscene(zones, guid))
                    service.EvictZonePayload(guid);
                savedGuid = fileGuid;
            }
        }
        if (placements && savedGuid == guid)
            placements->Placed.push_back(
                {.Entity = entity, .Kind = kind, .Before = guid, .After = guid, .BeforeUnsaved = unsaved});

        service.MarkZonePayloadSaved(savedGuid);
        if (writtenFile)
            service.NoteZonePayloadFile(savedGuid, *writtenFile);
        savedPayloads.InsertOrAssign(guid, {.Before = guid, .After = savedGuid, .BeforeUnsaved = unsaved});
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

void FindZonePayloadsSavedInPlace(ECS::World& world, const ScenePayloadRoot& root, const AssetRegistry& registry,
                                  const TerrainECS::TerrainService& service, std::vector<GUID>& payloads)
{
    for (const Zone& zone : CollectZones(world))
        if (!FileSavedInPlace(zone, root, registry, service).empty())
            payloads.push_back(zone.Payload);
}

void FindChangedZoneFiles(ECS::World& world, const ScenePayloadRoot& root, const AssetRegistry& registry,
                          const TerrainECS::TerrainService& service, std::vector<ChangedTerrainFile>& files)
{
    for (const Zone& zone : CollectZones(world))
    {
        const auto& [entity, guid, kind, inSubscene] = zone;
        const std::filesystem::path file = FileSavedInPlace(zone, root, registry, service);
        if (file.empty())
            continue;
        std::optional<FileSystem::FileFacts> facts = FileSystem::ReadFileFacts(file);
        const FileSystem::FileFacts* noted = service.FindZonePayloadFile(guid);
        if (!facts || (noted && *noted == *facts))
            continue;
        AddChangedTerrainFile(files, {.Path = file,
                                      .Owner = EntityDisplayName(world, entity),
                                      .StaysAtSaveAs = !inSubscene && root.IsInZonesFolder(file),
                                      .Facts = std::move(*facts)});
    }
}

bool AnyZoneNeedsSave(ECS::World& world, const TerrainECS::TerrainService& service)
{
    if (!service.AnyZonePayloadNeedsSave())
        return false;
    bool needsSave = false;
    TerrainECS::ForEachZoneKind([&]<typename TZone>()
    {
        world.Query<ECS::Read<TZone>>().IncludeDisabled().Each(
            [&](const TZone& zone)
            {
                const TerrainECS::TerrainZonePayload* payload = service.GetZonePayload(zone.PayloadRef.ToGuid());
                needsSave |= payload && payload->NeedsSave;
            });
    });
    return needsSave;
}

void ReturnPlacedZonePayloads(ECS::World& world, TerrainECS::TerrainService& service,
                              std::span<const PlacedScenePayload> placed)
{
    for (const PlacedScenePayload& zone : placed)
    {
        if (zone.Kind == ECS::GetComponentTypeId<Components::Terrain>())
            continue;
        SetPayloadReference(world, zone.Entity, zone.Kind, zone.Before);
        const TerrainECS::TerrainZonePayload* payload = service.GetZonePayload(zone.After);
        if (!payload)
            continue;
        TerrainECS::TerrainZonePayload returned = *payload;
        service.SetZonePayload(zone.Before, std::move(returned));
        if (!zone.BeforeUnsaved)
            service.MarkZonePayloadSaved(zone.Before);
        if (zone.After != zone.Before)
            service.EvictZonePayload(zone.After);
    }
}

void ResolveReplacedZonePayloads(ECS::World& world, TerrainECS::TerrainService& service,
                                 const ScenePayloadMoves& moves)
{
    const std::vector<Zone> zones = CollectZones(world);
    for (const auto& [entity, guid, kind, inSubscene] : zones)
    {
        const GUID current = inSubscene ? guid : moves.Resolve(guid);
        if (current == guid)
            continue;
        SetPayloadReference(world, entity, kind, current);
        // The payload that an undo or a redo put back under the replaced reference holds the zone's texels.
        const TerrainECS::TerrainZonePayload* restored = service.GetZonePayload(guid);
        if (!restored || IsPayloadOfSubscene(zones, guid))
            continue;
        const bool unsaved = restored->NeedsSave;
        TerrainECS::TerrainZonePayload texels = *restored;
        service.SetZonePayload(current, std::move(texels));
        if (!unsaved)
            service.MarkZonePayloadSaved(current);
        service.EvictZonePayload(guid);
    }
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
