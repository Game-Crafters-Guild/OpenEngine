#pragma once

#include <gtest/gtest.h>

#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Components/SphereColliderShape.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Systems/PhysicsInitSystem.h"

// Runs the physics service for its lifetime and builds live dynamic bodies in a World. The service stops on
// destruction, also when an ASSERT leaves the test early.
class ScopedTestPhysics
{
  public:
    ScopedTestPhysics()
    {
        using GameEngine::PhysicsECS::PhysicsWorldService;
        if (PhysicsWorldService::IsInitialized())
            PhysicsWorldService::Shutdown();
        GameEngine::Physics::PhysicsWorldSettings settings{};
        settings.numThreads = 1;
        settings.maxBodies = 64;
        settings.maxBodyPairs = 64;
        settings.maxContactConstraints = 64;
        settings.tempAllocatorBytes = 4u * 1024u * 1024u;
        PhysicsWorldService::Initialize(settings, nullptr);
    }

    ~ScopedTestPhysics()
    {
        using GameEngine::PhysicsECS::PhysicsWorldService;
        if (PhysicsWorldService::IsInitialized())
            PhysicsWorldService::Shutdown();
    }

    ScopedTestPhysics(const ScopedTestPhysics&) = delete;
    ScopedTestPhysics& operator=(const ScopedTestPhysics&) = delete;

    // A dynamic sphere at `position` in `world`, with its body built.
    GameEngine::ECS::EntityHandle CreateDynamicSphere(GameEngine::ECS::World& world,
                                                      const GameEngine::Mathematics::WorldPosition& position)
    {
        using namespace GameEngine::Components;
        const Transform transform =
            Transform::FromTRS(position, GameEngine::Mathematics::Quaternion(1.0f, 0.0f, 0.0f, 0.0f),
                               GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f));
        const GameEngine::ECS::EntityHandle entity = world.Create().GetHandle();
        world.AddComponentImmediate(entity, transform);
        WorldTransform worldTransform{};
        worldTransform.Position = transform.Position;
        worldTransform.Basis = transform.Basis;
        world.AddComponentImmediate(entity, worldTransform);
        world.AddComponentImmediate(entity, PhysicsCollider{});
        SphereColliderShape sphere{};
        sphere.radius = 0.5f;
        world.AddComponentImmediate(entity, sphere);
        PhysicsBody body{};
        body.motionType = GameEngine::Physics::MotionType::Dynamic;
        world.AddComponentImmediate(entity, body);
        m_Init.Update(world, 1.0f / 60.0f);
        return entity;
    }

    // The pose of the live body of `entity`, as the physics world holds it. A test failure when there is no body.
    static GameEngine::Physics::Transform BodyPose(GameEngine::ECS::World& world, GameEngine::ECS::EntityHandle entity)
    {
        const auto* body = world.GetComponent<GameEngine::Components::PhysicsBody>(entity);
        GameEngine::Physics::PhysicsWorld* physics = GameEngine::PhysicsECS::PhysicsWorldService::TryGet();
        if (!body || !body->initialized || !physics || !physics->IsBodyValid(body->body))
        {
            ADD_FAILURE() << "the entity has no live physics body";
            return {};
        }
        return physics->GetBodyTransform(body->body);
    }

  private:
    GameEngine::PhysicsECS::PhysicsInitSystem m_Init;
};
