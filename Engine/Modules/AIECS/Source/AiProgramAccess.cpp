#include "AiProgramAccess.h"

#include "AIECS/AiRegistry.h"
#include "AIECS/Components/AiAgent.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"

#include <string>

namespace GameEngine::AIECS
{
namespace
{

// The newest utility program whose stable id is `stableId`, else the newest state-tree program with it, a pending
// program included, or AiAgent::kNoProgram.
uint16 FindProgramByStableId(const AiRegistry& registry, const GUID& stableId)
{
    uint16 found = Components::AiAgent::kNoProgram;
    for (uint16 id = 0; const AiProgram* program = registry.FindProgram(id); ++id)
    {
        if (program->StableId == stableId)
            found = id;
    }
    if (found != Components::AiAgent::kNoProgram)
        return found;
    for (uint16 id = Components::AiAgent::kStateTreeProgramBit;
         const AiStateTreeProgram* tree = registry.FindStateTree(id); ++id)
    {
        if (tree->StableId == stableId)
            found = id;
    }
    return found;
}

} // namespace

uint16 AiProgramAccess::FindOrReserveProgram(AiRegistry& registry, const GUID& asset,
                                             FunctionRef<GUID(const GUID&)> currentGuid,
                                             FunctionRef<bool(const GUID&, AssetType&)> findType, std::string& outError)
{
    const GUID current = currentGuid(asset);
    if (current.IsNull())
    {
        outError = "the GUID is null, so it names no AI program. Pass the GUID of a .scribe or .aioptions asset";
        return Components::AiAgent::kNoProgram;
    }
    if (const uint16 found = FindProgramByStableId(registry, current); found != Components::AiAgent::kNoProgram)
        return found;
    AssetType type = AssetType::Unknown;
    if (!findType(current, type))
    {
        outError = "no AI program and no asset of the project has the GUID " + asset.ToString() +
                   ". Pass the GUID of a .scribe or .aioptions asset of the project, or give the program that your "
                   "game builds in code this GUID as its stable id first";
        return Components::AiAgent::kNoProgram;
    }
    if (type != AssetType::AiOptionSet && type != AssetType::AiStateTree)
    {
        outError = "the asset " + current.ToString() + " is a " + AssetTypeToString(type) +
                   " asset, not an AI program. Pass the GUID of a .scribe or .aioptions asset";
        return Components::AiAgent::kNoProgram;
    }
    const uint16 id = registry.ReserveProgram(current, type);
    if (id == Components::AiAgent::kNoProgram)
        outError = "the registry did not reserve a program for the asset " + current.ToString() +
                   "; the log names the cause";
    return id;
}

GUID AiProgramAccess::CurrentGuid(const AiRegistry& registry, const GUID& guid)
{
    return registry.m_GuidResolve ? registry.m_GuidResolve(guid) : guid;
}

bool AiProgramAccess::FindAssetType(const AiRegistry& registry, const GUID& guid, AssetType& outType)
{
    return registry.m_AssetLookup && registry.m_AssetLookup(guid, outType);
}

void AiProgramAccess::KeepPathInProgram(const AiRegistry& registry, ECS::EntityHandle entity,
                                        Components::AiAgent& agent)
{
    registry.KeepPathInProgram(entity, agent);
}

} // namespace GameEngine::AIECS
