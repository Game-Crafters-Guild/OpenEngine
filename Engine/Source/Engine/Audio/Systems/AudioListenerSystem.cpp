#include "ECSModules/Audio/Systems/AudioListenerSystem.h"

#include "Audio/AudioSystem.h"
#include "Components/Audio/AudioListener.h"
#include "Components/HierarchyQueries.h"
#include "Components/OneOfMany.h"
#include "Components/Rendering/Camera.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Types/InlineVector.h"

#include <algorithm>

namespace GameEngine { namespace Engine::Audio {
using namespace ::GameEngine::Audio;

using GameEngine::Components::AudioListener;
using GameEngine::Components::WorldTransform;

void FillListenerStateFromWorldTransform(const WorldTransform& wt, Audio::ListenerState& out)
{
    out.Position = wt.GetPosition();
    out.Up = Mathematics::Vector3(wt.Basis[1]);
    // Local +Z is forward (left-handed), so stereo front matches the camera look.
    out.Forward = Mathematics::Vector3(wt.Basis[2]);
}

namespace
{

// The entity whose AudioListener gives the pose of the listener `Index`.
struct HeardListener
{
    uint8 Index = 0;
    ECS::EntityHandle Entity{};
};
using HeardListeners = InlineVector<HeardListener, 4>; // the mixer has four listeners

// The sound follows the picture: the listener on the camera that draws goes first, then the scene's order.
HeardListeners FindHeardListeners(ECS::World& world)
{
    const ECS::EntityHandle camera = Components::FindOneOfMany<Components::Camera>(world).Entity();
    HeardListeners heard;
    world.Query<ECS::Read<AudioListener>>().Each(
        [&world, &heard, camera](ECS::EntityHandle entity, const AudioListener& listener)
        {
            const auto known = std::find_if(heard.begin(), heard.end(), [&listener](const HeardListener& other)
                                            { return other.Index == listener.listenerIndex; });
            if (known == heard.end())
                heard.PushBack({listener.listenerIndex, entity});
            else if (known->Entity != camera &&
                     (entity == camera || Components::PrecedesInHierarchy(world, entity, known->Entity)))
                known->Entity = entity;
        });
    return heard;
}

} // namespace

void AudioListenerSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    if (!m_Audio || !m_Audio->IsInitialized())
        return;

    for (const HeardListener& heard : FindHeardListeners(world))
    {
        const WorldTransform* const pose = world.GetComponent<WorldTransform>(heard.Entity);
        // A WorldTransform that holds no pose yet would place the listener at the
        // origin for a frame; it keeps its previous state instead.
        if (pose && !pose->HoldsPose(world.HasComponent<Components::Transform>(heard.Entity)))
            continue;
        Audio::ListenerState state{};
        if (pose)
            FillListenerStateFromWorldTransform(*pose, state);
        const AudioListener& listener = *world.GetComponent<AudioListener>(heard.Entity);
        m_Audio->SetListener(static_cast<Audio::AudioWorldId>(listener.worldId), heard.Index, state);
    }
}

} } // namespace GameEngine::Engine::Audio



