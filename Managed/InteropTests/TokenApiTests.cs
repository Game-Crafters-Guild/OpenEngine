using System;
using System.IO;
using System.Reflection;
using System.Runtime.Loader;
using NUnit.Framework;

using GameEngine.HotReload;

namespace GameEngine.ManagedInteropTests
{
    /// <summary>Focused tests for QueryExportInDomain + InvokeByToken, including domain==0 fallback.</summary>
    internal class TokenApiTests
    {
        private static Type GetCoreBridgeType()
        {
            var type = Type.GetType("GameEngine.CoreBridge.CoreBridge, GameEngine.CoreBridge", throwOnError: false);
            Assert.That(type, Is.Not.Null, "CoreBridge type not found");
            return type!;
        }

        private static void EnsureHrmLoaded()
        {
            var t = Type.GetType("GameEngine.HotReload.HotReloadManager, GameEngine.HotReload", throwOnError: false);
            if (t != null) return;
            var baseDir = AppContext.BaseDirectory ?? Environment.CurrentDirectory;
            var built = Path.Combine(baseDir, "GameEngine.HotReload.dll");
            if (!File.Exists(built))
            {
                built = Path.GetFullPath(Path.Combine(Environment.CurrentDirectory, "HotReload", "bin", "Debug", "net10.0", "GameEngine.HotReload.dll"));
            }
            Assert.That(File.Exists(built), Is.True, $"HotReload assembly not found: {built}");
            Environment.SetEnvironmentVariable("GE_HRM_PATH", built);
            AssemblyLoadContext.Default.LoadFromAssemblyPath(built);
        }

        [Test]
        public void Token_Query_And_Invoke_With_Domain0_Fallback_Works()
        {
            EnsureHrmLoaded();
            var cbType = GetCoreBridgeType();
            cbType.GetMethod("Demo_InitializeManaged", BindingFlags.Public | BindingFlags.Static)!.Invoke(null, null);

            // Build tiny assembly in memory
            var (asmBytes, _) = ScriptCompileHelper.CompileAssemblyReturning(7);

            // Load compiled bytes -> sets current domain
            var hrm = Type.GetType("GameEngine.HotReload.HotReloadManager, GameEngine.HotReload", throwOnError: true)!;
            var miLoadBytes = hrm.GetMethod("LoadCompiledAssembly", BindingFlags.Public | BindingFlags.Static, binder: null, types: new[] { typeof(byte[]) }, modifiers: null)!;
            int loadRc = (int)miLoadBytes.Invoke(null, new object[] { asmBytes })!;
            Assert.That(loadRc, Is.GreaterThan(0));

            // Query + invoke via HotReloadHelper (domain==0 fallback)
            ulong token;
            int qrc = HotReloadHelper.TryQuery("HotReloadTest.TestMethod", out token);
            Assert.That(qrc, Is.EqualTo(0));
            Assert.That(token, Is.GreaterThan(0UL));
            int resultVal = HotReloadHelper.TryInvoke(token);
            Assert.That(resultVal, Is.EqualTo(7));
        }

        /// <summary>
        /// The tokens of a preloaded assembly call its exports after the swap; a void export gives 0. A method that
        /// nothing can call, here one of an open generic type, fails at the query.
        /// </summary>
        [Test]
        public void Token_AfterPreloadAndSwap_CallsVoidAndIntExports()
        {
            EnsureHrmLoaded();
            var (assembly, _) = ScriptCompileHelper.CompileCustomSources(@"
public static class Counter { static int s_Calls; public static void Add() { ++s_Calls; } public static int Calls() => s_Calls; }
public static class Open<T> { public static int Count() => 1; }");
            Assert.That(HotReloadManager.PreloadAssemblyContext(assembly, null), Is.EqualTo(0));
            Assert.That(HotReloadManager.SwapPreloadedContext(), Is.EqualTo(0));

            Assert.That(HotReloadHelper.TryQuery("Counter.Add", out ulong add), Is.EqualTo(0));
            Assert.That(HotReloadHelper.TryQuery("Calls", out ulong calls), Is.EqualTo(0));
            Assert.That(HotReloadHelper.TryInvoke(add), Is.EqualTo(0));
            Assert.That(HotReloadHelper.TryInvoke(add), Is.EqualTo(0));
            Assert.That(HotReloadHelper.TryInvoke(calls), Is.EqualTo(2));

            Assert.That(HotReloadHelper.TryQuery("Open`1.Count", out ulong open), Is.LessThan(0));
            Assert.That(open, Is.EqualTo(0UL));
        }
    }
}

