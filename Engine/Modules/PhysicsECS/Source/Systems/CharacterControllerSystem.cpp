#include "PhysicsECS/Systems/CharacterControllerSystem.h"

#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"

#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "Logger/Logger.h"

#include <cmath>

namespace GameEngine::PhysicsECS
{
namespace
{
// The CharacterController of `entity` for a write: marks its column changed. Called only where a value changes.
GameEngine::Components::CharacterController& ControllerForWrite(ECS::World& world, ECS::EntityHandle entity)
{
    return *world.GetComponentForWrite<GameEngine::Components::CharacterController>(entity);
}
} // namespace

void SyncCharacterControllers(ECS::World& world, Physics::PhysicsWorld& physicsWorld, bool recreateExistingOnly)
{
    // The controller is read; each change goes through ControllerForWrite, so a character with no rebuild is
    // not marked changed.
    world.Query<ECS::Read<GameEngine::Components::CharacterController>,
                ECS::Read<GameEngine::Components::WorldTransform>>()
        .Each([&world, &physicsWorld, recreateExistingOnly](
                  ECS::EntityHandle entity,
                  const GameEngine::Components::CharacterController& controller,
                  const GameEngine::Components::WorldTransform& worldTransform)
              {
                  if (world.GetComponent<GameEngine::Components::PhysicsBody>(entity) != nullptr)
                  {
                      if (controller.character.IsValid())
                      {
                          physicsWorld.DestroyCharacter(controller.character);
                          GameEngine::Components::ClearCharacterControllerRuntimeState(ControllerForWrite(world, entity));
                      }
                      if (!controller.refusedBecausePhysicsBody)
                      {
                          Logger::Log::Error(
                              "[Physics] CharacterController refused: entity also has PhysicsBody (one motor per entity)");
                          ControllerForWrite(world, entity).refusedBecausePhysicsBody = true;
                      }
                      return;
                  }
                  if (controller.refusedBecausePhysicsBody)
                      ControllerForWrite(world, entity).refusedBecausePhysicsBody = false;

                  const bool hasLiveCharacter = physicsWorld.IsCharacterValid(controller.character);
                  if (recreateExistingOnly && !hasLiveCharacter)
                      return;
                  const bool needsCreate =
                      !controller.initialized || !hasLiveCharacter || controller.motor != controller.createdMotor;
                  if (!needsCreate)
                      return;

                  GameEngine::Components::CharacterController& created = ControllerForWrite(world, entity);
                  Physics::CharacterSettings desc{};
                  // A live character is made again at its physics pose. A script can have written the Transform, and
                  // outside a step both transforms hold the drawn pose.
                  if (hasLiveCharacter)
                  {
                      const Physics::Transform physicsPose = physicsWorld.GetCharacterTransform(controller.character);
                      desc.position = physicsPose.position;
                      desc.rotation = physicsPose.rotation;
                  }
                  else
                  {
                      if (world.GetComponent<GameEngine::Components::Transform>(entity) != nullptr)
                      {
                          desc.position = GameEngine::Components::ComputeWorldPose(world, entity).Position;
                          desc.rotation = GameEngine::Components::ComputeChainRotation(world, entity).Normalized();
                      }
                      else
                      {
                          GameEngine::Components::Transform pose{};
                          pose.Basis = worldTransform.Basis;
                          desc.position = worldTransform.Position;
                          desc.rotation = pose.GetRotation().Normalized();
                      }
                  }

                  if (controller.character.IsValid())
                  {
                      physicsWorld.DestroyCharacter(controller.character);
                      created.character = {};
                  }

                  desc.motor = controller.motor;
                  desc.radius = controller.radius;
                  desc.height = controller.height;
                  desc.maxSlopeAngleDegrees = controller.maxSlopeAngleDegrees;
                  desc.maxStepHeight = controller.maxStepHeight;
                  desc.skinWidth = controller.skinWidth;
                  desc.mass = controller.mass;
                  desc.gravityScale = controller.gravityScale;
                  desc.layer = (controller.motor == Physics::CharacterMotor::Dynamic)
                                   ? Physics::Layers::Dynamic
                                   : Physics::Layers::Kinematic;
                  desc.userData = entity.Bits();

                  created.character = physicsWorld.CreateCharacter(desc);
                  created.initialized = created.character.IsValid();
                  created.createdMotor = created.motor;
                  // A new character has no step yet, so it is drawn at its own pose.
                  created.HasPreviousPhysicsTransform = false;
              });
}

void CharacterControllerSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    auto* pw = PhysicsWorldService::TryGet();
    if (!pw)
        return;

    SyncCharacterControllers(world, *pw, /*recreateExistingOnly=*/false);

    // An update outside a clock step is a frame of one step.
    const ECS::SimulationClock& clock = world.GetSimulationClock();
    const uint32 stepInFrame = clock.GetStepInFrame();
    const bool lastStepOfFrame = stepInFrame == 0u || stepInFrame >= clock.GetStepsThisFrame();

    // A character with no new input is not marked changed.
    world.Query<ECS::Read<GameEngine::Components::CharacterController>>()
        .Each([&world, pw, lastStepOfFrame](
                  ECS::EntityHandle entity,
                  const GameEngine::Components::CharacterController& cc)
              {
                  if (!cc.initialized || !pw->IsCharacterValid(cc.character))
                      return;

                  Physics::Vector3 vel = pw->GetCharacterLinearVelocity(cc.character);
                  if (cc.hasAnimationDisplacement)
                  {
                      // The time of the frames that gave the travel is not the time of this frame's steps, so
                      // the travel is divided by its own seconds.
                      const float32 seconds = cc.animationDisplacementSeconds;
                      const bool hasVelocity = seconds > 0.0f && std::isfinite(cc.animationDisplacementX) &&
                                               std::isfinite(cc.animationDisplacementZ);
                      vel.x = hasVelocity ? cc.animationDisplacementX / seconds : 0.0f;
                      vel.z = hasVelocity ? cc.animationDisplacementZ / seconds : 0.0f;
                      if (lastStepOfFrame)
                          GameEngine::Components::ClearAnimationDisplacement(ControllerForWrite(world, entity));
                  }
                  else
                  {
                      vel.x = cc.desiredVelocityX;
                      vel.z = cc.desiredVelocityZ;
                  }
                  if (cc.desiredVelocityY > 0.0f)
                  {
                      vel.y = cc.desiredVelocityY;
                      ControllerForWrite(world, entity).desiredVelocityY = 0.0f;
                  }
                  pw->SetCharacterLinearVelocity(cc.character, vel);
              });
}

void CharacterControllerSystem::TurnCharactersForStep(ECS::World& world, Physics::PhysicsWorld& physics)
{
    // The step length that PhysicsStepSystem gives the solve.
    const ECS::SimulationClock& clock = world.GetSimulationClock();
    const float32 stepSeconds = static_cast<float32>(clock.GetFixedDeltaSeconds());
    // At the last step of a frame at the step cap the turn keeps no more seconds than the clock keeps: the time the
    // clock drops past the cap takes its turn with it, as the travel drops its rest.
    const bool lastStepAtCap = clock.GetStepInFrame() != 0u && clock.GetStepInFrame() >= clock.GetStepsThisFrame() &&
                               clock.GetStepsThisFrame() >= clock.GetMaxStepsPerFrame();
    const float32 keptSeconds = clock.GetAlpha() * stepSeconds;

    world.Query<ECS::Read<GameEngine::Components::CharacterController>>().Each(
        [&world, &physics, stepSeconds, lastStepAtCap, keptSeconds](ECS::EntityHandle entity,
                                                                    const GameEngine::Components::CharacterController& cc)
        {
            if (!cc.initialized || !physics.IsCharacterValid(cc.character))
                return;
            // Turns that sum to exactly zero leave no seconds to slow the next turn.
            if (cc.animationTurn == 0.0f)
            {
                if (cc.animationTurnSeconds != 0.0f)
                    ControllerForWrite(world, entity).animationTurnSeconds = 0.0f;
                return;
            }
            // Pending seconds of 0 or less take the whole turn, so a turn with no time cannot divide by zero.
            const float32 seconds = cc.animationTurnSeconds;
            const bool takesAll = !(seconds > stepSeconds);
            const float32 turn = takesAll ? cc.animationTurn : cc.animationTurn * (stepSeconds / seconds);
            const Physics::Quaternion aboutUp(std::cos(0.5f * turn), 0.0f, std::sin(0.5f * turn), 0.0f);
            const Physics::Quaternion facing = physics.GetCharacterTransform(cc.character).rotation;
            physics.SetCharacterRotation(cc.character, (facing * aboutUp).Normalized());
            GameEngine::Components::CharacterController& written = ControllerForWrite(world, entity);
            written.animationTurn = takesAll ? 0.0f : written.animationTurn - turn;
            written.animationTurnSeconds = takesAll ? 0.0f : seconds - stepSeconds;
            if (lastStepAtCap && written.animationTurnSeconds > keptSeconds)
            {
                written.animationTurn *= keptSeconds / written.animationTurnSeconds;
                written.animationTurnSeconds = keptSeconds;
            }
        });
}
} // namespace GameEngine::PhysicsECS
