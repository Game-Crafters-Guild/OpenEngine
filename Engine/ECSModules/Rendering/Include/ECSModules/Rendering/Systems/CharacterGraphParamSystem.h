#pragma once

#include "ECS/Entity.h"
#include "ECS/Systems.h"

#include <vector>

namespace GameEngine { namespace Engine::Renderer {

// Stamps Speed (XZ wish length) and Grounded onto Graph-source Animators so
// Evaluate sees them this animation tick. Animation runs before physics
// writeback, so Grounded is the previous Extraction tick's contact flag.
// A value is pushed only when the graph does not hold it: a push not yet applied wins over the player's value (Float
// and Bool are states, not events). A character that stands still writes and marks nothing.
class CharacterGraphParamSystem : public ECS::ISystem
{
public:
    const char* GetName() const override { return "CharacterGraphParams"; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    // One Animator of each chunk this run wrote, kept to reuse their storage.
    std::vector<ECS::EntityHandle> m_WrittenChunks;
};

} } // namespace GameEngine::Engine::Renderer
