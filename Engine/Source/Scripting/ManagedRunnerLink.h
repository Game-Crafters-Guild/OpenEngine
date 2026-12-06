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
    using TickFn = int (*)(float deltaTime);
    using ShutdownFn = int (*)();
    /// Sets the three exports and returns true, or returns false and sets none.
    using ResolveFn = bool (*)(InitializeFn& initialize, TickFn& tick, ShutdownFn& shutdown);

    explicit ManagedRunnerLink(ManagedRunnerOwner owner);
    /// Resolves through these in place of the NativeAOT library and the CoreCLR host.
    ManagedRunnerLink(ManagedRunnerOwner owner, ResolveFn loadNativeAOT, ResolveFn resolveCoreClr);
    ~ManagedRunnerLink();

    ManagedRunnerLink(const ManagedRunnerLink&) = delete;
    ManagedRunnerLink& operator=(const ManagedRunnerLink&) = delete;

    /// Runs the C# systems once with `deltaSeconds`. Does nothing after a failed resolve or start.
    void Tick(ECS::World& world, float32 deltaSeconds);

    /// Lets the next Tick try a failed resolve or start again.
    void RetryAfterFailure() { m_Failed = false; }

private:
    ManagedRunnerOwner m_Owner;
    ResolveFn m_LoadNativeAOT;
    ResolveFn m_ResolveCoreClr;
    InitializeFn m_Initialize = nullptr;
    TickFn m_Tick = nullptr;
    ShutdownFn m_Shutdown = nullptr;
    bool m_Started = false;
    bool m_Failed = false;
    bool m_UsingNativeAOT = false;
    bool m_LoggedFirstTick = false;

    void EnsureResolved();
    static bool TryLoadNativeAOT(InitializeFn& initialize, TickFn& tick, ShutdownFn& shutdown);
    static bool ResolveCoreClr(InitializeFn& initialize, TickFn& tick, ShutdownFn& shutdown);
};

} // namespace GameEngine
