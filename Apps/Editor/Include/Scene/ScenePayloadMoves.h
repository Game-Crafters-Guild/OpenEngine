#pragma once

#include "AssetCore/GUID.h"
#include "Types/FlatMap.h"

#include <filesystem>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine::Editor
{

struct PlacedScenePayload;

// The zone payload references that the written saves of one document replaced, until the document opens another scene.
// Zones that name one payload share it, so a reference resolves alike for all of them (planets: PlanetLayerReferences).
// A replaced reference that an undo, a redo or a restored component brings back resolves to the open scene's own. An
// entity that came with a subscene can name the same file: it keeps its reference (Scene::IsEntityOfSubscene).
// The zones folders of the scenes that the document was saved from hold their files (ScenePayloadRoot::Moves).
class ScenePayloadMoves
{
public:
    // Records the zone references that a written save of `savedScenePath` replaced (`placed`). `openScenePath` is the
    // document's scene before that save: none for an untitled scene.
    void Record(std::span<const PlacedScenePayload> placed, const std::filesystem::path& savedScenePath,
                const std::optional<std::filesystem::path>& openScenePath);

    // The reference that `guid` resolves to now; `guid` itself when no save replaced it.
    GUID Resolve(const GUID& guid) const;

    bool Empty() const { return m_Replaced.Empty(); }

    // The zones folders of the scenes that the document was saved from, apart from the open scene's own.
    std::span<const std::filesystem::path> FormerZonesFolders() const { return m_FormerZonesFolders; }

private:
    FlatMap<GUID, GUID> m_Replaced; // a replaced reference to the reference that the open scene holds now
    std::vector<std::filesystem::path> m_FormerZonesFolders;
};

} // namespace GameEngine::Editor
