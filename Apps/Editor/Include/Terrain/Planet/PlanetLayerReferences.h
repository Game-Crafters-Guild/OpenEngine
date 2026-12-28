#pragma once

#include "AssetCore/GUID.h"
#include "ECS/Entity.h"
#include "Types/Types.h"

#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine { class AssetRegistry; }
namespace GameEngine::ECS { class World; }

namespace GameEngine::Editor
{

struct PlacedScenePayload;

// The height layer references that each planet of one document has had since the document opened, and the reference
// that each of them is now. It keeps a deleted planet, because an undo can bring that planet back.
class PlanetLayerReferences
{
public:
    // Adds the reference of each planet of `world` that the record does not have.
    void Observe(ECS::World& world);

    // Records that the scene file on the disk has the planets of `world` with their references, and no other planet:
    // after an open or a save.
    void ObserveSaved(ECS::World& world);

    // Records `layers`, which the scene file on the disk names for planets that the world does not have. When they are
    // not known, each layer file counts as the file of another planet until the next ObserveSaved.
    void AddSavedOfUnknownPlanets(const std::optional<std::vector<GUID>>& layers);

    // The layers that the scene file on the disk names for a planet that `world` does not have or that names another
    // layer there. Empty when they are not known. A backup of `world` keeps them for AddSavedOfUnknownPlanets.
    std::optional<std::vector<GUID>> SavedLayersOutside(const ECS::World& world) const;

    // Records the height layer references that a written save gave to the planets of `placed`. `newestState` is the
    // newest state of the undo history at the save (UndoRedoService::GetNewestNodeId).
    void Record(std::span<const PlacedScenePayload> placed, uint64 newestState);

    // The reference that `layer`, which `planet` names in the state `state` of the undo history, is now. It is `layer`
    // itself when no save after that state replaced it: the user can choose a replaced reference again, for example
    // with Revert on a prefab instance.
    GUID Resolve(ECS::EntityHandle planet, const GUID& layer, uint64 state) const;

    // For an undo history that is empty now. No older state can come back, so a replaced reference means itself again.
    void ForgetReplaced();

    // A layer that an undo can give back to `Planet`, which `world` does not have or which names another layer there.
    struct FormerLayer
    {
        ECS::EntityHandle Planet;
        GUID Layer; // the reference that it is now
        bool InSubscene;
    };
    std::vector<FormerLayer> FormerLayers(const ECS::World& world) const;

    // True when a reference of another planet is `layerFile` now. A save then writes no sculpt of `planet` onto it,
    // unless `planet` came with a subscene (SaveSubscenePlanetLayers).
    bool IsNamedByAnother(ECS::EntityHandle planet, const std::filesystem::path& layerFile,
                          const AssetRegistry& registry) const;

    // True when the scene file on the disk names `layerFile` for another planet, also for one that is deleted since. The
    // file then holds that planet's saved sculpt, and a restore writes no backup of `planet` onto it. The copies of a
    // subscene have one sculpt, so another copy does not count when `planet` came with a subscene (`inSubscene`).
    bool IsSavedFileOfAnother(ECS::EntityHandle planet, bool inSubscene, const std::filesystem::path& layerFile,
                              const AssetRegistry& registry) const;

private:
    static constexpr uint64 kEachState = std::numeric_limits<uint64>::max();

    struct Reference
    {
        ECS::EntityHandle Planet; // no entity for a planet of the scene file that the world does not have
        GUID Layer;   // the reference that the planet had
        GUID Current; // the reference that it is now
        uint64 LastState = kEachState; // the newest state of the undo history in which Layer means Current
        bool Saved = false; // the scene file on the disk has it
        bool InSubscene = false; // no save writes a new reference of the planet (Scene::IsEntityOfSubscene)
    };

    // True when the record has `layer` of `planet` with the present reference `current`.
    bool Has(ECS::EntityHandle planet, const GUID& layer, const GUID& current) const;

    std::vector<Reference> m_References; // a few for each planet, so a search is a scan
    bool m_SavedLayersKnown = true;      // m_References has each layer that the scene file on the disk names
};

} // namespace GameEngine::Editor
