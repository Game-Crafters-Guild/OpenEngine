#include "PhysicsECS/PhysicsScriptApi.h"

#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/KinematicBody.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/PhysicsEntityEventCallbacks.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "Systems/PhysicsPoseWriteback.h"

#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "Components/TransformDirtyFeed.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Mathematics/Ray.h"
#include "Physics/PhysicsWorld.h"
#include "Types/FlatSet.h"

#include <limits>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace GameEngine::PhysicsECS::Script
{
namespace
{

// The live body of the entity's PhysicsBody and the world it lives in, or null for either when there
// is none (no body, a body the physics systems have not created yet, or no world outside play).
struct BodyRef
{
    Physics::PhysicsWorld* World = nullptr;
    Physics::BodyHandle Body{};
};

BodyRef FindBody(const ECS::World& world, ECS::EntityHandle entity)
{
    Physics::PhysicsWorld* physics = PhysicsWorldService::TryGet();
    const Components::PhysicsBody* body = physics != nullptr ? world.GetComponent<Components::PhysicsBody>(entity) : nullptr;
    if (body == nullptr || !body->initialized || !physics->IsBodyValid(body->body))
        return {};
    return BodyRef{physics, body->body};
}

// True the first time `key` is seen in the current physics world, so a warning logs once per key and world. Each key
// type keeps its own set, which a new physics world clears.
template <class Key>
bool IsFirstInPhysicsWorld(const Key& key)
{
    static std::mutex s_Mutex;
    static FlatSet<Key> s_Seen;
    static std::uint64_t s_Generation = 0;
    std::lock_guard<std::mutex> lock(s_Mutex);
    const std::uint64_t generation = PhysicsWorldService::GetWorldGeneration();
    if (generation != s_Generation)
    {
        s_Seen.Clear();
        s_Generation = generation;
    }
    return s_Seen.Insert(key);
}

// True when the entity's body is kinematic, read from the KinematicBody tag, the same signal the physics step
// moves by. A kinematic body follows its Transform, so a script velocity on it is ignored. The first ignored
// call for an entity in a physics world logs a warning with the fix; later calls are silent.
bool IgnoresScriptVelocity(const ECS::World& world, ECS::EntityHandle entity)
{
    if (!world.HasComponent<Components::KinematicBody>(entity))
        return false;
    if (IsFirstInPhysicsWorld(entity))
        Logger::Log::Warning("[PhysicsECS] Entity {} has a kinematic body, which follows its Transform, so the "
                             "script velocity is ignored. Move the Transform instead.",
                             entity.ToString());
    return true;
}

// Why SetCharacterPosition refuses a call in play mode. Each is a mistake in the game's call.
enum class MoveRefusal : std::uint8_t
{
    NoController,
    NoTransform,
    PhysicsBody,
    Parent,
    PositionOutOfRange,
};

// What is wrong with a refused move, and the fix.
const char* MoveRefusalText(MoveRefusal refusal)
{
    switch (refusal)
    {
    case MoveRefusal::NoController:
        return "it has no CharacterController. Add a CharacterController, or move the entity through its Transform.";
    case MoveRefusal::NoTransform:
        return "it has no Transform. Add a Transform to the entity.";
    case MoveRefusal::PhysicsBody:
        return "it also has a PhysicsBody, which owns its pose. Remove the PhysicsBody from the character.";
    case MoveRefusal::Parent:
        return "it has a Parent, and a character under a parent is not supported. Move the character to the "
               "scene root.";
    case MoveRefusal::PositionOutOfRange:
        return "the position is NaN, infinite or more than about 2.2e12 m from the world origin on an axis. Give a "
               "position inside that range.";
    }
    return "";
}

// The reason SetCharacterPosition refuses to move the entity to `position`, or none when the move can run.
// A character with a Parent is refused: the character controller supports scene-root characters only.
std::optional<MoveRefusal> FindMoveRefusal(const ECS::World& world, ECS::EntityHandle entity,
                                           const Mathematics::WorldPosition& position)
{
    if (!world.HasComponent<Components::CharacterController>(entity))
        return MoveRefusal::NoController;
    if (!world.HasComponent<Components::Transform>(entity) || !world.HasComponent<Components::WorldTransform>(entity))
        return MoveRefusal::NoTransform;
    if (world.HasComponent<Components::PhysicsBody>(entity))
        return MoveRefusal::PhysicsBody;
    if (world.HasComponent<Components::Parent>(entity))
        return MoveRefusal::Parent;
    if (!position.IsInSectorRange())
        return MoveRefusal::PositionOutOfRange;
    return std::nullopt;
}

// The query of a ray from origin along direction, or false for the inputs TryNormalizeRayCast refuses.
bool MakeRayQuery(Mathematics::WorldPosition origin, Mathematics::Vector3 direction, float maxDistance,
                  std::uint32_t layerMask, bool ignoreTriggers, Physics::RayCastQuery& outQuery)
{
    Mathematics::Vector3 unitDirection;
    if (!Mathematics::TryNormalizeRayCast(origin, direction, maxDistance, unitDirection))
        return false;
    outQuery.origin = origin;
    outQuery.direction = unitDirection;
    outQuery.maxDistance = maxDistance;
    outQuery.filter.layerMask = layerMask;
    outQuery.filter.ignoreSensors = ignoreTriggers;
    return true;
}

RayHit ToScript(const Physics::RayCastResult& result)
{
    RayHit hit;
    // PhysicsECS stores the body's entity as its handle's Bits() in user data.
    hit.entity = ECS::EntityHandle::FromBits(result.userData);
    hit.point = result.hitPoint;
    hit.normal = result.hitNormal;
    hit.distance = result.distance;
    return hit;
}

// The entity of an overlapping body: PhysicsECS stores the body's entity as its handle's Bits() in user data.
ECS::EntityHandle ToScript(const Physics::OverlapResult& result)
{
    return ECS::EntityHandle::FromBits(result.userData);
}

ContactEvent ToScript(const EntityContactEvent& e)
{
    ContactEvent result;
    result.self = e.self;
    result.other = e.other;
    result.point = e.point;
    result.normal = e.normal;
    return result;
}

TriggerEvent ToScript(const EntityTriggerEvent& e)
{
    TriggerEvent result;
    result.self = e.self;
    result.other = e.other;
    result.selfIsTrigger = e.selfIsTrigger;
    return result;
}

// The native subscription's callbacks for a script callback: each event converted to the script
// payload, and the callback's Ended when the subscription ends.
template <class Native, class Payload>
GameEngine::Function<void(const Native&)> Relay(ScriptCallback<Payload> callback)
{
    return [callback](const Native& e)
    {
        const Payload payload = ToScript(e);
        callback.Invoke(&payload, callback.User);
    };
}

template <class Payload>
PhysicsEntityEventCallbacks::EndedCallback EndedRelay(ScriptCallback<Payload> callback)
{
    if (callback.Ended == nullptr)
        return {};
    return [callback]
    { callback.Ended(callback.User); };
}

} // namespace

bool RayCast(Physics::PhysicsWorld& physics, Mathematics::WorldPosition origin, Mathematics::Vector3 direction,
             RayHit& hit, float maxDistance, std::uint32_t layerMask, bool ignoreTriggers)
{
    hit = RayHit{};
    Physics::RayCastQuery query;
    if (!MakeRayQuery(origin, direction, maxDistance, layerMask, ignoreTriggers, query))
        return false;
    Physics::RayCastResult result;
    if (!physics.RayCast(query, result))
        return false;
    hit = ToScript(result);
    return true;
}

std::int32_t RayCastAll(Physics::PhysicsWorld& physics, Mathematics::WorldPosition origin,
                        Mathematics::Vector3 direction, std::span<RayHit> hits, float maxDistance, std::uint32_t layerMask, bool ignoreTriggers)
{
    Physics::RayCastQuery query;
    if (!MakeRayQuery(origin, direction, maxDistance, layerMask, ignoreTriggers, query))
        return 0;
    std::vector<Physics::RayCastResult>& results = ScriptResultScratch<Physics::RayCastResult>();
    physics.RayCastAll(query, results, std::numeric_limits<std::uint32_t>::max());
    return WriteScriptResults(results, hits, [](const Physics::RayCastResult& result) { return ToScript(result); });
}

std::int32_t BoxOverlap(Physics::PhysicsWorld& physics, Mathematics::WorldPosition center,
                        Mathematics::Vector3 halfExtents, Mathematics::Quaternion rotation,
                        std::span<ECS::EntityHandle> bodies, std::uint32_t layerMask, bool ignoreTriggers)
{
    Physics::BoxOverlapQuery query;
    query.center = center;
    query.halfExtents = halfExtents;
    query.rotation = rotation;
    query.filter.layerMask = layerMask;
    query.filter.ignoreSensors = ignoreTriggers;
    std::vector<Physics::OverlapResult>& results = ScriptResultScratch<Physics::OverlapResult>();
    physics.BoxOverlap(query, results, std::numeric_limits<std::uint32_t>::max());
    return WriteScriptResults(results, bodies, [](const Physics::OverlapResult& result) { return ToScript(result); });
}

Mathematics::Vector3 GetLinearVelocity(ECS::World& world, ECS::EntityHandle entity)
{
    const BodyRef body = FindBody(world, entity);
    return body.World != nullptr ? body.World->GetLinearVelocity(body.Body) : Mathematics::Vector3(0.0f, 0.0f, 0.0f);
}

void SetLinearVelocity(ECS::World& world, ECS::EntityHandle entity, Mathematics::Vector3 velocity)
{
    if (const BodyRef body = FindBody(world, entity); body.World != nullptr && !IgnoresScriptVelocity(world, entity))
        body.World->SetLinearVelocity(body.Body, velocity);
}

Mathematics::Vector3 GetAngularVelocity(ECS::World& world, ECS::EntityHandle entity)
{
    const BodyRef body = FindBody(world, entity);
    return body.World != nullptr ? body.World->GetAngularVelocity(body.Body) : Mathematics::Vector3(0.0f, 0.0f, 0.0f);
}

void SetAngularVelocity(ECS::World& world, ECS::EntityHandle entity, Mathematics::Vector3 velocity)
{
    if (const BodyRef body = FindBody(world, entity); body.World != nullptr && !IgnoresScriptVelocity(world, entity))
        body.World->SetAngularVelocity(body.Body, velocity);
}

void AddImpulse(ECS::World& world, ECS::EntityHandle entity, Mathematics::Vector3 impulse)
{
    if (const BodyRef body = FindBody(world, entity); body.World != nullptr)
        body.World->AddImpulse(body.Body, impulse);
}

void AddImpulseAtPosition(ECS::World& world, ECS::EntityHandle entity, Mathematics::Vector3 impulse,
                          Mathematics::WorldPosition position)
{
    if (const BodyRef body = FindBody(world, entity); body.World != nullptr)
        body.World->AddImpulseAtPosition(body.Body, impulse, position);
}

Mathematics::Vector3 GetDesiredVelocity(ECS::World& world, ECS::EntityHandle entity)
{
    const Components::CharacterController* controller = world.GetComponent<Components::CharacterController>(entity);
    if (controller == nullptr)
        return Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    return Mathematics::Vector3(controller->desiredVelocityX, controller->desiredVelocityY, controller->desiredVelocityZ);
}

void SetDesiredVelocity(ECS::World& world, ECS::EntityHandle entity, Mathematics::Vector3 velocity)
{
    Components::CharacterController* controller = world.GetComponentForWrite<Components::CharacterController>(entity);
    if (controller == nullptr)
        return;
    controller->desiredVelocityX = velocity.x;
    controller->desiredVelocityY = velocity.y;
    controller->desiredVelocityZ = velocity.z;
}

Mathematics::Vector3 GetGroundVelocity(ECS::World& world, ECS::EntityHandle entity)
{
    const Physics::PhysicsWorld* physics = PhysicsWorldService::TryGet();
    const auto* controller = world.GetComponent<Components::CharacterController>(entity);
    if (physics == nullptr || controller == nullptr)
        return Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    return physics->GetCharacterGroundVelocity(controller->character);
}

bool IsGrounded(ECS::World& world, ECS::EntityHandle entity)
{
    const Components::CharacterController* controller = world.GetComponent<Components::CharacterController>(entity);
    return controller != nullptr && controller->grounded;
}

bool SetCharacterPosition(ECS::World& world, ECS::EntityHandle entity, Mathematics::WorldPosition position)
{
    Physics::PhysicsWorld* physics = PhysicsWorldService::TryGet();
    if (physics == nullptr)
        return false;
    if (const std::optional<MoveRefusal> refusal = FindMoveRefusal(world, entity, position))
    {
        if (IsFirstInPhysicsWorld(std::pair{entity, *refusal}))
            Logger::Log::Warning("[PhysicsECS] SetCharacterPosition does not move entity {}: {}", entity.ToString(),
                                 MoveRefusalText(*refusal));
        return false;
    }

    Components::CharacterController& controller = *world.GetComponentForWrite<Components::CharacterController>(entity);
    Components::Transform& transform = *world.GetComponentForWrite<Components::Transform>(entity);
    Components::WorldTransform& worldTransform = *world.GetComponentForWrite<Components::WorldTransform>(entity);
    // A live character moves also when its controller waits to be made again (an Inspector edit in play): the
    // controller system makes the new character at the live character's pose.
    if (!physics->IsCharacterValid(controller.character))
    {
        // No live character: the controller system makes it at the WorldTransform.
        transform.Position = position;
        worldTransform.Position = position;
        Components::BumpWorldTransform(world, entity, worldTransform);
        return true;
    }

    physics->SetCharacterPosition(controller.character, position);
    physics->SetCharacterLinearVelocity(controller.character, Mathematics::Vector3(0.0f, 0.0f, 0.0f));
    WriteCharacterGround(*physics, controller);
    world.WriteAndMarkIfDifferent(entity, &Components::StandsOn::Ground, FindCharacterGround(*physics, controller));
    const Physics::Transform pose = physics->GetCharacterTransform(controller.character);
    WritePhysicsPose(world, entity, pose, nullptr, 1.0f, transform, worldTransform,
                     controller.WritebackRecord, /*parent=*/nullptr);
    // The move is a jump: a frame with no step draws the new place, not a blend from the old one.
    controller.PreviousPhysicsTransform = pose;
    controller.HasPreviousPhysicsTransform = true;
    return true;
}

SubscriptionId SubscribeContactBegin(ECS::EntityHandle scope, ScriptCallback<ContactEvent> callback)
{
    return PhysicsEntityEventCallbacks::SubscribeContactBegin(scope, Relay<EntityContactEvent>(callback), EndedRelay(callback));
}

void UnsubscribeContactBegin(SubscriptionId subscription)
{
    PhysicsEntityEventCallbacks::Unsubscribe(subscription);
}

SubscriptionId SubscribeContactEnd(ECS::EntityHandle scope, ScriptCallback<ContactEvent> callback)
{
    return PhysicsEntityEventCallbacks::SubscribeContactEnd(scope, Relay<EntityContactEvent>(callback), EndedRelay(callback));
}

void UnsubscribeContactEnd(SubscriptionId subscription)
{
    PhysicsEntityEventCallbacks::Unsubscribe(subscription);
}

SubscriptionId SubscribeTriggerEnter(ECS::EntityHandle scope, ScriptCallback<TriggerEvent> callback)
{
    return PhysicsEntityEventCallbacks::SubscribeTriggerEnter(scope, Relay<EntityTriggerEvent>(callback), EndedRelay(callback));
}

void UnsubscribeTriggerEnter(SubscriptionId subscription)
{
    PhysicsEntityEventCallbacks::Unsubscribe(subscription);
}

SubscriptionId SubscribeTriggerExit(ECS::EntityHandle scope, ScriptCallback<TriggerEvent> callback)
{
    return PhysicsEntityEventCallbacks::SubscribeTriggerExit(scope, Relay<EntityTriggerEvent>(callback), EndedRelay(callback));
}

void UnsubscribeTriggerExit(SubscriptionId subscription)
{
    PhysicsEntityEventCallbacks::Unsubscribe(subscription);
}

} // namespace GameEngine::PhysicsECS::Script
