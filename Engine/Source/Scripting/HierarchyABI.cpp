#include "Scripting/HierarchyABI.h"

#include "AbiHandles.h"
#include "AbiMainThread.h"
#include "Components/HierarchyQueries.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ScriptThunks.h"

#include <exception>
#include <string>

namespace
{

using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;
using GameEngine::ScriptingAbi::EntityFromId;
using GameEngine::ScriptingAbi::RefuseScriptWrite;
using GameEngine::ScriptingAbi::WorldFromHandle;

constexpr const char* kSetParent = "HierarchyApi.SetParent";
constexpr const char* kCutTransformHistory = "HierarchyApi.CutTransformHistory";

GE_Result SetParent(World& world, GE_ECS_Entity entityId, GE_ECS_Entity parentId, bool keepWorldPose)
{
    const EntityHandle parent = parentId == 0 ? EntityHandle{} : EntityFromId(parentId);
    switch (GameEngine::Components::SetParent(world, EntityFromId(entityId), parent, keepWorldPose))
    {
    case GameEngine::Components::SetParentResult::Set:
        return GE_Result_Ok;
    case GameEngine::Components::SetParentResult::EntityNotAlive:
        return GameEngine::ScriptingAbi::RefuseDeadEntity(kSetParent);
    case GameEngine::Components::SetParentResult::ParentNotAlive:
        return GameEngine::ScriptingAbi::RefuseDeadParent(kSetParent);
    case GameEngine::Components::SetParentResult::Cycle:
        return RefuseScriptWrite(std::string(kSetParent) +
                                 ": `parent` is the entity or an entity under it, so the hierarchy would form a loop. "
                                 "Pass a parent that is not under the entity, or first move that parent out from "
                                 "under the entity");
    case GameEngine::Components::SetParentResult::TooDeep:
        return RefuseScriptWrite(std::string(kSetParent) + ": the chain above `parent` holds more than " +
                                 std::to_string(GameEngine::Components::kMaxHierarchyDepth) +
                                 " entities before a root, the depth limit of the hierarchy. Pass a parent nearer "
                                 "to a root");
    }
    return GE_Result_Fail;
}

} // namespace

GE_API GE_Result GE_CDECL GE_Hierarchy_SetParent(GE_Handle worldHandle,
                                                 GE_ECS_Entity entityId,
                                                 GE_ECS_Entity parentId,
                                                 int32_t keepWorldPose)
{
    try
    {
        World* world = WorldFromHandle(worldHandle);
        if (!world || entityId == 0)
            return GameEngine::ScriptingAbi::RefuseZeroWorldOrEntity(kSetParent);
        if (!GameEngine::ScriptingAbi::OnEngineMainThreadFor(GameEngine::EngineCore::GetInstance()))
            return GameEngine::ScriptingAbi::RefuseThread(kSetParent, GameEngine::ScriptingAbi::ThreadRule::Main);
        return SetParent(*world, entityId, parentId, keepWorldPose != 0);
    }
    catch (const std::exception& exception)
    {
        return GameEngine::ScriptingAbi::CallFailed(kSetParent, exception.what());
    }
    catch (...)
    {
        return GameEngine::ScriptingAbi::CallFailed(kSetParent, "an unknown exception");
    }
}

GE_API GE_Result GE_CDECL GE_Hierarchy_CutTransformHistory(GE_Handle worldHandle, GE_ECS_Entity rootId)
{
    try
    {
        World* world = WorldFromHandle(worldHandle);
        if (!world || rootId == 0)
            return GameEngine::ScriptingAbi::RefuseZeroWorldOrEntity(kCutTransformHistory);
        if (!GameEngine::ScriptingAbi::OnEngineMainThreadFor(GameEngine::EngineCore::GetInstance()))
            return GameEngine::ScriptingAbi::RefuseThread(kCutTransformHistory,
                                                          GameEngine::ScriptingAbi::ThreadRule::Main);
        const EntityHandle root = EntityFromId(rootId);
        if (!world->IsValid(root))
            return GameEngine::ScriptingAbi::RefuseDeadEntity(kCutTransformHistory);
        GameEngine::Components::CutTransformHistory(*world, root);
        return GE_Result_Ok;
    }
    catch (const std::exception& exception)
    {
        return GameEngine::ScriptingAbi::CallFailed(kCutTransformHistory, exception.what());
    }
    catch (...)
    {
        return GameEngine::ScriptingAbi::CallFailed(kCutTransformHistory, "an unknown exception");
    }
}
