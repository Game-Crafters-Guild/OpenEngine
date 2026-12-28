#include "ECSModules/Rendering/Systems/CharacterGraphParamSystem.h"

#include "Animation/AnimationGraph/AnimationGraphPlayer.h"
#include "Animation/AnimationGraph/AnimationGraphStore.h"
#include "Components/Animation/Animator.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "Types/StringId.h"

#include <cmath>

namespace GameEngine { namespace Engine::Renderer {

namespace
{
using ::GameEngine::Animation::AnimationGraphPlayer;
using Components::Animator;
using Components::AnimatorGraphParamKind;
using Components::AnimatorGraphParamWrite;

const StringId kSpeedId = HashStringId("Speed");
const StringId kGroundedId = HashStringId("Grounded");

const AnimatorGraphParamWrite* FindPending(const Animator& animator, StringId id)
{
    for (uint32 i = 0; i < animator.pendingGraphParamCount; ++i)
        if (animator.pendingGraphParams[i].id == id)
            return &animator.pendingGraphParams[i];
    return nullptr;
}

// True when the graph already holds `value` for `id`: a push not yet consumed wins over the player's value.
bool HoldsFloat(const Animator& animator, const AnimationGraphPlayer* player, StringId id, float32 value)
{
    if (const AnimatorGraphParamWrite* pending = FindPending(animator, id))
        return pending->kind == AnimatorGraphParamKind::Float && pending->floatValue == value;
    float held = 0.0f;
    return player && player->TryGetFloat(id, held) && held == value;
}

bool HoldsBool(const Animator& animator, const AnimationGraphPlayer* player, StringId id, bool value)
{
    if (const AnimatorGraphParamWrite* pending = FindPending(animator, id))
        return pending->kind == AnimatorGraphParamKind::Bool && (pending->boolValue != 0) == value;
    bool held = false;
    return player && player->TryGetBool(id, held) && held == value;
}

// The player that evaluates the animator's next graph frame. Null while a graph swap by PlayGraph is pending: the
// graph system then makes a new player with its authored defaults before it applies the pushes.
const AnimationGraphPlayer* NextPlayer(const ::GameEngine::Animation::AnimationGraphStore& graphs,
                                       const Animator& animator)
{
    const GUID requested = animator.graphGuid.ToGuid();
    if (!requested.IsNull() && requested != animator.graphInstanceGuid)
        return nullptr;
    return animator.graphRuntimeId ? graphs.Get(animator.graphRuntimeId) : nullptr;
}

// Pushes Speed and Grounded of each graph character of one chunk that its graph does not hold. Returns true when it
// wrote a row. The rows are written under a read binding; the caller's batch stamp grants a changed chunk.
bool PushChunkParams(const Components::CharacterController* characters, const Animator* animators, std::size_t count)
{
    const auto& graphs = ::GameEngine::Animation::AnimationGraphStore::Instance();
    bool wrote = false;
    for (std::size_t i = 0; i < count; ++i)
    {
        const Animator& animator = animators[i];
        if (!animator.active || animator.source != Components::AnimatorPlaybackSource::Graph)
            continue;
        const AnimationGraphPlayer* player = NextPlayer(graphs, animator);
        const float32 wish = std::hypot(characters[i].desiredVelocityX, characters[i].desiredVelocityZ);
        const float32 speed = std::isfinite(wish) ? wish : 0.0f;
        const bool grounded = characters[i].grounded;
        auto& written = const_cast<Animator&>(animator);
        if (!HoldsFloat(animator, player, kSpeedId, speed))
        {
            written.SetFloat(kSpeedId, speed);
            wrote = true;
        }
        if (!HoldsBool(animator, player, kGroundedId, grounded))
        {
            written.SetBool(kGroundedId, grounded);
            wrote = true;
        }
    }
    return wrote;
}
} // namespace

void CharacterGraphParamSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    m_WrittenChunks.clear();
    world.Query<ECS::Read<Components::CharacterController>, ECS::Read<Animator>>().BatchEach(
        [this](const ECS::EntityHandle* entities, const Components::CharacterController* characters,
               const Animator* animators, std::size_t count) {
            if (PushChunkParams(characters, animators, count))
                m_WrittenChunks.push_back(entities[0]); // Any row stands for the chunk in the stamp.
        });
    world.StampComponentWriteBatch(m_WrittenChunks.data(), m_WrittenChunks.size(),
                                   ECS::GetComponentTypeId<Animator>());
}

} } // namespace GameEngine::Engine::Renderer
