#include "ECSModules/Audio/Systems/AudioListenerSystem.h"

#include "Audio/AudioSystem.h"
#include "Components/Audio/AudioListener.h"
#include "Components/Transform.h"
#include "ECS/Query.h"
#include "ECS/World.h"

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

void AudioListenerSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    if (!m_Audio || !m_Audio->IsInitialized())
        return;

    auto q = world.Query<ECS::Read<AudioListener>, ECS::Optional<WorldTransform>,
                         ECS::Optional<Components::Transform>>();
    q.Each([this](ECS::EntityHandle /*e*/, const AudioListener& listener, const WorldTransform* wt,
                  const Components::Transform* local)
           {
               // A WorldTransform that holds no pose yet would place the listener at the
               // origin for a frame; it keeps its previous state instead.
               if (wt && !wt->HoldsPose(local != nullptr))
                   return;
               Audio::ListenerState s{};
               if (wt)
               {
                   FillListenerStateFromWorldTransform(*wt, s);
               }

               m_Audio->SetListener(static_cast<Audio::AudioWorldId>(listener.worldId),
                                    static_cast<uint32>(listener.listenerIndex),
                                    s);
           });
}

} } // namespace GameEngine::Engine::Audio



