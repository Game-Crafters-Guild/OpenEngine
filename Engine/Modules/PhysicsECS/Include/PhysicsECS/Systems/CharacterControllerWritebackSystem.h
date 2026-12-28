#pragma once

#include "ECS/Entity.h"
#include "ECS/Systems.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::PhysicsECS
{
struct ParentWorldCache;

// Copies character pose back onto the entity (ground state is refreshed per fixed step in PhysicsStepSystem).
class CharacterControllerWritebackSystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    CharacterControllerWritebackSystem();
    ~CharacterControllerWritebackSystem() override;
    CharacterControllerWritebackSystem(const CharacterControllerWritebackSystem&) = delete;
    CharacterControllerWritebackSystem& operator=(const CharacterControllerWritebackSystem&) = delete;

    const char* GetName() const override { return "CharacterControllerWritebackSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    // One row of each chunk whose column this run changed, for each component; kept to reuse their storage.
    std::vector<ECS::EntityHandle> m_ControllerChunks;
    std::vector<ECS::EntityHandle> m_TransformChunks;
    std::vector<ECS::EntityHandle> m_WorldTransformChunks;
    UniquePtr<ParentWorldCache> m_ResolvedParents;
};

} // namespace GameEngine::PhysicsECS
