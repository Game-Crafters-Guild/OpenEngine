#include "Scripting/BoneSocketABI.h"

#include "AbiHandles.h"
#include "AbiMainThread.h"
#include "AbiTransform.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/HierarchyQueries.h"
#include "Core/Engine.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/BoneSocketOperations.h"
#include "ScriptThunks.h"

#include <exception>
#include <string>

namespace
{

using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;
using GameEngine::Engine::Renderer::HeldItemChange;
using GameEngine::ScriptingAbi::EntityFromId;
using GameEngine::ScriptingAbi::RefuseScriptWrite;
using GameEngine::ScriptingAbi::WorldFromHandle;

constexpr const char* kHold = "BoneSocketApi.Hold";
constexpr const char* kRelease = "BoneSocketApi.Release";

// The answer of a hold or a release; a refusal names the fix. `target` names the socket or the new parent, and
// `liveTarget` says what to pass instead of a target that is not alive.
GE_Result Answer(const char* function, const char* target, const char* liveTarget, HeldItemChange change)
{
    const std::string head = std::string(function) + ": ";
    switch (change)
    {
    case HeldItemChange::Applied:
        return GE_Result_Ok;
    case HeldItemChange::ItemNotAlive:
        return RefuseScriptWrite(head + "`item` is not alive. Pass an entity that exists");
    case HeldItemChange::TargetNotAlive:
        return RefuseScriptWrite(head + "`" + target + "` is not alive. Pass " + liveTarget);
    case HeldItemChange::NotASocket:
        return RefuseScriptWrite(head + "`socket` has no BoneSocket. Pass the socket entity under the character (the "
                                        "entity with the BoneSocket component), or add a BoneSocket to this entity");
    case HeldItemChange::ItemIsASocket:
        return RefuseScriptWrite(head + "`item` has a BoneSocket, so it is a socket, not a held item. Pass the item, "
                                        "an entity to put under a socket. Move a socket with HierarchyApi.SetParent");
    case HeldItemChange::Cycle:
        return RefuseScriptWrite(head + "`" + target +
                                 "` is the item or an entity under it, so the hierarchy would form a loop. Pass a " +
                                 target + " that is not under the item");
    case HeldItemChange::TooDeep:
        return RefuseScriptWrite(head + "the chain above `" + target + "` holds more than " +
                                 std::to_string(GameEngine::Components::kMaxHierarchyDepth) +
                                 " entities before a root, the depth limit of the hierarchy. Pass a " + target +
                                 " nearer to a root");
    }
    return GE_Result_Fail;
}

static_assert(static_cast<uint8_t>(GameEngine::Components::BoneSocketState::Pending) == GE_BoneSocketState_Pending &&
                  static_cast<uint8_t>(GameEngine::Components::BoneSocketState::Attached) == GE_BoneSocketState_Attached &&
                  static_cast<uint8_t>(GameEngine::Components::BoneSocketState::NoCharacter) ==
                      GE_BoneSocketState_NoCharacter &&
                  static_cast<uint8_t>(GameEngine::Components::BoneSocketState::NoBone) == GE_BoneSocketState_NoBone &&
                  static_cast<uint8_t>(GameEngine::Components::BoneSocketState::NoPose) == GE_BoneSocketState_NoPose,
              "GE_BoneSocketState has the values of Components::BoneSocketState");

GE_Result Hold(World& world,
               GE_ECS_Entity itemId,
               GE_ECS_Entity socketId,
               const GE_ECS_Transform& grip,
               uint8_t* outSocketState)
{
    if (!GameEngine::ScriptingAbi::IsFinitePose(grip))
        return RefuseScriptWrite(std::string(kHold) +
                                 ": `grip` is not a pose: a value of its position or its basis is NaN or infinite. "
                                 "Give it a position, a rotation and a scale within the float range");
    GameEngine::Components::BoneSocketState state = GameEngine::Components::BoneSocketState::Pending;
    const HeldItemChange change =
        GameEngine::Engine::Renderer::HoldInBoneSocket(world, EntityFromId(itemId), EntityFromId(socketId),
                                                       GameEngine::ScriptingAbi::TransformFromAbi(grip), state);
    if (change == HeldItemChange::Applied && outSocketState)
        *outSocketState = static_cast<uint8_t>(state);
    return Answer(kHold, "socket",
                  "a socket entity that exists. A socket that a script creates with Commands exists from the next "
                  "frame: hold the item then",
                  change);
}

} // namespace

GE_API GE_Result GE_CDECL GE_BoneSocket_Hold(GE_Handle worldHandle,
                                             GE_ECS_Entity itemId,
                                             GE_ECS_Entity socketId,
                                             const GE_ECS_Transform* grip,
                                             uint8_t* outSocketState)
{
    try
    {
        if (outSocketState)
            *outSocketState = GE_BoneSocketState_Pending;
        if (!grip)
            return GameEngine::ScriptingAbi::RefuseNull(kHold, "grip");
        World* world = WorldFromHandle(worldHandle);
        if (!world || itemId == 0 || socketId == 0)
            return GameEngine::ScriptingAbi::RefuseZeroWorldOrEntity(kHold);
        if (!GameEngine::ScriptingAbi::OnEngineMainThreadFor(GameEngine::EngineCore::GetInstance()))
            return GameEngine::ScriptingAbi::RefuseThread(kHold, GameEngine::ScriptingAbi::ThreadRule::Main);
        return Hold(*world, itemId, socketId, *grip, outSocketState);
    }
    catch (const std::exception& exception)
    {
        return GameEngine::ScriptingAbi::CallFailed(kHold, exception.what());
    }
    catch (...)
    {
        return GameEngine::ScriptingAbi::CallFailed(kHold, "an unknown exception");
    }
}

GE_API GE_Result GE_CDECL GE_BoneSocket_Release(GE_Handle worldHandle, GE_ECS_Entity itemId, GE_ECS_Entity newParentId)
{
    try
    {
        World* world = WorldFromHandle(worldHandle);
        if (!world || itemId == 0)
            return GameEngine::ScriptingAbi::RefuseZeroWorldOrEntity(kRelease);
        if (!GameEngine::ScriptingAbi::OnEngineMainThreadFor(GameEngine::EngineCore::GetInstance()))
            return GameEngine::ScriptingAbi::RefuseThread(kRelease, GameEngine::ScriptingAbi::ThreadRule::Main);
        const EntityHandle newParent = newParentId == 0 ? EntityHandle{} : EntityFromId(newParentId);
        return Answer(kRelease, "newParent", "an entity that exists, or 0 (Entity.None) for the scene root",
                      GameEngine::Engine::Renderer::ReleaseHeldItem(*world, EntityFromId(itemId), newParent));
    }
    catch (const std::exception& exception)
    {
        return GameEngine::ScriptingAbi::CallFailed(kRelease, exception.what());
    }
    catch (...)
    {
        return GameEngine::ScriptingAbi::CallFailed(kRelease, "an unknown exception");
    }
}
