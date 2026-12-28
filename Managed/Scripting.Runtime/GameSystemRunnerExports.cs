using System;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace GameEngine.Scripting.Runtime
{
    /// <summary>
    /// Native-callable exports for ManagedSystemBridge, in the Player and in the editor's Play.
    ///
    /// Under CoreCLR: ManagedSystemBridge resolves these via
    /// CoreCLRHost::GetManagedFunction() (by .NET type+method name).
    /// The EntryPoint strings are ignored.
    ///
    /// Under NativeAOT: These appear in the DLL export table by EntryPoint name.
    /// The Player calls LoadLibrary + GetProcAddress("ge_scripts_*").
    /// </summary>
    public static class GameSystemRunnerExports
    {
        [UnmanagedCallersOnly(EntryPoint = "ge_scripts_initialize", CallConvs = new[] { typeof(CallConvCdecl) })]
        public static int NativeInitialize(ulong worldHandle)
        {
            try
            {
                GameSystemRunner.Initialize(worldHandle);
                return 0;
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine($"[GameSystemRunner] NativeInitialize failed: {ex}");
                return -1;
            }
        }

        [UnmanagedCallersOnly(EntryPoint = "ge_scripts_tick_frame", CallConvs = new[] { typeof(CallConvCdecl) })]
        public static int NativeTickFrame(float gameplayDeltaTime, float realDeltaTime)
        {
            try
            {
                GameSystemRunner.Tick(gameplayDeltaTime, realDeltaTime);
                return 0;
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine($"[GameSystemRunner] NativeTickFrame failed: {ex}");
                return -1;
            }
        }

        [UnmanagedCallersOnly(EntryPoint = "ge_scripts_tick_simulation", CallConvs = new[] { typeof(CallConvCdecl) })]
        public static int NativeTickSimulation(ulong tick, double fixedDeltaSeconds)
        {
            try
            {
                GameSystemRunner.TickSimulation(tick, fixedDeltaSeconds);
                return 0;
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine($"[GameSystemRunner] NativeTickSimulation failed: {ex}");
                return -1;
            }
        }

        [UnmanagedCallersOnly(EntryPoint = "ge_scripts_shutdown", CallConvs = new[] { typeof(CallConvCdecl) })]
        public static int NativeShutdown()
        {
            try
            {
                GameSystemRunner.Shutdown();
                return 0;
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine($"[GameSystemRunner] NativeShutdown failed: {ex}");
                return -1;
            }
        }
    }
}
