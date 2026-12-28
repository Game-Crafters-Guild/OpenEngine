#include "Scripting/AnimatorABI.h"

#include "AbiHandles.h"
#include "AbiMainThread.h"
#include "Animation/AnimationEvent.h"
#include "Animation/AnimationEventCollectorStore.h"
#include "Components/Animation/Animator.h"
#include "Core/Engine.h"
#include "DllEngineBootstrap.h"
#include "ECSModules/Rendering/Systems/BoneSocketOperations.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/AnimatorScenePlayback.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Logger/Logger.h"
#include "ScriptThunks.h"
#include "Types/StringId.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cmath>
#include <cstring>
#include <exception>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using GameEngine::Components::Animator;
using GameEngine::DllBootstrap::EnsureEngineInitialized;
using GameEngine::ScriptingAbi::CallFailed;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;
using GameEngine::Engine::Renderer::ProcessClipAnimatorCommands;
using GameEngine::ScriptingAbi::EntityFromId;
using GameEngine::ScriptingAbi::GuidFromAbiBytes;
using GameEngine::ScriptingAbi::WorldFromHandle;

static Animator* EnsureAnimator(World& world, EntityHandle entity)
{
    auto* animator = world.GetComponentForWrite<Animator>(entity);
    if (animator)
        return animator;
    world.AddComponentImmediate(entity, Animator{});
    return world.GetComponentForWrite<Animator>(entity);
}

// Stamps the entity's Animator (added when it has none) and applies the clip commands. A throw, for example a refused
// add of the Animator while the AI calls a C# input or condition, returns as CallFailed of `function`.
template <typename Stamp>
static GE_Result StampAndApply(const char* function, World* world, GE_ECS_Entity entityId, Stamp&& stamp)
{
    try
    {
        if (EnsureEngineInitialized() != GE_Result_Ok)
            return GE_Result_NotInitialized;
        if (!world)
            return GE_Result_InvalidArg;
        const EntityHandle entity = EntityFromId(entityId);
        if (!world->IsValid(entity))
            return GE_Result_NotFound;
        Animator* animator = EnsureAnimator(*world, entity);
        if (!animator)
            return GE_Result_Fail;
        stamp(*animator);
        ProcessClipAnimatorCommands(*world);
        return GE_Result_Ok;
    }
    catch (const std::exception& error)
    {
        return CallFailed(function, error.what());
    }
    catch (...)
    {
        return CallFailed(function, "an exception that is not a std::exception");
    }
}

} // namespace

GE_API GE_Result GE_CDECL GE_Animator_PlayStateOnEntity(GE_Handle worldHandle,
                                                        GE_ECS_Entity entityId,
                                                        const char* animationNameUtf8,
                                                        uint32_t animationNameLength)
{
    if (!animationNameUtf8 && animationNameLength > 0)
        return GE_Result_InvalidArg;
    const std::string_view name(animationNameUtf8 ? animationNameUtf8 : "", animationNameLength);
    return StampAndApply(__func__, WorldFromHandle(worldHandle), entityId, [&](Animator& animator) {
        animator.PlayState(name);
    });
}

GE_API GE_Result GE_CDECL GE_Animator_PlayStateClipOnEntity(GE_Handle worldHandle,
                                                            GE_ECS_Entity entityId,
                                                            const uint8_t clipGuidBytes[16])
{
    if (!clipGuidBytes)
        return GE_Result_InvalidArg;
    return StampAndApply(__func__, WorldFromHandle(worldHandle), entityId, [&](Animator& animator) {
        animator.PlayState(GuidFromAbiBytes(clipGuidBytes));
    });
}

GE_API GE_Result GE_CDECL GE_Animator_CrossFadeSecondsOnEntity(GE_Handle worldHandle,
                                                               GE_ECS_Entity entityId,
                                                               const char* animationNameUtf8,
                                                               uint32_t animationNameLength,
                                                               float blendSeconds)
{
    if (!animationNameUtf8 && animationNameLength > 0)
        return GE_Result_InvalidArg;
    const std::string_view name(animationNameUtf8 ? animationNameUtf8 : "", animationNameLength);
    return StampAndApply(__func__, WorldFromHandle(worldHandle), entityId, [&](Animator& animator) {
        animator.CrossFadeSeconds(name, blendSeconds);
    });
}

GE_API GE_Result GE_CDECL GE_Animator_CrossFadeSecondsClipOnEntity(GE_Handle worldHandle,
                                                                   GE_ECS_Entity entityId,
                                                                   const uint8_t clipGuidBytes[16],
                                                                   float blendSeconds)
{
    if (!clipGuidBytes)
        return GE_Result_InvalidArg;
    return StampAndApply(__func__, WorldFromHandle(worldHandle), entityId, [&](Animator& animator) {
        animator.CrossFadeSeconds(GuidFromAbiBytes(clipGuidBytes), blendSeconds);
    });
}

GE_API GE_Result GE_CDECL GE_Animator_PauseOnEntity(GE_Handle worldHandle, GE_ECS_Entity entityId)
{
    return StampAndApply(__func__, WorldFromHandle(worldHandle), entityId, [&](Animator& animator) {
        animator.Pause();
    });
}

GE_API GE_Result GE_CDECL GE_Animator_StopOnEntity(GE_Handle worldHandle, GE_ECS_Entity entityId)
{
    return StampAndApply(__func__, WorldFromHandle(worldHandle), entityId, [&](Animator& animator) {
        animator.Stop();
    });
}

GE_API GE_Result GE_CDECL GE_Animator_SeekOnEntity(GE_Handle worldHandle, GE_ECS_Entity entityId, float timeSeconds)
{
    if (!std::isfinite(timeSeconds))
    {
        Logger::Log::Error("AnimatorApi.Seek ignored non-finite timeSeconds={} for entity={}: "
                           "use a finite time in seconds.", timeSeconds, EntityFromId(entityId).ToString());
        return GE_Result_InvalidArg;
    }
    return StampAndApply(__func__, WorldFromHandle(worldHandle), entityId, [&](Animator& animator) {
        animator.Seek(timeSeconds);
    });
}

namespace
{

constexpr const char* kGetTime = "AnimatorApi.GetTime";

// The walk of GetTime, kept from call to call: GetTime runs on the main thread only, so a script that reads the time
// each frame asks no memory.
GameEngine::Engine::Renderer::Playback::TimedPartScratch& GetTimeScratch()
{
    static GameEngine::Engine::Renderer::Playback::TimedPartScratch scratch;
    return scratch;
}

} // namespace

GE_API GE_Result GE_CDECL GE_Animator_GetTimeOnEntity(GE_Handle worldHandle, GE_ECS_Entity entityId, float* outTimeSeconds)
{
    try
    {
        if (!outTimeSeconds)
            return GameEngine::ScriptingAbi::RefuseNull(kGetTime, "outTimeSeconds");
        *outTimeSeconds = 0.0f;
        World* world = WorldFromHandle(worldHandle);
        if (!world || entityId == 0)
            return GameEngine::ScriptingAbi::RefuseZeroWorldOrEntity(kGetTime);
        if (!GameEngine::ScriptingAbi::OnEngineMainThreadFor(GameEngine::EngineCore::GetInstance()))
            return GameEngine::ScriptingAbi::RefuseThread(kGetTime, GameEngine::ScriptingAbi::ThreadRule::Main);
        const EntityHandle entity = EntityFromId(entityId);
        if (!world->IsValid(entity))
            return GameEngine::ScriptingAbi::RefuseDeadEntity(kGetTime);
        const EntityHandle part = GameEngine::Engine::Renderer::Playback::TimedPartOf(*world, entity, GetTimeScratch());
        if (!part.IsValid())
            return GameEngine::ScriptingAbi::RefuseNotFound(
                std::string(kGetTime) + ": the entity plays no clip. Pass an entity with an Animator, an AnimatorRef or "
                                        "a HumanoidRetargeterComponent");
        *outTimeSeconds = GameEngine::Engine::Renderer::Playback::ClipTimeOf(*world, part);
        return GE_Result_Ok;
    }
    catch (const std::exception& exception)
    {
        return GameEngine::ScriptingAbi::CallFailed(kGetTime, exception.what());
    }
    catch (...)
    {
        return GameEngine::ScriptingAbi::CallFailed(kGetTime, "an unknown exception");
    }
}

namespace
{

// Stamps the entity's Animator (added when it has none), like StampAndApply with no clip commands.
template <typename Stamp>
static GE_Result StampOnly(const char* function, World* world, GE_ECS_Entity entityId, Stamp&& stamp)
{
    try
    {
        if (EnsureEngineInitialized() != GE_Result_Ok)
            return GE_Result_NotInitialized;
        if (!world)
            return GE_Result_InvalidArg;
        const EntityHandle entity = EntityFromId(entityId);
        if (!world->IsValid(entity))
            return GE_Result_NotFound;
        Animator* animator = EnsureAnimator(*world, entity);
        if (!animator)
            return GE_Result_Fail;
        stamp(*animator);
        return GE_Result_Ok;
    }
    catch (const std::exception& error)
    {
        return CallFailed(function, error.what());
    }
    catch (...)
    {
        return CallFailed(function, "an exception that is not a std::exception");
    }
}

} // namespace

GE_API GE_Result GE_CDECL GE_Animator_PlayGraphOnEntity(GE_Handle worldHandle,
                                                        GE_ECS_Entity entityId,
                                                        const uint8_t graphGuidBytes[16])
{
    if (!graphGuidBytes)
        return GE_Result_InvalidArg;
    return StampOnly(__func__, WorldFromHandle(worldHandle), entityId, [&](Animator& animator) {
        animator.PlayGraph(GuidFromAbiBytes(graphGuidBytes));
    });
}

GE_API GE_Result GE_CDECL GE_Animator_SetFloatOnEntity(GE_Handle worldHandle,
                                                       GE_ECS_Entity entityId,
                                                       const char* nameUtf8,
                                                       uint32_t nameLength,
                                                       float value)
{
    if (!nameUtf8 && nameLength > 0)
        return GE_Result_InvalidArg;
    const std::string_view name(nameUtf8 ? nameUtf8 : "", nameLength);
    return StampOnly(__func__, WorldFromHandle(worldHandle), entityId, [&](Animator& animator) {
        animator.SetFloat(name, value);
    });
}

GE_API GE_Result GE_CDECL GE_Animator_SetBoolOnEntity(GE_Handle worldHandle,
                                                      GE_ECS_Entity entityId,
                                                      const char* nameUtf8,
                                                      uint32_t nameLength,
                                                      int32_t value)
{
    if (!nameUtf8 && nameLength > 0)
        return GE_Result_InvalidArg;
    const std::string_view name(nameUtf8 ? nameUtf8 : "", nameLength);
    return StampOnly(__func__, WorldFromHandle(worldHandle), entityId, [&](Animator& animator) {
        animator.SetBool(name, value != 0);
    });
}

GE_API GE_Result GE_CDECL GE_Animator_SetTriggerOnEntity(GE_Handle worldHandle,
                                                         GE_ECS_Entity entityId,
                                                         const char* nameUtf8,
                                                         uint32_t nameLength)
{
    if (!nameUtf8 && nameLength > 0)
        return GE_Result_InvalidArg;
    const std::string_view name(nameUtf8 ? nameUtf8 : "", nameLength);
    return StampOnly(__func__, WorldFromHandle(worldHandle), entityId, [&](Animator& animator) {
        animator.SetTrigger(name);
    });
}

namespace
{

static_assert(sizeof(GE_AnimationEventRecord) == 80, "AnimationEventRecord in Managed/Scripting.ABI mirrors 80 bytes");
static_assert(offsetof(GE_AnimationEventRecord, nameId) == 0);
static_assert(offsetof(GE_AnimationEventRecord, timeSeconds) == 8);
static_assert(offsetof(GE_AnimationEventRecord, nameLength) == 12);
static_assert(offsetof(GE_AnimationEventRecord, name) == 16);

// Logs, once per process, that GE_Animator_PollEventsOnEntity was refused on a thread the engine does not schedule: a
// script that polls from its own thread every frame would otherwise fill the log with the same line.
void ReportPollRefusedOffEngineThreads()
{
    static std::atomic<bool> s_Reported{false};
    if (s_Reported.exchange(true))
        return;
    Logger::Log::Error("GE_Animator_PollEventsOnEntity (AnimatorApi.PollEvents) was called from a thread the engine "
                       "does not schedule and was refused: the animation wave writes the events on the engine's "
                       "threads, and a thread of your own can run while it does. Poll from a system's update, or post "
                       "the poll to the main thread with MainThread.Post.");
}

GE_AnimationEventRecord ToRecord(const GameEngine::Animation::FiredEvent& fired)
{
    static_assert(GameEngine::Animation::FiredEvent::kNameCapacity == GE_ANIMATION_EVENT_NAME_CAPACITY);
    GE_AnimationEventRecord record{};
    record.nameId = fired.NameId;
    record.timeSeconds = fired.Time;
    record.nameLength = fired.NameLength;
    const std::string_view name = fired.GetName();
    std::memcpy(record.name, name.data(), name.size());
    return record;
}

GE_Result PollEvents(World* world, GE_ECS_Entity entityId, GE_AnimationEventRecord* records, int32_t recordCapacity,
                     int32_t* outCount)
{
    if (!world)
        return GE_Result_InvalidArg;
    // Admitted on the engine's threads only: the animation wave that writes the collectors runs on them, and a
    // system's update (wherever the scheduler runs it) is ordered after that wave.
    if (!GameEngine::ScriptingAbi::OnEngineThreadFor(GameEngine::EngineCore::GetInstance()))
    {
        ReportPollRefusedOffEngineThreads();
        return GE_Result_Fail;
    }
    const EntityHandle entity = EntityFromId(entityId);
    if (!world->IsValid(entity))
        return GE_Result_NotFound;
    const Animator* animator = world->GetComponent<Animator>(entity);
    if (!animator)
        return GE_Result_NotFound;

    GameEngine::Animation::AnimationEventCollector* collector =
        GameEngine::Animation::AnimationEventCollectorStore::Instance().Get(animator->eventCollectorId);
    if (!collector)
        return GE_Result_Ok;
    const std::span<const GameEngine::Animation::FiredEvent> unpolled = collector->GetUnpolledEvents();
    const size_t count = std::min(unpolled.size(), static_cast<size_t>(recordCapacity));
    for (size_t i = 0; i < count; ++i)
        records[i] = ToRecord(unpolled[i]);
    collector->MarkPolled(count);
    *outCount = static_cast<int32_t>(count);
    return GE_Result_Ok;
}

} // namespace

GE_API GE_Result GE_CDECL GE_Animator_PollEventsOnEntity(GE_Handle worldHandle,
                                                         GE_ECS_Entity entityId,
                                                         GE_AnimationEventRecord* records,
                                                         int32_t recordCapacity,
                                                         int32_t* outCount)
{
    try
    {
        if (outCount)
            *outCount = 0;
        if (!outCount || recordCapacity < 0 || (!records && recordCapacity != 0))
            return GE_Result_InvalidArg;
        return PollEvents(WorldFromHandle(worldHandle), entityId, records, recordCapacity, outCount);
    }
    catch (const std::exception& exception)
    {
        Logger::Log::Error("GE_Animator_PollEventsOnEntity (AnimatorApi.PollEvents) failed: {}", exception.what());
        return GE_Result_Fail;
    }
    catch (...)
    {
        Logger::Log::Error("GE_Animator_PollEventsOnEntity (AnimatorApi.PollEvents) failed with an unknown exception.");
        return GE_Result_Fail;
    }
}

namespace
{

using GameEngine::Engine::Renderer::BoneWorldPose;
using GameEngine::Engine::Renderer::WatchedBoneQuery;

constexpr const char* kGetBoneWorldTransform = "AnimatorApi.GetBoneWorldTransform";

static_assert(sizeof(GE_BonePose) == 40, "BonePose in Managed/Scripting.ABI mirrors 40 bytes");
static_assert(offsetof(GE_BonePose, rotation) == 24);

GE_Result GetBoneWorldTransform(World& world, GE_ECS_Entity characterId, std::string_view boneKey, GE_BonePose& out)
{
    const EntityHandle character = EntityFromId(characterId);
    if (!world.IsValid(character))
        return GameEngine::ScriptingAbi::RefuseDeadEntity(kGetBoneWorldTransform);
    BoneWorldPose pose;
    std::vector<std::string> closestKeys;
    const std::string head = std::string(kGetBoneWorldTransform) + ": ";
    const std::string bone = "'" + std::string(boneKey) + "'";
    switch (GameEngine::Engine::Renderer::WatchedBoneWorldPose(world, character, boneKey, pose, closestKeys))
    {
    case WatchedBoneQuery::Found:
        break;
    case WatchedBoneQuery::NoCharacter:
        return GameEngine::ScriptingAbi::RefuseNotFound(
            head + "`character` has no skeleton. Pass the entity of the character that has the SkeletonRef, or the "
                   "root of its model");
    case WatchedBoneQuery::NoPose:
        return GameEngine::ScriptingAbi::RefuseNotFound(
            head + "the model of the character is still loading. Ask again in a later frame, when a BoneSocket on "
                   "bone " + bone + " reports Attached");
    case WatchedBoneQuery::NoBone:
        return GameEngine::ScriptingAbi::RefuseNotFound(
            head + "the character has no bone " + bone + ". Pass a bone key of its skeleton, as BoneSocket.BoneName " +
            "holds it." + GameEngine::Engine::Renderer::DescribeClosestBoneKeys(
                                closestKeys, GameEngine::Engine::Renderer::ClosestBoneKeysReader::Log));
    case WatchedBoneQuery::NotWatched:
        return GameEngine::ScriptingAbi::RefuseNotFound(
            head + "no BoneSocket of the character watches bone " + bone +
            ", so the engine keeps no CPU pose of it. Add a BoneSocket for this bone under the character (best in its "
            "prefab), and ask when the socket reports Attached");
    }
    out.position[0] = pose.Position.X;
    out.position[1] = pose.Position.Y;
    out.position[2] = pose.Position.Z;
    const glm::quat rotation = pose.Rotation.GetGLM();
    out.rotation[0] = rotation.x;
    out.rotation[1] = rotation.y;
    out.rotation[2] = rotation.z;
    out.rotation[3] = rotation.w;
    return GE_Result_Ok;
}

} // namespace

GE_API GE_Result GE_CDECL GE_Animator_GetBoneWorldTransformOnEntity(GE_Handle worldHandle,
                                                                    GE_ECS_Entity characterId,
                                                                    const char* boneKeyUtf8,
                                                                    uint32_t boneKeyLength,
                                                                    GE_BonePose* outPose)
{
    try
    {
        if (!outPose)
            return GameEngine::ScriptingAbi::RefuseNull(kGetBoneWorldTransform, "outPose");
        *outPose = GE_BonePose{};
        if (!boneKeyUtf8 && boneKeyLength > 0)
            return GameEngine::ScriptingAbi::RefuseNull(kGetBoneWorldTransform, "boneKey");
        World* world = WorldFromHandle(worldHandle);
        if (!world || characterId == 0)
            return GameEngine::ScriptingAbi::RefuseZeroWorldOrEntity(kGetBoneWorldTransform);
        if (!GameEngine::ScriptingAbi::OnEngineMainThreadFor(GameEngine::EngineCore::GetInstance()))
            return GameEngine::ScriptingAbi::RefuseThread(kGetBoneWorldTransform,
                                                          GameEngine::ScriptingAbi::ThreadRule::Main);
        GE_BonePose pose{};
        const GE_Result result = GetBoneWorldTransform(
            *world, characterId, std::string_view(boneKeyUtf8 ? boneKeyUtf8 : "", boneKeyLength), pose);
        if (result == GE_Result_Ok)
            *outPose = pose;
        return result;
    }
    catch (const std::exception& exception)
    {
        return GameEngine::ScriptingAbi::CallFailed(kGetBoneWorldTransform, exception.what());
    }
    catch (...)
    {
        return GameEngine::ScriptingAbi::CallFailed(kGetBoneWorldTransform, "an unknown exception");
    }
}
