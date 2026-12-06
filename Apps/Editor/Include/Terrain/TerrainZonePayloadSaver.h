#pragma once

#include "AssetCore/GUID.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <unordered_map>
#include <vector>

namespace GameEngine::ECS { class World; }
namespace GameEngine { class AssetRegistry; }
namespace GameEngine::TerrainECS { class TerrainService; }

namespace GameEngine::Editor
{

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

    // Autosave backup: stage the bytes of each zone that has a live .tzone file in the scene's backup folder
    // (StagedZonePayloadPathFor). It writes no live file, mints no file and changes no component, so a zone
    // created since the last Save waits for that Save. NeedsSave stays set.
    BackupExistingOnly,
};

// Autosave staging bookkeeping: the payload DataVersion each zone was last
// staged at. Staging is idempotent per stroke — an idle timer tick re-stages
// nothing. Owned by the scene document (reset on document load) because the
// staged files live beside that document's zones.
struct ZonePayloadStagingLedger
{
    std::unordered_map<GUID, uint64_t> StagedDataVersions;
    uint64_t StagedHeightLayerVersion = 0; // the planet sculpt version last staged (FlushPlanetHeightLayer)
};

// Persist dirty terrain zone payloads (brush-authored sculpt/paint data) to
// .tzone files next to the scene. Each write is atomic (temp + rename) so a
// crash mid-write cannot truncate the last good file. `mode` selects whether an
// unsaved zone may be minted + ref-swapped (Save) or is skipped (backup);
// backup mode requires `stagingLedger` and stages backup-side only.
// Returns the number of payloads written.
uint32_t FlushDirtyZonePayloads(ECS::World& world, const std::filesystem::path& scenePath,
                                AssetRegistry& registry, TerrainECS::TerrainService& service,
                                ZonePayloadFlushMode mode,
                                ZonePayloadStagingLedger* stagingLedger = nullptr);

// Sets Terrain.BakeOriginScene to the saved scene on each terrain that has no scene or has
// `previousScenePath` (the path of the last save; none for a first save). A subscene or prefab terrain
// keeps its own file's scene. Call it after the scene file is written.
void AssignSavedSceneToTerrains(ECS::World& world, const std::optional<std::filesystem::path>& previousScenePath,
                                const std::filesystem::path& scenePath, AssetRegistry& registry);

} // namespace GameEngine::Editor
