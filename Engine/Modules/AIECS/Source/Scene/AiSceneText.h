#pragma once

#include "Types/Types.h"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Scene
{
struct SceneReadContext;
struct SceneValue;
struct SceneWriteContext;
} // namespace GameEngine::Scene

namespace GameEngine::AIECS
{

/// The scene text of a record subject or owner: an entity reference when `isEntity`, else the number.
std::string FormatAiValue(const Scene::SceneWriteContext& ctx, uint64 value, bool isEntity);

/// The scene text "[a, b, ...]" of `values`. The two cells from each of `entityCells` save as one entity
/// reference (WriteEntityCells); the other cells save as numbers.
std::string FormatAiValues(const Scene::SceneWriteContext& ctx, std::span<const uint32> values,
                           std::span<const uint16> entityCells);

/// Reads one item that FormatAiValue wrote. An entity reference gives the id of the loaded entity,
/// or 0 when the entity is not in the load.
bool ReadAiValue(const Scene::SceneReadContext& ctx, const Scene::SceneValue& item, uint64& out);

/// Reads the list that FormatAiValues wrote into at most `maxCount` cells. A number fills one cell, and
/// an entity reference fills two.
bool ReadAiValues(const Scene::SceneReadContext& ctx, std::string_view text, size_t maxCount, std::vector<uint32>& out,
                  std::string* outError);

} // namespace GameEngine::AIECS
