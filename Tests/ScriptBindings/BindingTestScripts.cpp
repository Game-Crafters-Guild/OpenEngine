// Runs the C# systems of the managed binding tests as Play does: the engine's two bridges tick the test host's own
// GameSystemRunner through one ManagedRunnerLink, in the wave schedule of the scene world. An observer system after
// the scripts, in each step and in each frame, calls the test: it sees what a native system there sees.
#include "BindingTestExports.h"

#include "../../Engine/Source/Scripting/ManagedRunnerLink.h"
#include "ECS/SimulationClock.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "Memory/AllocationCountScope.h"
#include "Scripting/ManagedSystemBridge.h"

#include <cstdint>
#include <memory>

using namespace GameEngine;
using GameEngine::BindingTests::SceneWorld;

namespace
{

/// The test's observer: called with 1 after the scripts of a step, and with 0 after the scripts of a frame.
using ObserveFn = void (*)(int afterStep);

// GameSystemRunnerExports of the test host, which stand in for the exports that the CoreCLR host resolves.
struct RunnerExports
{
    ManagedRunnerLink::InitializeFn Initialize = nullptr;
    ManagedRunnerLink::TickFrameFn TickFrame = nullptr;
    ManagedRunnerLink::TickSimulationFn TickSimulation = nullptr;
    ManagedRunnerLink::ShutdownFn Shutdown = nullptr;
};

RunnerExports s_Exports;
std::unique_ptr<ECS::SystemManager> s_Schedule;

bool ResolveTestHost(ManagedRunnerLink::InitializeFn& initialize, ManagedRunnerLink::TickFrameFn& tickFrame,
                     ManagedRunnerLink::TickSimulationFn& tickSimulation, ManagedRunnerLink::ShutdownFn& shutdown)
{
    initialize = s_Exports.Initialize;
    tickFrame = s_Exports.TickFrame;
    tickSimulation = s_Exports.TickSimulation;
    shutdown = s_Exports.Shutdown;
    return true;
}

template <ECS::SystemCadence kCadence>
class ScriptObserverSystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = kCadence;

    explicit ScriptObserverSystem(ObserveFn observe) : m_Observe(observe) {}
    void Update(ECS::World& /*world*/, float32 /*deltaTime*/) override
    {
        m_Observe(kCadence == ECS::SystemCadence::Simulation ? 1 : 0);
    }
    const char* GetName() const override { return "ScriptObserver"; }

private:
    ObserveFn m_Observe;
};

} // namespace

/// Schedules the C# systems on the scene world. The first frame starts the C# runner. The function pointers are
/// GameSystemRunnerExports of the test host. 0 on success, -1 before the engine runs or without a pointer.
GE_TEST_SCENE_EXPORT int GE_TestScene_StartScripts(void* initialize, void* tickFrame, void* tickSimulation,
                                                   void* shutdown, ObserveFn observe)
{
    if (SceneWorld() == nullptr || !initialize || !tickFrame || !tickSimulation || !shutdown || !observe)
        return -1;
    s_Exports.Initialize = reinterpret_cast<ManagedRunnerLink::InitializeFn>(initialize);
    s_Exports.TickFrame = reinterpret_cast<ManagedRunnerLink::TickFrameFn>(tickFrame);
    s_Exports.TickSimulation = reinterpret_cast<ManagedRunnerLink::TickSimulationFn>(tickSimulation);
    s_Exports.Shutdown = reinterpret_cast<ManagedRunnerLink::ShutdownFn>(shutdown);

    const auto link = std::make_shared<ManagedRunnerLink>(ManagedRunnerOwner::Bridge, nullptr, &ResolveTestHost);
    ECS::SystemScheduleBuilder builder;
    builder.Add<ManagedSimulationBridge>("ManagedSimulation", ECS::SystemPhase::Early, 0, {}, link);
    builder.Add<ScriptObserverSystem<ECS::SystemCadence::Simulation>>("AfterStepScripts", ECS::SystemPhase::Early, 1,
                                                                      {"ManagedSimulation"}, observe);
    builder.Add<ManagedSystemBridge>("ManagedSystemBridge", ECS::SystemPhase::Early, 2, {"AfterStepScripts"}, link);
    builder.Add<ScriptObserverSystem<ECS::SystemCadence::Frame>>("AfterFrameScripts", ECS::SystemPhase::Early, 3,
                                                                 {"ManagedSystemBridge"}, observe);
    s_Schedule = std::make_unique<ECS::SystemManager>();
    builder.BuildAndRegisterWithWaves(*s_Schedule);
    return 0;
}

/// Runs `frames` frames of `frameSeconds` and writes the memory requests of the engine in them. 0 on success, -1
/// without started scripts.
GE_TEST_SCENE_EXPORT int GE_TestScene_RunScriptFrames(int frames, float frameSeconds, uint64_t* outAllocations)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr || !s_Schedule || outAllocations == nullptr)
        return -1;
    const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
    for (int frame = 0; frame < frames; ++frame)
        s_Schedule->Update(*world, frameSeconds);
    *outAllocations = allocations.Count();
    return 0;
}

/// Ends the schedule, which stops the C# runner, as leaving play mode does.
GE_TEST_SCENE_EXPORT int GE_TestScene_StopScripts()
{
    s_Schedule.reset();
    s_Exports = {};
    return 0;
}

/// Sets the tick of the scene world's clock, as the load of a saved world does. 0 on success, -1 before the engine
/// runs.
GE_TEST_SCENE_EXPORT int GE_TestScene_RestoreClock(uint64_t tick)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr)
        return -1;
    world->GetSimulationClock().Restore(tick);
    return 0;
}
