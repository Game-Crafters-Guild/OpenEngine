using System;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.Loader;
using NUnit.Framework;
using GameEngine.Editor.Managed;
using GameEngine.HotReload;
using GameEngine.Scripting.Runtime;

namespace GameEngine.ManagedInteropTests
{
    /// <summary>
    /// A reload leaves the replaced assembly in the process until the GC takes it. None of its code runs after the reload.
    /// </summary>
    public class ReplacedAssemblyTests
    {
        /// <summary>A Play hook that the new package assembly no longer has does not run.</summary>
        [Test]
        public void Reload_RunsNoPlayHookOfTheReplacedPackage()
        {
            ScriptCompileHelper.EnsureHrmLoaded();
            string id = Guid.NewGuid().ToString("N");
            string folder = Path.Combine(TestContext.CurrentContext.WorkDirectory, "ReplacedAssembly_" + id);
            string hook = $@"public static class Hooks {{ [GameEngine.Scripting.PlayModeEnter] public static void Enter() =>
                System.AppDomain.CurrentDomain.SetData(""{id}"", 1); }}";
            try
            {
                Assembly replaced = SwapInPackage(folder, "Package" + id, hook);
                SwapInPackage(folder, "Package" + id, "public static class Hooks { }");

                PlayModeDriver.OnEnter();
                PlayModeDriver.OnExit();

                Assert.That(AppDomain.CurrentDomain.GetData(id), Is.Null, "a Play hook of the replaced package ran");
                GC.KeepAlive(replaced);
            }
            finally
            {
                GameSystemRunner.Shutdown();
                Directory.Delete(folder, recursive: true);
            }
        }

        /// <summary>A call by name does not find a method that the new scripts assembly no longer has.</summary>
        [Test]
        public void Reload_CallsNoMethodOfTheReplacedAssembly()
        {
            ScriptCompileHelper.EnsureHrmLoaded();
            string method = "Removed" + Guid.NewGuid().ToString("N");
            SwapInScripts($"public static class Calls {{ public static int {method}() => 1; }}");
            Assembly replaced = HotReloadManager.GetActiveUserAssemblies().Single(a => a.GetType("Calls")?.GetMethod(method) != null);
            SwapInScripts("public static class Calls { }");

            Assert.That(HotReloadManager.CallMethodInUserScripts("Calls." + method), Is.EqualTo(-3), "not found");
            GC.KeepAlive(replaced);
        }

        private static void SwapInScripts(string source)
            => Assert.That(HotReloadHelper.SwapFromBytes(Compile(source, "GameEngine.Scripts")), Is.EqualTo(0));

        private static Assembly SwapInPackage(string folder, string name, string source)
        {
            string packages = Directory.CreateDirectory(Path.Combine(folder, "Packages")).FullName;
            string scripts = Path.Combine(folder, "GameEngine.Scripts.dll");
            File.WriteAllBytes(scripts, Compile("public class Script { }", "GameEngine.Scripts"));
            File.WriteAllBytes(Path.Combine(packages, name + ".dll"), Compile(source, name));
            Assert.That(HotReloadManager.PreloadAssemblyContext(scripts), Is.EqualTo(0));
            Assembly package = AssemblyLoadContext.All.SelectMany(context => context.Assemblies)
                .Last(assembly => assembly.GetName().Name == name);
            Assert.That(HotReloadManager.SwapPreloadedContext(), Is.EqualTo(0));
            return package;
        }

        private static byte[] Compile(string source, string assemblyName)
            => ScriptCompileHelper.CompileCustomSources(source, assemblyName,
                new[] { typeof(GameEngine.Scripting.GameSystem).Assembly.Location }).asm;
    }
}
