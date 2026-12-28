#pragma once

#include "ModifierStack/TerrainModifierGroundDirt.h"
#include "TerrainECS/TerrainModifierSystem.h"

#include <span>

namespace GameEngine::TerrainECS
{

class TerrainService;

// What two lists of modifiers differ in: the list that the ground shows and the list that it must show.
struct ModifierListChange
{
    GroundDirt Ground;  // every place where the two lists can give a different result
    GroundDirt Heights; // the places of Ground where the heights can differ
    // A modifier was added, removed, moved in the bake order, or changed apart from the texels of its zone.
    bool Geometry = false;
    // The texels of a zone changed.
    bool Payload = false;

    bool Any() const { return Geometry || Payload; }
};

// Compares two lists in bake order, with their hashes of HashModifierGeometry. A curve band gives the ground of its
// changed segments, a stroke in a zone the texels that `service` names, another modifier its bounds. A height pool that
// applies at another place in the order gives the ground that it shares with what it passed.
ModifierListChange CompareModifierLists(std::span<const ResolvedModifier> before,
                                        std::span<const ModifierHashes> beforeHashes,
                                        std::span<const ResolvedModifier> after,
                                        std::span<const ModifierHashes> afterHashes, const TerrainService& service);

} // namespace GameEngine::TerrainECS
