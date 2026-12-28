#pragma once

#include "AssetCore/GUID.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

namespace GameEngine { class AssetManager; class AssetRegistry; }
namespace GameEngine::ECS { class World; }

namespace GameEngine::Editor
{

class SceneDocumentManager;

/// Names in the log the other scenes and prefabs of the project that use a sculpt file with unsaved strokes, because a
/// Save of the open scene changes the terrain there too. One line for each file while the project is open. Main thread
/// only.
class SharedSculptNotice
{
public:
    SharedSculptNotice();
    ~SharedSculptNotice();
    SharedSculptNotice(const SharedSculptNotice&) = delete;
    SharedSculptNotice& operator=(const SharedSculptNotice&) = delete;

    /// Call it each frame outside of Play, where no save runs, with the world of `document`. The first unsaved strokes on
    /// a sculpt file start a search on a job, and a later call writes the line. The answer of a search is dropped when
    /// another scene took the place of the open one, and when the open scene does not name the file any more.
    void Update(ECS::World& world, SceneDocumentManager& document);

    /// Stops the searches, waits for the one that runs, and forgets the files that had their line. Call it before the
    /// project closes or the engine stops, because a search reads the asset registry.
    void EndProject();

private:
    struct Searches;

    // The sculpts of `world` that have a file and unsaved strokes, and that this scene has not looked at.
    std::vector<GUID> FindNewUnsavedSculpts(ECS::World& world, const AssetRegistry& registry);
    void StartSearch(const GUID& sculpt, AssetRegistry& registry);
    void Tell(ECS::World& world, const GUID& sculpt, const std::vector<GUID>& users,
              const std::filesystem::path* openScene, const AssetManager& assets);

    std::unique_ptr<Searches> m_Searches; // null while no search was needed
    std::vector<GUID> m_LookedAt;         // the sculpts that FindNewUnsavedSculpts gave, until a save writes them
    std::vector<GUID> m_Told;             // the sculpts of the project that have their line
    std::uint64_t m_WorldGeneration = 0;  // World::GetLifecycleResetGeneration of the open scene
    std::uint64_t m_ZoneEditEpoch = 0;    // the zone payloads that FindNewUnsavedSculpts saw last
};

} // namespace GameEngine::Editor
