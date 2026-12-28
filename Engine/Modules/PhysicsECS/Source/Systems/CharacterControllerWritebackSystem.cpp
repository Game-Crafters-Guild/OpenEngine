#include "PhysicsECS/Systems/CharacterControllerWritebackSystem.h"

#include "PhysicsPoseWriteback.h"

#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/PhysicsWorldService.h"

#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"

#include <cstddef>

namespace GameEngine::PhysicsECS
{
namespace
{
// The columns one chunk's writeback changed, and how many character poses it composed.
struct ChunkWriteback
{
    bool ControllerChanged = false;
    bool TransformChanged = false;
    bool WorldTransformChanged = false;
    uint32 Composed = 0;
};

// Writes the pose of each live character of one chunk where a value changes; PhysicsStepSystem writes the ground
// state in each step. The rows are written under read bindings; the caller's batch stamps grant the writes.
ChunkWriteback WriteBackChunk(ECS::World& world, Physics::PhysicsWorld& physics, float32 alpha,
                              UniquePtr<ParentWorldCache>& resolvedParents,
                              const ECS::EntityHandle* entities, const GameEngine::Components::Transform* transforms,
                              const GameEngine::Components::WorldTransform* worldTransforms,
                              const GameEngine::Components::CharacterController* controllers,
                              const GameEngine::Components::Parent* parents, std::size_t count)
{
    ChunkWriteback chunk;
    for (std::size_t index = 0u; index < count; ++index)
    {
        auto& controller = const_cast<GameEngine::Components::CharacterController&>(controllers[index]);
        if (!controller.initialized || !physics.IsCharacterValid(controller.character))
            continue;

        // Blend from the pose before the last step, as the rigid bodies do.
        const Physics::Transform* interpolateFrom =
            (controller.HasPreviousPhysicsTransform && alpha < 1.0f) ? &controller.PreviousPhysicsTransform : nullptr;
        const GameEngine::Components::Parent* parent = (parents != nullptr) ? &parents[index] : nullptr;
        ParentResolutionContext resolutionContext{};
        if (parent != nullptr)
        {
            if (!resolvedParents)
                resolvedParents = MakeUnique<ParentWorldCache>();
            resolutionContext.Cache = resolvedParents.get();
            resolutionContext.Physics = &physics;
            resolutionContext.IsDynamicPhysicsEntity = true;
        }
        const PhysicsPoseWrite write =
            WritePhysicsPose(world, entities[index], physics.GetCharacterTransform(controller.character),
                             interpolateFrom, alpha,
                             const_cast<GameEngine::Components::Transform&>(transforms[index]),
                             const_cast<GameEngine::Components::WorldTransform&>(worldTransforms[index]),
                             controller.WritebackRecord, parent, (parent != nullptr) ? &resolutionContext : nullptr);
        if (write.Composed)
            ++chunk.Composed;
        chunk.ControllerChanged |= write.Composed;
        chunk.TransformChanged |= write.TransformWritten;
        chunk.WorldTransformChanged |= write.WorldTransformWritten;
    }
    return chunk;
}
} // namespace

CharacterControllerWritebackSystem::CharacterControllerWritebackSystem() = default;
CharacterControllerWritebackSystem::~CharacterControllerWritebackSystem() = default;

// Writes a component only where a value changes, and marks each chunk once for each column it changed. A chunk of
// characters that stand still marks nothing.
void CharacterControllerWritebackSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    auto* physics = PhysicsWorldService::TryGet();
    if (!physics)
        return;

    // Headless hosts publish unblended current-step poses so server transforms are never one tick stale.
    const float32 alpha = world.IsHeadless() ? 1.0f : world.GetSimulationClock().GetAlpha();

    m_ControllerChunks.clear();
    m_TransformChunks.clear();
    m_WorldTransformChunks.clear();
    if (m_ResolvedParents)
        m_ResolvedParents->Clear();
    uint32 composed = 0;
    world.Query<ECS::Read<GameEngine::Components::Transform>,
                ECS::Read<GameEngine::Components::WorldTransform>,
                ECS::Read<GameEngine::Components::CharacterController>,
                ECS::Optional<GameEngine::Components::Parent>>()
        .BatchEach([this, &world, physics, alpha, &composed](
                       const ECS::EntityHandle* entities,
                       const GameEngine::Components::Transform* transforms,
                       const GameEngine::Components::WorldTransform* worldTransforms,
                       const GameEngine::Components::CharacterController* controllers,
                       const GameEngine::Components::Parent* parents,
                       std::size_t count)
                   {
                       const ChunkWriteback chunk =
                           WriteBackChunk(world, *physics, alpha, m_ResolvedParents, entities, transforms,
                                          worldTransforms, controllers, parents, count);
                       composed += chunk.Composed;
                       // Any row of a chunk stands for the chunk in the batch stamps.
                       if (chunk.ControllerChanged)
                           m_ControllerChunks.push_back(entities[0]);
                       if (chunk.TransformChanged)
                           m_TransformChunks.push_back(entities[0]);
                       if (chunk.WorldTransformChanged)
                           m_WorldTransformChunks.push_back(entities[0]);
                   });
    world.StampComponentWriteBatch(m_ControllerChunks.data(), m_ControllerChunks.size(),
                                   ECS::GetComponentTypeId<GameEngine::Components::CharacterController>());
    world.StampComponentWriteBatch(m_TransformChunks.data(), m_TransformChunks.size(),
                                   ECS::GetComponentTypeId<GameEngine::Components::Transform>());
    world.StampComponentWriteBatch(m_WorldTransformChunks.data(), m_WorldTransformChunks.size(),
                                   ECS::GetComponentTypeId<GameEngine::Components::WorldTransform>());
    PhysicsWorldService::SetLastCharactersComposed(composed);
}
} // namespace GameEngine::PhysicsECS
