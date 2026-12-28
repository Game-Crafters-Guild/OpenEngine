#pragma once

// A walker with no order (idle or arrived) that makes way for another walker on a grid surface, and walks back
// to the cell it stood in. Private to PathfindingECS; ResolveRefusals (NavigationMakeWay.cpp) calls these.

#include "Systems/Navigation/NavigationMakeWaySearch.h"

namespace GameEngine::Pathfinding
{
class NavigationWorld;
} // namespace GameEngine::Pathfinding

namespace GameEngine::PathfindingECS::MakeWay
{

// Makes `stander`, a walker with no order, make way for `passer` at `depth` (1 or 2): a ring cell, a back-out that
// pushes the walkers on its walk, or out through the passer's cell. Its walk never enters the passer's goal. Does
// nothing when `stander` holds its place, makes way, or is in its retry period; a decision starts that period.
void DecideStandingMakeWay(Record& stander, Record& passer, uint8 depth, std::span<Record> records,
                           Pathfinding::NavigationWorld& navWorld, std::pmr::vector<PickedCell>& picked,
                           BackOutLists& lists, float32 currentTime);

// A walker that walks back at depth 1, refused a second time in a row by a walker with no order, makes that walker
// make way at depth 2. A walk back at depth 2, or one this pass decided for, moves no walker. In agent id order:
// of two walks back that refuse each other, the lower id moves the other, or makes way when the other finds no way.
void DecideWalkBackRefusals(std::span<Record> records, Pathfinding::NavigationWorld& navWorld,
                            std::pmr::vector<PickedCell>& picked, BackOutLists& lists, float32 currentTime);

// Starts the walk back of `walker`, a walker with no order whose make-way ends: to the center of the cell it
// stands in, then cell by cell to its home (AdvanceWalksHome).
void StartWalkHome(Record& walker, const Pathfinding::GridMap& grid, float32 currentTime);

// On its leg cell's center, a walk back takes the next cell of SearchHomeWalk as its leg; on its home's center it
// turns (stage AtHome). With no walk, or with no new leg for kWalkHomeGiveUpSeconds, it ends
// where the walker stands.
void AdvanceWalksHome(std::span<Record> records, Pathfinding::NavigationWorld& navWorld, BackOutLists& lists,
                      float32 currentTime);

} // namespace GameEngine::PathfindingECS::MakeWay
