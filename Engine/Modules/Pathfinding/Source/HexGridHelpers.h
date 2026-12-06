#pragma once

#include "Types/Types.h"

namespace GameEngine::Pathfinding
{

// The floor of `value` as a cell index. False, with `outIndex` unchanged, for NaN, an infinity or a
// value past the int32 range: no cell holds it, and its cast to int32 is undefined.
bool FloorToCellIndex(float32 value, int32& outIndex);

} // namespace GameEngine::Pathfinding

namespace GameEngine::Pathfinding::HexGrid
{

// 6 neighbor offsets for odd-r offset hex grid
void GetNeighborOffsets(uint32 row, int32* outDx, int32* outDz, uint32& outCount);

// Hex distance between two offset coordinates (convert to cube coords internally)
float32 Distance(uint32 ax, uint32 az, uint32 bx, uint32 bz);

// An offset from the grid's origin to the offset hex coordinate that holds it. False, with the out
// values unchanged, when no int32 coordinate holds it (NaN, an infinity, a value past the int32 range).
bool LocalToHex(float32 localX, float32 localZ, float32 cellSize, int32& outCol, int32& outRow);

// An offset hex coordinate to its center, as an offset from the grid's origin.
void HexToLocal(uint32 col, uint32 row, float32 cellSize, float32& outX, float32& outZ);

} // namespace GameEngine::Pathfinding::HexGrid
