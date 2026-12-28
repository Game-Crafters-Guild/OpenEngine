#include "Scripting/ManagedRunnerLink.h"

#include "Core/ApplicationPaths.h"
#include "Core/Engine.h"
#include "ECS/World.h"
#include "Scripting/CoreCLRHost.h"
#include "Scripting/NativeAotScriptsLibrary.h"
#include "Scripting/PathResolver.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <filesystem>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <dlfcn.h>
#endif

namespace GameEngine
{

constexpr const char* kExportsTypeName =
    "GameEngine.Scripting.Runtime.GameSystemRunnerExports, GameEngine.Scripting.Runtime";

ManagedRunnerLink::ManagedRunnerLink(ManagedRunnerOwner owner)
    : ManagedRunnerLink(owner, &TryLoadNativeAOT, &ResolveCoreClr)
{
}

ManagedRunnerLink::ManagedRunnerLink(ManagedRunnerOwner owner, ResolveFn loadNativeAOT, ResolveFn resolveCoreClr)
    : m_Owner(owner)
    , m_LoadNativeAOT(loadNativeAOT)
    , m_ResolveCoreClr(resolveCoreClr)
{
}

// A NativeAOT library cannot be unloaded after its managed code ran, so a library that resolves stays loaded.
bool ManagedRunnerLink::TryLoadNativeAOT(InitializeFn& initialize, TickFrameFn& tickFrame,
                                         TickSimulationFn& tickSimulation, ShutdownFn& shutdown)
{
    auto exeDir = ApplicationPaths::GetExecutableDirectory();
    auto nativeLibPath = exeDir / kNativeAotScriptsLibraryName;

    if (!std::filesystem::exists(nativeLibPath))
        return false;

    Logger::Log::Info("[ManagedSystemBridge] Found NativeAOT library at '{}'", PathToNativeUtf8(nativeLibPath));

#ifdef _WIN32
    HMODULE handle = LoadLibraryW(nativeLibPath.wstring().c_str());
    if (!handle)
    {
        Logger::Log::Error("[ManagedSystemBridge] LoadLibrary failed for '{}' (error {})",
                           PathToNativeUtf8(nativeLibPath), GetLastError());
        return false;
    }

    auto* initFn = reinterpret_cast<InitializeFn>(GetProcAddress(handle, "ge_scripts_initialize"));
    auto* tickFrameFn = reinterpret_cast<TickFrameFn>(GetProcAddress(handle, "ge_scripts_tick_frame"));
    auto* tickSimFn = reinterpret_cast<TickSimulationFn>(GetProcAddress(handle, "ge_scripts_tick_simulation"));
    auto* shutdownFn = reinterpret_cast<ShutdownFn>(GetProcAddress(handle, "ge_scripts_shutdown"));
#else
    void* handle = dlopen(nativeLibPath.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle)
    {
        Logger::Log::Error("[ManagedSystemBridge] dlopen failed for '{}': {}",
                           nativeLibPath.string(), dlerror());
        return false;
    }

    auto* initFn = reinterpret_cast<InitializeFn>(dlsym(handle, "ge_scripts_initialize"));
    auto* tickFrameFn = reinterpret_cast<TickFrameFn>(dlsym(handle, "ge_scripts_tick_frame"));
    auto* tickSimFn = reinterpret_cast<TickSimulationFn>(dlsym(handle, "ge_scripts_tick_simulation"));
    auto* shutdownFn = reinterpret_cast<ShutdownFn>(dlsym(handle, "ge_scripts_shutdown"));
#endif

    if (!initFn || !tickFrameFn || !tickSimFn || !shutdownFn)
    {
        Logger::Log::Error("[ManagedSystemBridge] NativeAOT library loaded but exports not found "
                           "(init={}, tickFrame={}, tickSimulation={}, shutdown={})",
                           initFn != nullptr, tickFrameFn != nullptr,
                           tickSimFn != nullptr, shutdownFn != nullptr);
        // No managed code ran yet, so the library can still be closed.
#ifdef _WIN32
        FreeLibrary(handle);
#else
        dlclose(handle);
#endif
        return false;
    }

    initialize = initFn;
    tickFrame = tickFrameFn;
    tickSimulation = tickSimFn;
    shutdown = shutdownFn;

    Logger::Log::Info("[ManagedSystemBridge] NativeAOT exports resolved successfully");
    return true;
}

bool ManagedRunnerLink::ResolveCoreClr(InitializeFn& initialize, TickFrameFn& tickFrame,
                                       TickSimulationFn& tickSimulation, ShutdownFn& shutdown)
{
    auto& clrHost = EngineCore::GetInstance().GetScriptManager().GetCLRHost();
    if (!clrHost.IsInitialized())
    {
        Logger::Log::Error("[ManagedSystemBridge] CoreCLR host not initialized");
        return false;
    }

    // GameEngine.Scripting.Runtime.dll is next to the CoreBridge assembly.
    std::filesystem::path coreBridgePath = ScriptingPaths::ResolveCoreBridgeDll();
    if (coreBridgePath.empty() || !std::filesystem::exists(coreBridgePath))
    {
        Logger::Log::Error("[ManagedSystemBridge] CoreBridge assembly not found; "
                           "cannot locate Scripting.Runtime");
        return false;
    }

    std::filesystem::path runtimeAssemblyPath =
        coreBridgePath.parent_path() / ScriptingPaths::kScriptingRuntimeAssemblyFileName;
    if (!std::filesystem::exists(runtimeAssemblyPath))
    {
        Logger::Log::Error("[ManagedSystemBridge] {} not found at: {}",
                           ScriptingPaths::kScriptingRuntimeAssemblyFileName,
                           PathToNativeUtf8(runtimeAssemblyPath));
        return false;
    }

    auto* initFn = reinterpret_cast<InitializeFn>(
        clrHost.GetManagedFunction(runtimeAssemblyPath, kExportsTypeName, "NativeInitialize"));
    auto* tickFrameFn = reinterpret_cast<TickFrameFn>(
        clrHost.GetManagedFunction(runtimeAssemblyPath, kExportsTypeName, "NativeTickFrame"));
    auto* tickSimFn = reinterpret_cast<TickSimulationFn>(
        clrHost.GetManagedFunction(runtimeAssemblyPath, kExportsTypeName, "NativeTickSimulation"));
    auto* shutdownFn = reinterpret_cast<ShutdownFn>(
        clrHost.GetManagedFunction(runtimeAssemblyPath, kExportsTypeName, "NativeShutdown"));

    if (!initFn || !tickFrameFn || !tickSimFn || !shutdownFn)
    {
        Logger::Log::Error("[ManagedSystemBridge] Failed to resolve managed exports from {} "
                           "(init={}, tickFrame={}, tickSimulation={}, shutdown={})",
                           PathToNativeUtf8(runtimeAssemblyPath), initFn != nullptr,
                           tickFrameFn != nullptr, tickSimFn != nullptr, shutdownFn != nullptr);
        return false;
    }

    initialize = initFn;
    tickFrame = tickFrameFn;
    tickSimulation = tickSimFn;
    shutdown = shutdownFn;

    Logger::Log::Info("[ManagedSystemBridge] Managed exports resolved from {}",
                      PathToNativeUtf8(runtimeAssemblyPath));
    return true;
}

// A caller-owned runner was started in the CoreCLR host, so only a link that owns the runner tries NativeAOT.
void ManagedRunnerLink::EnsureResolved()
{
    if (m_TickFrame || m_Failed)
        return;
    if (m_Owner == ManagedRunnerOwner::Bridge && m_LoadNativeAOT &&
        m_LoadNativeAOT(m_Initialize, m_TickFrame, m_TickSimulation, m_Shutdown))
    {
        m_UsingNativeAOT = true;
        return;
    }
    if (!m_ResolveCoreClr ||
        !m_ResolveCoreClr(m_Initialize, m_TickFrame, m_TickSimulation, m_Shutdown))
    {
        m_Failed = true;
    }
}

bool ManagedRunnerLink::EnsureStarted(ECS::World& world)
{
    EnsureResolved();
    if (m_Failed)
        return false;

    if (m_Owner == ManagedRunnerOwner::Bridge && !m_Started)
    {
        auto worldHandle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&world));
        int result = m_Initialize(worldHandle);
        if (result != 0)
        {
            Logger::Log::Error("[ManagedSystemBridge] NativeInitialize returned {}", result);
            m_Failed = true;
            return false;
        }
        m_Started = true;
    }
    return true;
}

void ManagedRunnerLink::Tick(ECS::World& world, float32 gameplayDeltaSeconds, float32 realDeltaSeconds)
{
    if (!EnsureStarted(world))
        return;

    // GameSystemRunner.Tick defers structural changes while the systems run and flushes them after.
    const int result = m_TickFrame(gameplayDeltaSeconds, realDeltaSeconds);

    if (result != 0)
    {
        Logger::Log::Error("[ManagedSystemBridge] NativeTickFrame returned {}", result);
    }
    else if (!m_LoggedFirstTick)
    {
        // Logged once: the proof in a packaged run's log that C# systems tick.
        m_LoggedFirstTick = true;
        Logger::Log::Info("[ManagedSystemBridge] First GameSystemRunner tick completed (mode={})",
                          m_UsingNativeAOT ? "NativeAOT" : "CoreCLR");
    }
}

void ManagedRunnerLink::TickSimulation(ECS::World& world)
{
    if (!EnsureStarted(world) || !m_TickSimulation)
        return;

    // The scripts iterate chunks, so their structural changes wait. GameSystemRunner.TickSimulation does not
    // flush them: SystemManager applies them with every other command of the step, after its simulation waves.
    struct DeferStructuralScope
    {
        ECS::World& World;
        bool Previous;
        explicit DeferStructuralScope(ECS::World& w)
            : World(w)
            , Previous(w.GetDeferStructuralChanges())
        {
            World.SetDeferStructuralChanges(true);
        }
        ~DeferStructuralScope()
        {
            World.SetDeferStructuralChanges(Previous);
        }
    } deferScope(world);

    const ECS::SimulationClock& clock = world.GetSimulationClock();
    const int result = m_TickSimulation(clock.GetTick(), clock.GetFixedDeltaSeconds());
    if (result != 0)
        Logger::Log::Error("[ManagedSystemBridge] NativeTickSimulation returned {}", result);
}

ManagedRunnerLink::~ManagedRunnerLink()
{
    if (m_Started && m_Shutdown)
    {
        int result = m_Shutdown();
        if (result != 0)
            Logger::Log::Warning("[ManagedSystemBridge] NativeShutdown returned {}", result);
    }
}

} // namespace GameEngine
