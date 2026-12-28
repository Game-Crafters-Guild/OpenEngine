#pragma once

#include "AssetCore/GUID.h"
#include "ECS/ECS.h" // EntityHandle and ComponentTypeId by value
#include "Types/FlatMap.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::ECS { class World; }
namespace GameEngine { class AssetRegistry; }
namespace GameEngine::TerrainECS { class TerrainService; }

namespace GameEngine::Editor
{

class ScenePayloadMoves;
class ScenePayloadRoot;
struct ChangedTerrainFile;
enum class SculptBackupGap : std::uint8_t;

// Points the payload reference of `entity`'s component `typeId`, a zone or Components::Terrain, at `guid`.
void SetPayloadReference(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId, const GUID& guid);

// How a flush treats a zone whose PayloadRef is not yet backed by a .tzone file.
enum class ZonePayloadFlushMode
{
    // Explicit Save / SaveAs: mint a .tzone for a not-yet-file-backed zone,
    // register it, and swap the component's PayloadRef to the file-derived GUID
    // so a reload resolves it (the project source uses derived identity, so the
    // brush's random author-time GUID would not). The definitive persist — the
    // ONLY path that writes live .tzone bytes. Also deletes the zone's staged
    // autosave sibling: after a Save it would be stale (older than the live
    // file), and a later crash must not offer it as "newer" work.
    SaveMintAndSwap,

    // Autosave backup: stage the bytes of each unsaved zone in the scene's backup folder (StagedZonePayloadPathFor).
    // It writes no live file and changes no component: a zone that a Save would give a new file is staged for such a
    // file (ZonePayloadStagingLedger::NewPayloads). NeedsSave stays set.
    StageBackup,

    // Autosave that is off: write nothing, and set ZonePayloadStagingLedger::UnstagedFile to a file that
    // StageBackup would stage now.
    FindUnstaged,
};

// A planet or a zone whose last strokes have no staged copy.
struct TerrainWithoutBackup
{
    ECS::EntityHandle Entity;
    SculptBackupGap Gap;

    bool operator==(const TerrainWithoutBackup&) const = default;
};

// An unsaved payload that a Save would give a new file: it has none, or the scene must not write the one that it names.
// A backup stages it for the new file `File`, which a Restore makes.
struct StagedNewPayload
{
    ECS::EntityHandle Entity{};
    ECS::ComponentTypeId Kind = 0; // the zone's component type, or Components::Terrain for the height layer
    GUID Reference;                // what the entity names; the backup scene names FileGuid
    GUID FileGuid;
    std::filesystem::path File;
    bool Used = false;          // the last flush staged it or found it staged
    bool InBackupScene = false; // the last backup scene of this document names FileGuid
};

// What MarkStagedCopies found of a copy. Another editor with the same scene deletes the copies when it saves or closes,
// and an autosave of it writes its own copy over the one with the same name.
enum class StagedCopyState : uint8_t
{
    Present,
    Gone,
    Replaced,
};

// A terrain file that this document wrote into the backup folder of its scene.
struct StagedTerrainCopy
{
    uint64_t Version = 0; // the payload DataVersion of a zone, or the sculpt version of a planet
    std::filesystem::path File;
    std::optional<std::filesystem::file_time_type> WriteTime;
    std::optional<std::filesystem::file_time_type> LiveWriteTime; // of the terrain file, when the copy was made
    StagedCopyState State = StagedCopyState::Present;
    // Of the terrain file, at the last log line of NeedsStagedCopy.
    std::optional<std::filesystem::file_time_type> ReportedLiveWriteTime;
};

// Autosave staging bookkeeping: the last copy of each zone and planet. Staging is idempotent per stroke — an idle
// timer tick re-stages nothing. Owned by the scene document (reset on document load) because the staged files live
// beside that document's zones.
struct ZonePayloadStagingLedger
{
    FlatMap<GUID, StagedTerrainCopy> StagedZones;                     // by the GUID of the file
    FlatMap<ECS::EntityHandle, StagedTerrainCopy> StagedHeightLayers; // by planet (FlushPlanetHeightLayers)
    std::vector<StagedNewPayload> NewPayloads;
    // The copies of planets that have a later copy for another file. The backup scene on the disk can still name the
    // files of these copies (RemoveUnusedStagedPayloads).
    std::vector<std::filesystem::path> ReplacedCopies;
    // The write time of the last backup scene of this document. Another editor with the same scene can write its own.
    std::optional<std::filesystem::file_time_type> BackupSceneTime;

    // What the last flush reported:
    // A terrain file whose last strokes the backup folder does not have, because its staged copy was not written.
    // Empty when each copy was written.
    std::filesystem::path UnstagedFile;
    // The sculpt of a planet is empty now, which only a save writes, so a recovery brings an earlier sculpt back.
    bool MissesEmptiedSculpt = false;
    // The backup folder does not have this document's strokes on a terrain file, because another editor has later
    // changes to that file (NeedsStagedCopy).
    bool MissesStrokesForAnotherEditor = false;
    std::vector<TerrainWithoutBackup> WithoutBackup;

    // Clears what the last flush reported. The owner calls it before the flushes of each backup.
    void BeginFlush();
};

// The new file that a backup stages the unsaved payload `reference` of `entity` for: the same one until a save. The
// zones that name one payload share it; each planet has its own.
const StagedNewPayload& StageForNewFile(ZonePayloadStagingLedger& ledger, const ScenePayloadRoot& root,
                                        AssetRegistry& registry, ECS::EntityHandle entity, ECS::ComponentTypeId kind,
                                        const GUID& reference, const char* extension);

// While it lives, each entity of ZonePayloadStagingLedger::NewPayloads that the last flush used names its new file,
// when the file has a staged copy, so the backup scene names it. The destructor gives the references back.
// Main thread only.
class BackupPayloadReferences
{
public:
    BackupPayloadReferences(ECS::World& world, const ZonePayloadStagingLedger& ledger,
                            const std::filesystem::path& scenePath);
    ~BackupPayloadReferences();
    BackupPayloadReferences(const BackupPayloadReferences&) = delete;
    BackupPayloadReferences& operator=(const BackupPayloadReferences&) = delete;

private:
    ECS::World& m_World;
    std::vector<StagedNewPayload> m_Named;
};

// Records that the backup scene, which this document has just written, names each staged copy of `ledger.NewPayloads`.
void RecordBackupSceneOfPayloads(ZonePayloadStagingLedger& ledger, const std::filesystem::path& scenePath);

// True when the backup scene on the disk does not name a staged copy of `ledger.NewPayloads`, because its last write
// failed or another editor wrote its own scene there. No restore brings that copy back.
bool BackupSceneMissesPayload(const ZonePayloadStagingLedger& ledger, const std::filesystem::path& scenePath);

// Deletes the staged copies of `ledger.NewPayloads` that the last flush did not use and those of
// `ledger.ReplacedCopies` that no planet has now, and forgets them. Call it after the backup scene is written: until
// then, the one on the disk can name them.
void RemoveUnusedStagedPayloads(ZonePayloadStagingLedger& ledger, const std::filesystem::path& scenePath);

// Describes `file`, which now holds `version` of the terrain file `liveFile`.
StagedTerrainCopy DescribeStagedCopy(uint64_t version, const std::filesystem::path& file,
                                     const std::filesystem::path& liveFile);

// Sets the state of each copy of the ledger to what a recovery of the scene finds.
void MarkStagedCopies(const std::filesystem::path& scenePath, ZonePayloadStagingLedger& ledger);

// True when an autosave writes `version` of the terrain file `liveFile`; `copy` is the last copy, or null. A copy that
// is gone is written again. When another editor saved `liveFile` since then, or wrote its own copy, its changes stay,
// the ledger misses these strokes, and the log says so once for each write of `liveFile`.
bool NeedsStagedCopy(ZonePayloadStagingLedger& ledger, StagedTerrainCopy* copy, uint64_t version,
                     const std::filesystem::path& liveFile);

// A payload that a save wrote and its reference: a file that the save wrote in place, a file in the saved scene's zones
// folder (a new file, or a payload that a Save As moved), or none for an emptied sculpt. A save whose scene file was not
// written gives each one back (ReturnPlacedZonePayloads, ReturnPlacedHeightLayer).
struct PlacedScenePayload
{
    ECS::EntityHandle Entity{};
    ECS::ComponentTypeId Kind = 0;   // the zone's component type, or Components::Terrain for the height layer
    GUID Before;                     // the reference before the save
    GUID After;                      // the reference after the save: Before for a file written in place, null for an
                                     // emptied sculpt
    bool BeforeUnsaved = false;      // the payload held unsaved changes before the save
    uint64_t BeforeSavedVersion = 0; // the height layer: the sculpt version that its file held before the save
    std::optional<std::filesystem::file_time_type> BeforeWriteTime; // the height layer: its LayerWriteTime before
};

// Strokes on a planet or a terrain modifier that a save did not write: they are still unsaved.
struct UnsavedTerrainStrokes
{
    ECS::EntityHandle Entity{};
    GUID Asset;                 // what the entity names
    std::filesystem::path File; // the file of Asset; empty when it has none
    std::string Reason;
};

// What one save did to the payloads, so that a save whose scene file is not written can give it back.
struct ScenePayloadPlacements
{
    std::vector<PlacedScenePayload> Placed;          // the payloads that the save wrote or cleared
    std::vector<std::filesystem::path> CreatedFiles; // the payload files that the save made, and no other file
    // The layer files of emptied sculpts. The scene on disk names them until the save writes it
    // (RemoveEmptiedPayloadFiles).
    std::vector<std::filesystem::path> EmptiedFiles;
    // Why a payload that the save must write has no file that the saved scene can name, with the fix; empty when every
    // payload has one. The save stops before its scene file.
    std::string StopReason;
    // Strokes that the save goes on without: the saved scene names what it named before.
    std::vector<UnsavedTerrainStrokes> Unsaved;
};

// Writes the unsaved zone payloads, and on a Save As the saved ones that move, as atomic .tzone files in `root`'s zones
// folder; a payload that two zones name is written once. A zone that came with a subscene keeps its reference, and its
// file is written in place; without a file its strokes stay unsaved, and so do those for a file that
// ScenePayloadRoot::Leaves. A backup (`mode`) stages the payloads through `stagingLedger`. What the save does goes to
// `placements` (when set). Returns the payloads written.
uint32_t FlushDirtyZonePayloads(ECS::World& world, const ScenePayloadRoot& root,
                                AssetRegistry& registry, TerrainECS::TerrainService& service,
                                ZonePayloadFlushMode mode,
                                ZonePayloadStagingLedger* stagingLedger = nullptr,
                                ScenePayloadPlacements* placements = nullptr);

// Adds each payload with unsaved changes whose .tzone file a save to `root` writes in place.
void FindZonePayloadsSavedInPlace(ECS::World& world, const ScenePayloadRoot& root, const AssetRegistry& registry,
                                  const TerrainECS::TerrainService& service, std::vector<GUID>& payloads);

// Adds each .tzone file that a save to `root` writes in place with unsaved changes, although it is not the file that
// the editor last read or wrote (TerrainService::FindZonePayloadFile). A file that is gone does not count.
void FindChangedZoneFiles(ECS::World& world, const ScenePayloadRoot& root, const AssetRegistry& registry,
                          const TerrainECS::TerrainService& service, std::vector<ChangedTerrainFile>& files);

// True when a zone of `world`, a disabled one too, names a payload with unsaved changes. The undo of a stroke that gave
// a zone a payload of its own leaves that payload without a zone, and no save writes it.
bool AnyZoneNeedsSave(ECS::World& world, const TerrainECS::TerrainService& service);

// Gives each zone of `placed` the payload reference it had before the save, with its unsaved changes. For a save
// whose scene file was not written.
void ReturnPlacedZonePayloads(ECS::World& world, TerrainECS::TerrainService& service,
                              std::span<const PlacedScenePayload> placed);

// Points each zone of the open scene that names a reference that a save replaced (`moves`) at the reference that the
// scene holds now, and moves the payload that an undo or a redo put back under the replaced reference to it. A zone that
// came with a subscene keeps its reference and its payload.
void ResolveReplacedZonePayloads(ECS::World& world, TerrainECS::TerrainService& service,
                                 const ScenePayloadMoves& moves);

// Deletes the files of `placements` that the written scene names no longer. Call it after the scene file is written.
void RemoveEmptiedPayloadFiles(const ScenePayloadPlacements& placements);

// The StopReason texts for the payload file `file`: it was not written for `reason`, which also says what the file holds
// now (FileSystem::ReplaceFileContents), or the project does not register it.
std::string UnwrittenPayloadReason(const std::filesystem::path& file, std::string_view reason);
std::string UnregisteredPayloadReason(const std::filesystem::path& file);
// The UnsavedTerrainStrokes::Reason text for a payload file that ScenePayloadRoot::Leaves.
std::string ChangedPayloadReason(const std::filesystem::path& file);
// The StopReason text for a payload file that a Save As did not copy (CopyScenePayloadFile).
std::string UncopiedPayloadReason(const std::filesystem::path& from, const std::filesystem::path& to);

// Copies the payload file `from` to `to` (FileSystem::CopyFileContents), which the user can write then. False with a
// warning when the copy fails.
bool CopyScenePayloadFile(const std::filesystem::path& from, const std::filesystem::path& to);

// Sets Terrain.BakeOriginScene to the saved scene on each terrain that has no scene or has
// `previousScenePath` (the path of the last save; none for a first save). A subscene or prefab terrain
// keeps its own file's scene. Call it after the scene file is written.
void AssignSavedSceneToTerrains(ECS::World& world, const std::optional<std::filesystem::path>& previousScenePath,
                                const std::filesystem::path& scenePath, AssetRegistry& registry);

} // namespace GameEngine::Editor
