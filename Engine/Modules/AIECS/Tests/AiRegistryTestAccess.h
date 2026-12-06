#pragma once

#include "AIECS/AiRegistry.h"
#include "AIECS/Assets/AiOptionSetAsset.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"

#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::AIECS
{

// The host calls that a scene load and the engine's loader make, for the tests that make them in their place.
struct AiRegistryTestAccess
{
    static uint16 ReserveProgram(AiRegistry& registry, const GUID& stableId, AssetType type)
    {
        return registry.ReserveProgram(stableId, type);
    }
    static bool BindProgram(AiRegistry& registry, uint16 id, SharedPtr<const AiOptionSetAsset> asset)
    {
        return registry.BindProgram(id, std::move(asset));
    }
    static void SetAssetLookup(AiRegistry& registry, AiRegistry::AssetLookup lookup, AiRegistry::GuidResolve resolve)
    {
        registry.SetAssetLookup(std::move(lookup), std::move(resolve));
    }
    // Registers a command of script code, as AiScriptNames does for a load.
    static uint16 RegisterCommand(AiRegistry& registry, AiScriptCommand command, std::string_view name)
    {
        return registry.RegisterCommand(std::move(command), name);
    }
    static size_t CountPendingPrograms(const AiRegistry& registry) { return registry.GetPendingPrograms().size(); }
    // Gives the registry a program file that a state runs, as the engine's loader does when the file has loaded.
    static void AddProgramFile(AiRegistry& registry, SharedPtr<const AiStateTreeAsset> asset)
    {
        registry.AddProgramFile(std::move(asset));
    }
    static std::vector<GUID> GetMissingProgramFiles(const AiRegistry& registry)
    {
        const std::span<const GUID> missing = registry.GetMissingProgramFiles();
        return {missing.begin(), missing.end()};
    }
};

} // namespace GameEngine::AIECS
