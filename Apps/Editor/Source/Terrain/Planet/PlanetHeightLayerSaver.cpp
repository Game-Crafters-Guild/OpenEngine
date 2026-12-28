#include "Terrain/Planet/PlanetHeightLayerSaver.h"

#include "Editor/Entities/EntityDisplayName.h"
#include "EditorChangeNotifications.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneIO.h"
#include "Scene/ScenePayloadRoot.h"
#include "Terrain/ChangedTerrainFile.h"
#include "Terrain/GroundFile.h"
#include "Terrain/Planet/PlanetLayerReferences.h"

#include "Assets/AssetRegistry.h"
#include "Components/SceneEntityTag.h"
#include "Components/Terrain/Terrain.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "PageStreaming/Height/HeightLayerStore.h"
#include "PageStreaming/Height/HeightPageLayer.h"
#include "TerrainECS/TerrainService.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <format>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{

namespace
{

constexpr const char* kHeightLayerExtension = ".gepage";

// A terrain whose height layer reference a save replaced, and the reference that the open scene holds now.
struct ReplacedHeightLayer
{
    ECS::EntityHandle Entity;
    GUID Replaced;
    GUID Current;
};

// Does nothing when the planet is deleted or names another layer than `from`.
void SetHeightLayerReference(ECS::World& world, ECS::EntityHandle entity, const GUID& from, const GUID& asset,
                             EditorChangeNotifications* notifications)
{
    const auto* terrain = world.GetComponent<Components::Terrain>(entity);
    if (!terrain || from == asset || terrain->HeightLayerGuid.ToGuid() != from)
        return;
    Components::Terrain updated = *terrain;
    if (asset.IsNull())
        updated.HeightLayerGuid.Clear();
    else
        updated.HeightLayerGuid.Set(asset);
    world.AddComponentImmediate(entity, updated);
    // A save sets the reference and writes the scene, so the rows rebuild and the scene stays clean.
    if (notifications)
        notifications->NotifyComponentChange<Components::Terrain>(
            &world, entity, EditorChangeNotifications::ChangeKind::InspectorRebuild);
}

// A planet, its height layer reference and the file that the reference names (empty when it names none). A copy of a
// planet names the file of the original.
struct PlanetLayer
{
    ECS::EntityHandle Entity;
    GUID Asset;
    std::filesystem::path File;
    bool InSubscene = false; // a save does not write a new reference of this planet (Scene::IsEntityOfSubscene)
    bool Former = false;     // no planet has the reference now, but an undo can bring it back
    uint64 SculptVersion = 0; // of the sculpt in memory; the highest one is the sculpt that changed last
    bool OfPrefabOrPackage = false; // others show the file too, and the sculpt changed since the last save
};

bool NeedsSave(const PlanetLayer& planet, const TerrainECS::TerrainService& service)
{
    return service.PlanetHeightLayerNeedsSave(planet.Entity, planet.Asset);
}

// Gathered before a save, which changes the component of a planet. The sculpt that changed last comes first: when the
// copies of a subscene have unsaved strokes, a save and a backup keep those of the first one.
std::vector<PlanetLayer> CollectPlanetLayers(ECS::World& world, const ScenePayloadRoot& root,
                                             const AssetRegistry& registry, const TerrainECS::TerrainService& service)
{
    std::vector<PlanetLayer> planets;
    world.Query<ECS::Read<Components::Terrain>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle entity, const Components::Terrain& terrain)
        {
            const GUID layer = terrain.HeightLayerGuid.ToGuid();
            planets.push_back({entity, layer, PlanetLayerFileOf(layer, registry)});
        });
    for (PlanetLayer& planet : planets)
    {
        planet.InSubscene = Scene::IsEntityOfSubscene(world, planet.Entity);
        planet.OfPrefabOrPackage = !planet.File.empty() && NeedsSave(planet, service) &&
                                   (root.BelongsToPackage(planet.File) || IsGroundOfPrefab(planet.Asset, planet.File));
        if (const TerrainECS::TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(planet.Entity))
            planet.SculptVersion = overlay->SculptVersion;
    }
    std::ranges::stable_sort(planets, std::greater{}, &PlanetLayer::SculptVersion);
    return planets;
}

bool IsEmptySculpt(const TerrainECS::TerrainService::PlanetPageOverlay& overlay)
{
    return !overlay.Layer || overlay.Layer->Bytes() == 0u;
}

void AddFormerLayers(std::vector<PlanetLayer>& planets, std::span<const PlanetLayerReferences::FormerLayer> layers,
                     const AssetRegistry& registry)
{
    for (const PlanetLayerReferences::FormerLayer& layer : layers)
        planets.push_back(
            {layer.Planet, layer.Layer, PlanetLayerFileOf(layer.Layer, registry), layer.InSubscene, /*Former*/ true});
}

// True when a Save writes the file of planets[index] with the strokes of another copy of its subscene: the first copy
// that needs a save (SaveSubscenePlanetLayers).
bool IsFileOfAnotherCopy(std::span<const PlanetLayer> planets, size_t index, const TerrainECS::TerrainService& service)
{
    const std::filesystem::path& file = planets[index].File;
    return std::ranges::any_of(planets.first(index), [&](const PlanetLayer& other)
                               { return other.InSubscene && other.File == file && NeedsSave(other, service); });
}

// True when a restore onto the file of planets[index] would change another planet: one of the scene, one of a prefab,
// or one that the scene on the disk has with this file. The copies of a subscene have one sculpt, so they do not count
// for each other.
bool IsFileOfAnotherPlanet(std::span<const PlanetLayer> planets, size_t index, const AssetRegistry& registry,
                           const PlanetLayerReferences& references)
{
    const PlanetLayer& planet = planets[index];
    return planet.OfPrefabOrPackage ||
           std::ranges::any_of(planets, [&](const PlanetLayer& other)
                               { return other.Entity != planet.Entity && other.File == planet.File &&
                                        !(planet.InSubscene && other.InSubscene); }) ||
           references.IsSavedFileOfAnother(planet.Entity, planet.InSubscene, planet.File, registry);
}

// The file that a restore writes the sculpt of planets[index] to: its own file, or a new one when a Save would give the
// planet a new file (LeavesSharedFile, ScenePayloadRoot::Moves). No save writes a new reference of a planet that came
// with a subscene.
StagedZonePayload FindBackupTarget(std::span<const PlanetLayer> planets, size_t index, const ScenePayloadRoot& root,
                                   AssetRegistry& registry, const PlanetLayerReferences& references,
                                   const TerrainECS::TerrainService& service, ZonePayloadStagingLedger& ledger)
{
    const PlanetLayer& planet = planets[index];
    if (planet.InSubscene || (!planet.File.empty() && !root.Moves(planet.File) &&
                              !IsFileOfAnotherPlanet(planets, index, registry, references)))
        return {planet.Asset, planet.File, service.FindPlanetSculpt(planet.Entity, planet.Asset)->LayerWriteTime};
    const StagedNewPayload& made =
        StageForNewFile(ledger, root, registry, planet.Entity, ECS::GetComponentTypeId<Components::Terrain>(),
                        planet.Asset, kHeightLayerExtension);
    return {.Guid = made.FileGuid, .LivePath = made.File, .IsNew = true};
}

// Why no backup can have the sculpt of planets[index], or none when one can. Only a planet that came with a
// subscene can have such a reason (FindBackupTarget).
std::optional<SculptBackupGap> FindBackupGap(const ECS::World& world, std::span<const PlanetLayer> planets,
                                             size_t index, const AssetRegistry& registry,
                                             const PlanetLayerReferences& references,
                                             const TerrainECS::TerrainService& service)
{
    if (!planets[index].InSubscene)
        return std::nullopt;
    if (planets[index].File.empty() || planets[index].OfPrefabOrPackage || IsFileOfAnotherCopy(planets, index, service))
        return SculptBackupGap::FileOfSubscene;
    if (!IsFileOfAnotherPlanet(planets, index, registry, references))
        return std::nullopt;
    return references.SavedLayersOutside(world) ? SculptBackupGap::FileOfAnotherPlanet
                                                : SculptBackupGap::SavedFilesNotKnown;
}

// The part of FlushPlanetHeightLayers for the unsaved sculpt of `planet` in a backup, which never makes a payload file
// and never changes the scene. A restore writes the sculpt to `layer`.
uint32_t StagePlanetHeightLayer(const PlanetLayer& planet, const StagedZonePayload& layer,
                                std::optional<SculptBackupGap> gap, const std::filesystem::path& scenePath,
                                const TerrainECS::TerrainService& service, ZonePayloadFlushMode mode,
                                ZonePayloadStagingLedger& ledger)
{
    const TerrainECS::TerrainService::PlanetPageOverlay* overlay =
        service.FindPlanetSculpt(planet.Entity, planet.Asset);
    const std::filesystem::path stagedTarget = StagedZonePayloadPathFor(scenePath, layer.Guid, layer.LivePath);
    StagedTerrainCopy* last = ledger.StagedHeightLayers.Find(planet.Entity);
    const bool replacesOther = last && last->File.filename() != stagedTarget.filename();
    if (!NeedsStagedCopy(ledger, replacesOther ? nullptr : last, overlay->SculptVersion, layer.LivePath))
        return 0;
    if (gap)
    {
        ledger.WithoutBackup.push_back({planet.Entity, *gap});
        return 0;
    }
    // The staged copy of an emptied sculpt stays: it can be the only file that holds its strokes, and an undo brings
    // them back.
    const bool empty = IsEmptySculpt(*overlay);
    ledger.MissesEmptiedSculpt |= empty;
    if (empty)
        return 0;
    if (mode == ZonePayloadFlushMode::FindUnstaged)
    {
        ledger.UnstagedFile = layer.LivePath;
        return 0;
    }
    if (!RecordStagedZonePayloads(scenePath, std::span(&layer, 1)))
    {
        ledger.UnstagedFile = layer.LivePath;
        return 0;
    }
    if (const std::string reason = PageStreaming::SaveHeightLayer(*overlay->Layer, stagedTarget); !reason.empty())
    {
        Logger::Log::Warning("The planet's height layer backup was not written: {}", reason);
        ledger.UnstagedFile = layer.LivePath;
        return 0;
    }
    // A restore writes each staged copy, and another planet can show the file of the last one.
    if (replacesOther)
        ledger.ReplacedCopies.push_back(last->File);
    ledger.StagedHeightLayers.InsertOrAssign(planet.Entity,
                                             DescribeStagedCopy(overlay->SculptVersion, stagedTarget, layer.LivePath));
    return 1;
}

// True when a Save gives planets[index], which did not come with a subscene, a new file: its file belongs to a
// subscene, or the sculpt changed and a prefab or another planet names the file. A former reference leaves only a
// file that this save writes.
bool LeavesSharedFile(std::span<const PlanetLayer> planets, size_t index, const TerrainECS::TerrainService& service,
                      const PlanetLayerReferences& references, const AssetRegistry& registry)
{
    const PlanetLayer& planet = planets[index];
    if (planet.File.empty())
        return false;
    if (std::ranges::any_of(planets, [&](const PlanetLayer& other)
                            { return other.InSubscene && other.File == planet.File &&
                                     (!planet.Former || NeedsSave(other, service)); }))
        return true;
    return !planet.Former && NeedsSave(planet, service) &&
           (planet.OfPrefabOrPackage || references.IsNamedByAnother(planet.Entity, planet.File, registry));
}

// True when a Save deletes the file of `planet` after its strokes emptied the sculpt. Other scenes can name a file
// outside the zones folder of the saved scene, so that file keeps its bytes.
bool DeletesFileOfEmptySculpt(const PlanetLayer& planet, const ScenePayloadRoot& root)
{
    return !planet.InSubscene && root.IsInZonesFolder(planet.File);
}

// The planets whose file a save to `root` writes in place, or deletes, for an unsaved sculpt.
std::vector<PlanetLayer> PlanetsSavedInPlace(ECS::World& world, const ScenePayloadRoot& root,
                                             const AssetRegistry& registry, const TerrainECS::TerrainService& service,
                                             PlanetLayerReferences& references)
{
    references.Observe(world);
    std::vector<PlanetLayer> planets = CollectPlanetLayers(world, root, registry, service);
    // The former ones decide only which planets take a new file, as in FlushPlanetHeightLayers.
    const size_t present = planets.size();
    AddFormerLayers(planets, references.FormerLayers(world), registry);
    std::vector<PlanetLayer> inPlace;
    for (size_t index = 0; index < present; ++index)
    {
        const PlanetLayer& planet = planets[index];
        const bool takesNewFile =
            !planet.InSubscene &&
            (root.Moves(planet.File) || LeavesSharedFile(planets, index, service, references, registry));
        const bool isRefused = planet.InSubscene && planet.OfPrefabOrPackage; // SaveSubscenePlanetLayers
        if (planet.File.empty() || takesNewFile || isRefused || !NeedsSave(planet, service))
            continue;
        if (!IsEmptySculpt(*service.FindPlanetSculpt(planet.Entity, planet.Asset)) ||
            DeletesFileOfEmptySculpt(planet, root))
            inPlace.push_back(planet);
    }
    return inPlace;
}

// The part of a Save for `planet`. When `leavesFile`, the planet takes a new file; for a former reference, the new file
// is a copy.
uint32_t SavePlanetHeightLayer(ECS::World& world, const PlanetLayer& planet, bool leavesFile,
                               const ScenePayloadRoot& root, AssetRegistry& registry,
                               TerrainECS::TerrainService& service, ZonePayloadStagingLedger* stagingLedger,
                               EditorChangeNotifications* notifications, ScenePayloadPlacements* placements)
{
    const std::filesystem::path& scenePath = root.SavedScenePath();
    const ECS::EntityHandle entity = planet.Entity;
    const GUID& guid = planet.Asset;
    const bool unsaved = !planet.Former && NeedsSave(planet, service);

    // The file that the reference names. A Save writes it in place, so the GUID stays the same; a file that
    // ScenePayloadRoot::Moves goes to the new file that ScenePayloadRoot::FileFor gives.
    const std::filesystem::path& currentFile = planet.File;
    const bool hasExisting = !currentFile.empty();
    const bool moves = leavesFile || (!planet.InSubscene && root.Moves(currentFile));
    if (!unsaved && !moves)
        return 0;
    if (hasExisting && !moves && root.Leaves(currentFile))
    {
        if (placements)
            placements->Unsaved.push_back({entity, guid, currentFile, ChangedPayloadReason(currentFile)});
        return 0;
    }
    const TerrainECS::TerrainService::PlanetPageOverlay* overlay = service.FindPlanetSculpt(entity, guid);
    const uint64 version = overlay ? overlay->SculptVersion : 0u;
    const uint64 savedVersion = overlay ? overlay->SavedSculptVersion : 0u;
    const std::optional<std::filesystem::file_time_type> writeTime = overlay ? overlay->LayerWriteTime : std::nullopt;
    const bool empty = unsaved && IsEmptySculpt(*overlay);

    std::error_code ec;
    if (empty)
    {
        // The saved scene has no layer, so this reference clears also when the file stays.
        const bool removes = hasExisting && !moves && DeletesFileOfEmptySculpt(planet, root);
        if (placements && removes)
            placements->EmptiedFiles.push_back(currentFile);
        if (placements && !guid.IsNull())
            placements->Placed.push_back({.Entity = entity,
                                          .Kind = ECS::GetComponentTypeId<Components::Terrain>(),
                                          .Before = guid,
                                          .After = GUID::Null(),
                                          .BeforeUnsaved = true,
                                          .BeforeSavedVersion = savedVersion,
                                          .BeforeWriteTime = writeTime});
        SetHeightLayerReference(world, entity, guid, GUID::Null(), notifications);
        service.MarkPlanetHeightLayerSaved(entity, GUID::Null(), version);
        return removes ? 1u : 0u;
    }

    const std::filesystem::path liveTarget =
        hasExisting && !moves ? currentFile
                              : root.FileFor(leavesFile ? std::filesystem::path{} : currentFile,
                                             GUID::Generate().ToString() + kHeightLayerExtension);
    const bool created = !FileSystem::IsNameTaken(liveTarget);
    const auto saveStart = std::chrono::steady_clock::now();
    if (unsaved)
    {
        // The store writer makes the folder of a new file.
        if (const std::string reason = PageStreaming::SaveHeightLayer(*overlay->Layer, liveTarget); !reason.empty())
        {
            Logger::Log::Warning("The planet's height layer was not saved: {}", reason);
            if (placements)
                placements->StopReason = UnwrittenPayloadReason(liveTarget, reason);
            return 0;
        }
    }
    else
    {
        // A moved layer with no unsaved change takes the bytes of its file: they are the saved layer.
        std::filesystem::create_directories(FileSystem::ExtendedLengthPath(liveTarget.parent_path()), ec);
        if (!CopyScenePayloadFile(currentFile, liveTarget))
        {
            if (placements)
                placements->StopReason = UncopiedPayloadReason(currentFile, liveTarget);
            return 0;
        }
    }
    const auto saveEnd = std::chrono::steady_clock::now();
    if (created && placements)
        placements->CreatedFiles.push_back(liveTarget);
    if (hasExisting && !moves)
    {
        RemoveSupersededStagedPayload(scenePath, guid, liveTarget);
        if (stagingLedger)
            stagingLedger->StagedHeightLayers.Erase(entity);
    }

    // The project resolves a file by its path-derived GUID: the reference takes that GUID.
    const auto registered = registry.RegisterAssetByPath(liveTarget);
    if (!registered.IsOk() && placements)
    {
        placements->StopReason = UnregisteredPayloadReason(liveTarget);
        return 0;
    }
    if (!registered.IsOk())
        Logger::Log::Warning("The planet's height layer {} was saved, but the project did not register it: the "
                             "Terrain's Height Layer keeps its earlier value and does not load this file",
                             PathToUtf8(liveTarget));
    const GUID fileGuid = registered.IsOk() ? registered.Value() : guid;
    if (placements)
        placements->Placed.push_back({.Entity = entity,
                                      .Kind = ECS::GetComponentTypeId<Components::Terrain>(),
                                      .Before = guid,
                                      .After = fileGuid,
                                      .BeforeUnsaved = unsaved,
                                      .BeforeSavedVersion = savedVersion,
                                      .BeforeWriteTime = writeTime});
    SetHeightLayerReference(world, entity, guid, fileGuid, notifications);
    // A layer that the planet has not loaded loads from the new file; marking it saved would stop that load.
    if (overlay)
        service.MarkPlanetHeightLayerSaved(entity, fileGuid, unsaved ? version : savedVersion);
    std::filesystem::path extendedLive;
    Logger::Log::Info("Planet height layer: wrote {} ({} KiB) in {:.1f} ms", PathToUtf8(liveTarget.filename()),
                      std::filesystem::file_size(FileSystem::SystemPathOf(liveTarget, extendedLive), ec) / 1024u,
                      std::chrono::duration<float, std::milli>(saveEnd - saveStart).count());
    return 1;
}

// Why a save does not write `file` for a planet of a subscene. Each instance of the prefab shows the file, and no save
// of the open scene can give the planet a file of its own.
std::string FileOfPrefabReason(const std::filesystem::path& file)
{
    return std::format("the sculpt file '{}' belongs to a prefab or a package, and the strokes would change every use "
                       "of it; open the scene of the subscene and make them there",
                       PathToUtf8(file));
}

// The id of `entity` in its scene; empty when it has none.
std::string_view IdOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity);
    return tag ? tag->View() : std::string_view{};
}

// Makes `planet` load its file again, which a save wrote with the sculpt of `saved`.
void LoadSharedLayerAgain(const ECS::World& world, const PlanetLayer& planet, ECS::EntityHandle saved,
                          TerrainECS::TerrainService& service)
{
    // Also a planet that names another file now: an undo can bring this file back.
    service.MarkPlanetHeightLayerReplaced(planet.Entity);
    if (!service.FindPlanetSculpt(planet.Entity, planet.Asset))
        return;
    if (!planet.Former && NeedsSave(planet, service))
        Logger::Log::Warning("The scene has the subscene of \"{}\" more than once, and the copies have one sculpt "
                             "file. The save wrote the strokes on '{}' and dropped the last strokes on '{}'. Open the "
                             "scene of the subscene and sculpt there.",
                             EntityDisplayName(world, saved), IdOf(world, saved), IdOf(world, planet.Entity));
    service.DropPlanetSculpt(planet.Entity);
}

} // namespace

std::filesystem::path PlanetLayerFileOf(const GUID& layer, const AssetRegistry& registry)
{
    AssetMetadata meta{};
    const bool isLayer = !layer.IsNull() && registry.TryGetAssetMetadata(layer, meta) && !meta.Path.empty()
                      && LowerCaseExtension(meta.Path) == kHeightLayerExtension;
    return isLayer ? std::filesystem::path(meta.Path) : std::filesystem::path{};
}

uint32_t FlushPlanetHeightLayers(ECS::World& world, const ScenePayloadRoot& root, AssetRegistry& registry,
                                 TerrainECS::TerrainService& service, PlanetLayerReferences& references,
                                 ZonePayloadFlushMode mode, ZonePayloadStagingLedger* stagingLedger,
                                 EditorChangeNotifications* notifications, ScenePayloadPlacements* placements)
{
    const bool staging = mode != ZonePayloadFlushMode::SaveMintAndSwap;
    if (staging && !stagingLedger)
        return 0;
    references.Observe(world);
    std::vector<PlanetLayer> planets = CollectPlanetLayers(world, root, registry, service);
    // A backup is for the planets of `world`, and a restore of it keeps the files of the scene on the disk. A save also
    // counts the planets that an undo can bring back.
    if (!staging)
        AddFormerLayers(planets, references.FormerLayers(world), registry);
    uint32_t files = 0;
    for (size_t index = 0; index < planets.size(); ++index)
    {
        const PlanetLayer& planet = planets[index];
        if (staging)
        {
            // An empty sculpt without a file is what the scene says.
            if (!NeedsSave(planet, service) ||
                (planet.File.empty() && IsEmptySculpt(*service.FindPlanetSculpt(planet.Entity, planet.Asset))))
                continue;
            const std::optional<SculptBackupGap> gap =
                FindBackupGap(world, planets, index, registry, references, service);
            const StagedZonePayload layer =
                FindBackupTarget(planets, index, root, registry, references, service, *stagingLedger);
            const uint32_t staged =
                StagePlanetHeightLayer(planet, layer, gap, root.SavedScenePath(), service, mode, *stagingLedger);
            // The staged copy of a shared file has the strokes of `planet` now.
            for (const PlanetLayer& other : planets)
                if (staged != 0 && !layer.IsNew && other.File == planet.File && other.Entity != planet.Entity)
                    stagingLedger->StagedHeightLayers.Erase(other.Entity);
            files += staged;
            continue;
        }
        const bool leavesFile = !planet.InSubscene && LeavesSharedFile(planets, index, service, references, registry);
        if (planet.InSubscene || (planet.Former && !leavesFile))
            continue;
        files += SavePlanetHeightLayer(world, planet, leavesFile, root, registry, service, stagingLedger,
                                       notifications, placements);
        if (placements && !placements->StopReason.empty())
            break;
    }
    return files;
}

void FindHeightLayersSavedInPlace(ECS::World& world, const ScenePayloadRoot& root, const AssetRegistry& registry,
                                  const TerrainECS::TerrainService& service, PlanetLayerReferences& references,
                                  std::vector<GUID>& layers)
{
    for (const PlanetLayer& planet : PlanetsSavedInPlace(world, root, registry, service, references))
        layers.push_back(planet.Asset);
}

void FindChangedHeightLayerFiles(ECS::World& world, const ScenePayloadRoot& root, const AssetRegistry& registry,
                                 const TerrainECS::TerrainService& service, PlanetLayerReferences& references,
                                 std::vector<ChangedTerrainFile>& files)
{
    for (const PlanetLayer& planet : PlanetsSavedInPlace(world, root, registry, service, references))
    {
        const TerrainECS::TerrainService::PlanetPageOverlay& sculpt =
            *service.FindPlanetSculpt(planet.Entity, planet.Asset);
        std::optional<FileSystem::FileFacts> facts = FileSystem::ReadFileFacts(planet.File);
        if (!facts || (sculpt.LayerWriteTime && sculpt.LayerWriteTime->time_since_epoch().count() == facts->WriteTime))
            continue;
        AddChangedTerrainFile(files, {.Path = planet.File,
                                      .Owner = EntityDisplayName(world, planet.Entity),
                                      .StaysAtSaveAs = !planet.InSubscene && root.IsInZonesFolder(planet.File),
                                      .Facts = std::move(*facts)});
    }
}

std::vector<UnsavedTerrainStrokes> SaveSubscenePlanetLayers(ECS::World& world, const ScenePayloadRoot& root,
                                                            AssetRegistry& registry,
                                                            TerrainECS::TerrainService& service,
                                                            const PlanetLayerReferences& references,
                                                            ZonePayloadStagingLedger* stagingLedger,
                                                            EditorChangeNotifications* notifications)
{
    std::vector<PlanetLayer> planets = CollectPlanetLayers(world, root, registry, service);
    AddFormerLayers(planets, references.FormerLayers(world), registry);
    std::vector<UnsavedTerrainStrokes> unsaved;
    for (const PlanetLayer& planet : planets)
    {
        // Planets without a file share none.
        const auto sharesFileOf = [&planet](const auto& other)
        { return !planet.File.empty() && other.File == planet.File && other.Entity != planet.Entity; };
        // The older strokes of another copy must not take the place of those that were not written.
        if (!planet.InSubscene || planet.Former || !NeedsSave(planet, service)
            || std::ranges::any_of(unsaved, sharesFileOf))
            continue;
        if (planet.OfPrefabOrPackage)
        {
            unsaved.push_back({planet.Entity, planet.Asset, planet.File, FileOfPrefabReason(planet.File)});
            continue;
        }
        ScenePayloadPlacements placements;
        uint32_t files = 0;
        try
        {
            files = SavePlanetHeightLayer(world, planet, /*leavesFile*/ false, root, registry, service, stagingLedger,
                                          notifications, &placements);
        }
        catch (const std::exception& error)
        {
            placements.StopReason = std::format("the write failed: {}", error.what());
        }
        if (!placements.StopReason.empty())
            placements.Unsaved.push_back({planet.Entity, planet.Asset, planet.File, std::move(placements.StopReason)});
        std::ranges::copy(placements.Unsaved, std::back_inserter(unsaved));
        if (!placements.Unsaved.empty())
            continue;
        // An emptied sculpt writes no file, so the other copies keep their strokes.
        for (const PlanetLayer& other : planets)
            if (files != 0 && other.InSubscene && sharesFileOf(other))
                LoadSharedLayerAgain(world, other, planet.Entity, service);
    }
    return unsaved;
}

void ResolveReplacedHeightLayers(ECS::World& world, TerrainECS::TerrainService& service,
                                 const PlanetLayerReferences& references, uint64 state)
{
    std::vector<ReplacedHeightLayer> replaced;
    world.Query<ECS::Read<Components::Terrain>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle entity, const Components::Terrain& terrain)
        {
            const GUID layer = terrain.HeightLayerGuid.ToGuid();
            if (const GUID current = references.Resolve(entity, layer, state); current != layer)
                replaced.push_back({entity, layer, current});
        });
    for (const ReplacedHeightLayer& layer : replaced)
    {
        SetHeightLayerReference(world, layer.Entity, layer.Replaced, layer.Current, nullptr);
        // A sculpt that the planet holds for the replaced reference stays: the layer loader must not read the file
        // over it. It did not come from the file that the planet names now, so it keeps its write time.
        const TerrainECS::TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(layer.Entity);
        if (overlay && overlay->LayerAsset == layer.Replaced)
            service.ReturnPlanetHeightLayer(layer.Entity, layer.Current, overlay->SavedSculptVersion,
                                            overlay->LayerWriteTime);
    }
}

void ReturnPlacedHeightLayer(ECS::World& world, TerrainECS::TerrainService& service,
                             std::span<const PlacedScenePayload> placed, EditorChangeNotifications* notifications)
{
    for (const PlacedScenePayload& layer : placed)
    {
        if (layer.Kind != ECS::GetComponentTypeId<Components::Terrain>())
            continue;
        SetHeightLayerReference(world, layer.Entity, layer.After, layer.Before, notifications);
        const TerrainECS::TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(layer.Entity);
        // A file that the save wrote in place keeps the time of that write.
        if (overlay && overlay->LayerAsset == layer.After)
            service.ReturnPlanetHeightLayer(layer.Entity, layer.Before, layer.BeforeSavedVersion,
                                            layer.After == layer.Before ? overlay->LayerWriteTime
                                                                        : layer.BeforeWriteTime);
    }
}

} // namespace GameEngine::Editor
