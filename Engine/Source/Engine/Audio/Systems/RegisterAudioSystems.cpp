#include "ECSModules/Audio/Systems/RegisterAudioSystems.h"
#include "ECS/SystemScheduling.h"

#include "ECSModules/Audio/Systems/AudioEmitterSystem.h"
#include "ECSModules/Audio/Systems/AudioListenerSystem.h"

namespace GameEngine { namespace Engine::Audio {
using namespace ::GameEngine::Audio;

void AddAudioSystemsToSchedule(ECS::SystemScheduleBuilder& schedule, Audio::AudioSystem* audioSystem)
{
    using namespace ECS;

    constexpr const char* kListener = "AudioListener";
    constexpr const char* kEmitter = "AudioEmitter";

    // After the late hierarchy pass, so a sound is heard from where the frame draws its entity (optional: a schedule
    // without rendering has no hierarchy). The native OnPostSimulation hook of that wave is exclusive and sorts first
    // by its phase, so both read what it wrote. The listener first, so doppler and relative motion are consistent.
    schedule.Add<AudioListenerSystem>(kListener, SystemPhase::Late, 0, {OptionalDependency("TransformHierarchyLate")},
                                      audioSystem);
    schedule.Add<AudioEmitterSystem>(kEmitter, SystemPhase::Late, 1, {kListener}, audioSystem);
}

} } // namespace GameEngine::Engine::Audio



