#pragma once

#include "Terrain/TerrainZonePayloadSaver.h"

#include "AssetCore/GUID.h"
#include "ECS/Entity.h"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::ECS { class World; }
namespace GameEngine { class AssetRegistry; }
namespace GameEngine::TerrainECS { class TerrainService; }

namespace GameEngine::Editor
{

class EditorChangeNotifications;
class PlanetLayerReferences;
class ScenePayloadRoot;
struct ChangedTerrainFile;

/// The sculpt file of height layer asset `layer`, or an empty path when the project has none.
std::filesystem::path PlanetLayerFileOf(const GUID& layer, const AssetRegistry& registry);

/// Writes the changed sculpt of each planet of `world`, also of one that is switched off, as its height layer (.gepage)
/// in `root`'s zones folder, with the zones' `mode` contract. A save writes a file in place only when `references` has it
/// for no other planet; else the planet gets a new file. A save leaves the planets that came with a subscene to
/// SaveSubscenePlanetLayers, and gives each other planet of their files a new file. Save of an empty sculpt clears
/// Terrain.HeightLayerGuid, and its file goes to EmptiedFiles only when it is in `root`'s zones folder. What the save
/// does goes to `placements` and `notifications` (when set). Returns the files written or emptied.
uint32_t FlushPlanetHeightLayers(ECS::World& world, const ScenePayloadRoot& root, AssetRegistry& registry,
                                 TerrainECS::TerrainService& service, PlanetLayerReferences& references,
                                 ZonePayloadFlushMode mode,
                                 ZonePayloadStagingLedger* stagingLedger, EditorChangeNotifications* notifications,
                                 ScenePayloadPlacements* placements = nullptr);

/// Adds each height layer whose .gepage file a save to `root` writes in place or deletes for an unsaved sculpt.
void FindHeightLayersSavedInPlace(ECS::World& world, const ScenePayloadRoot& root, const AssetRegistry& registry,
                                  const TerrainECS::TerrainService& service, PlanetLayerReferences& references,
                                  std::vector<GUID>& layers);

/// Adds each .gepage file that a save to `root` writes in place or deletes for an unsaved sculpt, although its write
/// time is not the one of the last read or write of the editor (PlanetPageOverlay::LayerWriteTime). A file that is gone
/// does not count.
void FindChangedHeightLayerFiles(ECS::World& world, const ScenePayloadRoot& root, const AssetRegistry& registry,
                                 const TerrainECS::TerrainService& service, PlanetLayerReferences& references,
                                 std::vector<ChangedTerrainFile>& files);

/// Writes the changed sculpt of each planet that came with a subscene into the file that the subscene names. Call it
/// when the scene file of the save is on the disk: until then, that scene can name the file for another planet. The
/// other copies of the subscene load a written file again; the Log names each one that had unsaved strokes. When the
/// copies have different strokes, the file takes those that changed last. A file that belongs to a prefab or a package
/// stays as it is. Returns the sculpts that were not written.
std::vector<UnsavedTerrainStrokes> SaveSubscenePlanetLayers(ECS::World& world, const ScenePayloadRoot& root,
                                                            AssetRegistry& registry,
                                                            TerrainECS::TerrainService& service,
                                                            const PlanetLayerReferences& references,
                                                            ZonePayloadStagingLedger* stagingLedger,
                                                            EditorChangeNotifications* notifications);

/// Points each planet whose height layer reference a save replaced (`references`) at the reference that the planet holds
/// now. A sculpt that `service` holds for the replaced reference moves to the new reference with it. `world` is in the
/// state `state` of the undo history (PlanetLayerReferences::Resolve).
void ResolveReplacedHeightLayers(ECS::World& world, TerrainECS::TerrainService& service,
                                 const PlanetLayerReferences& references, uint64 state);

/// Gives each planet of `placed` the height layer reference it had before the save, with its unsaved
/// sculpt. For a save whose scene file was not written.
void ReturnPlacedHeightLayer(ECS::World& world, TerrainECS::TerrainService& service,
                             std::span<const PlacedScenePayload> placed, EditorChangeNotifications* notifications);

} // namespace GameEngine::Editor
