#include "Scripting/ManagedRunnerLink.h"

#include "Core/ApplicationPaths.h"
#include "Core/Engine.h"
#include "ECS/World.h"
#include "Scripting/CoreCLRHost.h"
#include "Scripting/NativeAotScriptsLibrary.h"
#include "Scripting/PathResolver.h"
#include "Logger/Logger.h"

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
bool ManagedRunnerLink::TryLoadNativeAOT(InitializeFn& initialize, TickFn& tick, ShutdownFn& shutdown)
{
    auto exeDir = ApplicationPaths::GetExecutableDirectory();
    auto nativeLibPath = exeDir / kNativeAotScriptsLibraryName;

    if (!std::filesystem::exists(nativeLibPath))
        return false;

    Logger::Log::Info("[ManagedSystemBridge] Found NativeAOT library at '{}'", nativeLibPath.string());

#ifdef _WIN32
    HMODULE handle = LoadLibraryW(nativeLibPath.wstring().c_str());
    if (!handle)
    {
        Logger::Log::Error("[ManagedSystemBridge] LoadLibrary failed for '{}' (error {})",
                           nativeLibPath.string(), GetLastError());
        return false;
    }

    auto* initFn = reinterpret_cast<InitializeFn>(GetProcAddress(handle, "ge_scripts_initialize"));
    auto* tickFn = reinterpret_cast<TickFn>(GetProcAddress(handle, "ge_scripts_tick"));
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
    auto* tickFn = reinterpret_cast<TickFn>(dlsym(handle, "ge_scripts_tick"));
    auto* shutdownFn = reinterpret_cast<ShutdownFn>(dlsym(handle, "ge_scripts_shutdown"));
#endif

    if (!initFn || !tickFn || !shutdownFn)
    {
        Logger::Log::Error("[ManagedSystemBridge] NativeAOT library loaded but exports not found "
                           "(init={}, tick={}, shutdown={})",
                           initFn != nullptr, tickFn != nullptr, shutdownFn != nullptr);
        // No managed code ran yet, so the library can still be closed.
#ifdef _WIN32
        FreeLibrary(handle);
#else
        dlclose(handle);
#endif
        return false;
    }

    initialize = initFn;
    tick = tickFn;
    shutdown = shutdownFn;

    Logger::Log::Info("[ManagedSystemBridge] NativeAOT exports resolved successfully");
    return true;
}

bool ManagedRunnerLink::ResolveCoreClr(InitializeFn& initialize, TickFn& tick, ShutdownFn& shutdown)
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
                           runtimeAssemblyPath.string());
        return false;
    }

    String asmPath = runtimeAssemblyPath.string();

    auto* initFn = reinterpret_cast<InitializeFn>(
        clrHost.GetManagedFunction(asmPath, kExportsTypeName, "NativeInitialize"));
    auto* tickFn = reinterpret_cast<TickFn>(
        clrHost.GetManagedFunction(asmPath, kExportsTypeName, "NativeTick"));
    auto* shutdownFn = reinterpret_cast<ShutdownFn>(
        clrHost.GetManagedFunction(asmPath, kExportsTypeName, "NativeShutdown"));

    if (!initFn || !tickFn || !shutdownFn)
    {
        Logger::Log::Error("[ManagedSystemBridge] Failed to resolve managed exports from {}",
                           asmPath);
        return false;
    }

    initialize = initFn;
    tick = tickFn;
    shutdown = shutdownFn;

    Logger::Log::Info("[ManagedSystemBridge] Managed exports resolved from {}",
                      runtimeAssemblyPath.string());
    return true;
}

// A caller-owned runner was started in the CoreCLR host, so only a link that owns the runner tries NativeAOT.
void ManagedRunnerLink::EnsureResolved()
{
    if (m_Tick || m_Failed)
        return;
    if (m_Owner == ManagedRunnerOwner::Bridge && m_LoadNativeAOT(m_Initialize, m_Tick, m_Shutdown))
    {
        m_UsingNativeAOT = true;
        return;
    }
    if (!m_ResolveCoreClr(m_Initialize, m_Tick, m_Shutdown))
        m_Failed = true;
}

void ManagedRunnerLink::Tick(ECS::World& world, float32 deltaSeconds)
{
    EnsureResolved();
    if (m_Failed)
        return;

    if (m_Owner == ManagedRunnerOwner::Bridge && !m_Started)
    {
        auto worldHandle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&world));
        int result = m_Initialize(worldHandle);
        if (result != 0)
        {
            Logger::Log::Error("[ManagedSystemBridge] NativeInitialize returned {}", result);
            m_Failed = true;
            return;
        }
        m_Started = true;
    }

    // GameSystemRunner.Tick defers structural changes while the systems run and flushes them after.
    int result = m_Tick(deltaSeconds);

    if (result != 0)
    {
        Logger::Log::Error("[ManagedSystemBridge] NativeTick returned {}", result);
    }
    else if (!m_LoggedFirstTick)
    {
        // Logged once: the proof in a packaged run's log that C# systems tick.
        m_LoggedFirstTick = true;
        Logger::Log::Info("[ManagedSystemBridge] First GameSystemRunner tick completed (mode={})",
                          m_UsingNativeAOT ? "NativeAOT" : "CoreCLR");
    }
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
