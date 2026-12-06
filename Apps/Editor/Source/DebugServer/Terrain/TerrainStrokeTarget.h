#pragma once

#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>

namespace GameEngine::Components
{
struct Terrain;
} // namespace GameEngine::Components
namespace GameEngine::ECS
{
struct EntityHandle;
} // namespace GameEngine::ECS
namespace GameEngine::TerrainECS
{
class TerrainService;
} // namespace GameEngine::TerrainECS

namespace GameEngine::Editor
{

// Stroke-endpoint resolution for the `terrain_sculpt_dab` IPC handler: turns the request's
// `pos`/`dir` (and `end_pos`/`end_dir`) parameters into world-space targets, and interpolates
// between two of them along the domain's own path.
//
// It lives apart from the handler because every rejection here is a guard the sculpt path
// downstream cannot make for itself: a non-finite target passes every `length < epsilon`
// check further down (a NaN compares false against all of them), so the stroke reports
// success while writing nothing. Resolution is where a bad endpoint has to die.

// Unit-sphere slerp between two surface directions. Both inputs must be unit length and
// finite; a zero-length input normalizes to NaN and propagates.
Mathematics::Vector3 SlerpDir(const Mathematics::Vector3& a, const Mathematics::Vector3& b, float t);

// A stroke endpoint from `posKey` (a world position) or `dirKey` (on a planet only: the point at that offset from
// `planetCenter`, which is empty on a planar terrain). A planet's center, a non-finite component and a key that
// means nothing on the domain are refused with the fix in `err`; with neither key, false and `err` empty.
bool ResolveStrokeTarget(const nlohmann::json& params, const char* posKey, const char* dirKey,
                         const std::optional<Mathematics::WorldPosition>& planetCenter,
                         Mathematics::WorldPosition& out, std::string& err);

// The target of the dab at `t` (0 to 1) of a stroke from `start` to `end`; `start` when the stroke has no end.
// A planar stroke (no `planetCenter`) moves along the line in double; a planet stroke slerps the directions
// from the planet's center.
Mathematics::WorldPosition StrokeDabTarget(const Mathematics::WorldPosition& start, const Mathematics::WorldPosition& end,
                                           bool hasEnd, const std::optional<Mathematics::WorldPosition>& planetCenter,
                                           double t);

// Why a dab on planet `planet`, whose Terrain is `terrain`, writes nothing: the service refuses the
// sculpt the planet holds (TerrainService::PlanetSculptRefusal). Empty when a dab may write.
std::string DescribePlanetDabRefusal(const TerrainECS::TerrainService& service, ECS::EntityHandle planet,
                                     const Components::Terrain& terrain);

} // namespace GameEngine::Editor
