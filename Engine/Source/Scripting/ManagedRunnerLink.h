#pragma once

#include "Scripting/ManagedSystemBridge.h"

#include <cstdint>

namespace GameEngine
{

/// Ticks the C# GameSystemRunner through its exports, which it resolves once through the CoreCLR host. A link that owns
/// the runner first tries GameEngine.Scripts.native next to the executable (NativeAOT). The exports are in the Default
/// load context, so a domain unload or a C# hot reload keeps them valid.
class ManagedRunnerLink
{
public:
    using InitializeFn = int (*)(uint64_t worldHandle);
    using TickFrameFn = int (*)(float gameplayDeltaTime, float realDeltaTime);
    using TickSimulationFn = int (*)(uint64_t tick, double fixedDeltaSeconds);
    using ShutdownFn = int (*)();
    /// Sets the four required exports and returns true, or returns false and sets none.
    using ResolveFn = bool (*)(InitializeFn& initialize, TickFrameFn& tickFrame,
                               TickSimulationFn& tickSimulation, ShutdownFn& shutdown);

    explicit ManagedRunnerLink(ManagedRunnerOwner owner);
    /// Resolves through these in place of the NativeAOT library and the CoreCLR host.
    ManagedRunnerLink(ManagedRunnerOwner owner, ResolveFn loadNativeAOT, ResolveFn resolveCoreClr);
    ~ManagedRunnerLink();

    ManagedRunnerLink(const ManagedRunnerLink&) = delete;
    ManagedRunnerLink& operator=(const ManagedRunnerLink&) = delete;

    /// Runs the C# frame systems once with distinct scaled gameplay and unscaled real-time deltas.
    void Tick(ECS::World& world, float32 gameplayDeltaSeconds, float32 realDeltaSeconds);

    /// Runs the C# simulation systems for the current step of the world's SimulationClock.
    /// Does nothing after a failed resolve or start.
    void TickSimulation(ECS::World& world);

    /// Lets the next Tick or TickSimulation try a failed resolve or start again.
    void RetryAfterFailure() { m_Failed = false; }

private:
    ManagedRunnerOwner m_Owner;
    ResolveFn m_LoadNativeAOT = nullptr;
    ResolveFn m_ResolveCoreClr = nullptr;
    InitializeFn m_Initialize = nullptr;
    TickFrameFn m_TickFrame = nullptr;
    TickSimulationFn m_TickSimulation = nullptr;
    ShutdownFn m_Shutdown = nullptr;
    bool m_Started = false;
    bool m_Failed = false;
    bool m_UsingNativeAOT = false;
    bool m_LoggedFirstTick = false;

    void EnsureResolved();
    bool EnsureStarted(ECS::World& world);
    static bool TryLoadNativeAOT(InitializeFn& initialize, TickFrameFn& tickFrame,
                                 TickSimulationFn& tickSimulation, ShutdownFn& shutdown);
    static bool ResolveCoreClr(InitializeFn& initialize, TickFrameFn& tickFrame,
                               TickSimulationFn& tickSimulation, ShutdownFn& shutdown);
};

} // namespace GameEngine
