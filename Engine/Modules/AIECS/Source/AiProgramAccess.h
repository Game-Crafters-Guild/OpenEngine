#pragma once

#include "Types/FunctionRef.h"
#include "Types/Types.h"

#include <string>

namespace GameEngine
{
class GUID;
enum class AssetType;
} // namespace GameEngine

namespace GameEngine::ECS
{
struct EntityHandle;
} // namespace GameEngine::ECS

namespace GameEngine::Components
{
struct AiAgent;
} // namespace GameEngine::Components

namespace GameEngine::AIECS
{
class AiRegistry;

/// The host side of AiRegistry that the scene reader and the script API use (a friend of AiRegistry). Call each
/// function on the main thread while no AI system runs.
struct AiProgramAccess
{
    /// The program of the AI program asset `asset`. `currentGuid` gives the current GUID of a former GUID of a renamed
    /// or merged asset, and `findType` the type of an asset of the project. The newest program with the current GUID
    /// as its stable id comes first, a pending one included; else a pending program for the asset, which the engine's
    /// program loader loads and binds.
    /// @return AiAgent::kNoProgram, with the cause and the fix in `outError`, for a GUID that names no program and no
    ///         asset, an asset that is not a .scribe or .aioptions asset, and a full registry.
    static uint16 FindOrReserveProgram(AiRegistry& registry, const GUID& asset, FunctionRef<GUID(const GUID&)> currentGuid,
                                       FunctionRef<bool(const GUID&, AssetType&)> findType, std::string& outError);

    /// The current GUID of `guid` through the registry's GUID resolve (the engine's program loader); `guid` itself in
    /// a host with no resolve.
    static GUID CurrentGuid(const AiRegistry& registry, const GUID& guid);

    /// True, with the asset's type, when the registry's asset lookup finds an asset of the project with the GUID.
    /// False in a host with no lookup.
    static bool FindAssetType(const AiRegistry& registry, const GUID& guid, AssetType& outType);

    /// Clears the loaded agent's active path when its program does not have the path's option.
    static void KeepPathInProgram(const AiRegistry& registry, ECS::EntityHandle entity, Components::AiAgent& agent);
};

} // namespace GameEngine::AIECS
