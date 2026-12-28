using System;
using System.IO;
using System.Threading;
using System.Threading.Tasks;
using NUnit.Framework;
using GameEngine.HotReload;
using GameEngine.Scripting.Runtime;

namespace GameEngine.ManagedInteropTests
{
    /// <summary>
    /// The runtime runs [ModuleInitializer]s at the first code execution. HotReloadManager runs them at
    /// the swap, on the thread that swaps, so the registrations of a new assembly are visible at the swap and never
    /// before it: the preload runs on a worker while the frame uses the old assembly.
    /// </summary>
    public class EagerModuleInitializerTests
    {
        /// <summary>
        /// The preload runs nothing of the assembly, and the swap surfaces its [ModuleInitializer] registrations
        /// without an invoke. Each case is a member that the preload looks at.
        /// </summary>
        [TestCase("")]
        [TestCase("public static void Refresh() { }")]
        [TestCase("public static int Count() => 1;")]
        [TestCase("[InitializeOnLoad] internal static void OnLoad() { }")]
        public void SwapPublish_RunsModuleInitializers_WithoutInvoke(string member)
        {
            ScriptCompileHelper.EnsureHrmLoaded();

            string name = "EagerInit.System." + Guid.NewGuid().ToString("N");
            var (asm, pdb) = CompileRegistering(name, member);

            Assert.That(HotReloadManager.PreloadAssemblyContext(asm, pdb), Is.EqualTo(0));
            Assert.That(GameSystemRunner.IsSystemRegistered(name), Is.False,
                "module initializer ran at preload; it must run at swap publish");

            Assert.That(HotReloadManager.SwapPreloadedContext(), Is.EqualTo(0));
            Assert.That(GameSystemRunner.IsSystemRegistered(name), Is.True,
                "registration not visible after swap without invoking the assembly");
        }

        /// <summary>The preload of a project's files runs nothing of the scripts or of the packages beside them.</summary>
        [Test]
        public void PreloadFromFiles_RunsNothingBeforeTheSwap()
        {
            ScriptCompileHelper.EnsureHrmLoaded();

            string id = Guid.NewGuid().ToString("N");
            string scripts = Path.Combine(TestContext.CurrentContext.WorkDirectory, "EagerInitFiles_" + id);
            Directory.CreateDirectory(Path.Combine(scripts, "Packages"));
            const string export = "public static void Refresh() { }";
            File.WriteAllBytes(Path.Combine(scripts, "Scripts.dll"), CompileRegistering("EagerInit.Scripts." + id, export).Asm);
            File.WriteAllBytes(Path.Combine(scripts, "Packages", "Package.dll"), CompileRegistering("EagerInit.Package." + id, export).Asm);

            Assert.That(HotReloadManager.PreloadAssemblyContext(Path.Combine(scripts, "Scripts.dll")), Is.EqualTo(0));
            Assert.That(GameSystemRunner.IsSystemRegistered("EagerInit.Scripts." + id), Is.False, "the scripts ran at the preload");
            Assert.That(GameSystemRunner.IsSystemRegistered("EagerInit.Package." + id), Is.False, "the package ran at the preload");

            Assert.That(HotReloadManager.SwapPreloadedContext(), Is.EqualTo(0));
            Assert.That(GameSystemRunner.IsSystemRegistered("EagerInit.Scripts." + id), Is.True);
            Assert.That(GameSystemRunner.IsSystemRegistered("EagerInit.Package." + id), Is.True);
            Directory.Delete(scripts, recursive: true);
        }

        // An assembly whose module initializer registers the entity system `name`, with one more member.
        private static (byte[] Asm, byte[]? Pdb) CompileRegistering(string name, string member)
        {
            string src = $@"
using System.Runtime.CompilerServices;
using GameEngine.Scripting.Runtime;
public static class EagerInitBoot
{{
    [ModuleInitializer]
    internal static void Boot()
    {{
        GameSystemRunner.RegisterEntitySystem(""{name}"", 0, static (w, dt) => {{ }}, static () => {{ }});
    }}
    {member}
}}
public sealed class InitializeOnLoadAttribute : System.Attribute {{ }}";
            return ScriptCompileHelper.CompileCustomSources(src,
                assemblyName: "EagerInitScripts_" + Guid.NewGuid().ToString("N"),
                extraReferencePaths: new[] { typeof(GameSystemRunner).Assembly.Location });
        }

        /// <summary>LoadCompiledAssembly (legacy/test path) surfaces registrations the same way.</summary>
        [Test]
        public void LoadCompiledAssembly_RunsModuleInitializers_WithoutInvoke()
        {
            ScriptCompileHelper.EnsureHrmLoaded();

            string name = "EagerInit.LoadPath." + Guid.NewGuid().ToString("N");
            string src = $@"
using System.Runtime.CompilerServices;
using GameEngine.Scripting.Runtime;
public static class EagerInitLoadBoot
{{
    [ModuleInitializer]
    internal static void Boot()
    {{
        GameSystemRunner.RegisterEntitySystem(""{name}"", 0, static (w, dt) => {{ }}, static () => {{ }});
    }}
}}";
            var (asm, _) = ScriptCompileHelper.CompileCustomSources(src,
                assemblyName: "EagerInitLoadScripts_" + Guid.NewGuid().ToString("N"),
                extraReferencePaths: new[] { typeof(GameSystemRunner).Assembly.Location });

            int domain = HotReloadManager.LoadCompiledAssembly(asm);
            Assert.That(domain, Is.GreaterThan(0));
            Assert.That(GameSystemRunner.IsSystemRegistered(name), Is.True,
                "registration not visible after load without invoking the assembly");

            Assert.That(HotReloadManager.UnloadDomain((ulong)domain), Is.EqualTo(0));
            Assert.That(GameSystemRunner.IsSystemRegistered(name), Is.False,
                "registration survived domain unload (B2 purge)");
        }

        /// <summary>LoadCompiledAssembly runs the initializer with the manager free for other threads.</summary>
        [Test]
        public void LoadCompiledAssembly_RunsTheInitializerWithoutTheLock()
        {
            ScriptCompileHelper.EnsureHrmLoaded();
            bool answered = false;
            byte[] assembly = CompileHooked(() => answered = RunsOnAnotherThread(() => HotReloadManager.GetActiveUserAssemblies()));

            Assert.That(HotReloadManager.LoadCompiledAssembly(assembly), Is.GreaterThan(0));
            Assert.That(answered, Is.True, "the initializer ran with the manager's lock held");
        }

        /// <summary>A query that waits for the initializer of the swap leaves the manager free for other threads.</summary>
        [Test]
        public void Query_DuringTheInitializer_DoesNotHoldTheManager()
        {
            ScriptCompileHelper.EnsureHrmLoaded();
            Task<(int Code, ulong Token)>? query = null;
            bool answered = false;
            byte[] assembly = CompileHooked(() =>
            {
                query = StartQuery(domain: 0);
                answered = RunsOnAnotherThread(() => HotReloadManager.GetActiveUserAssemblies());
            });

            Assert.That(HotReloadHelper.SwapFromBytes(assembly), Is.EqualTo(0));
            Assert.That(answered, Is.True, "the query held the manager's lock while it waited for the initializer");
            Assert.That(query!.Result.Code, Is.EqualTo(0));
            Assert.That(HotReloadHelper.TryInvoke(query.Result.Token), Is.EqualTo(kHookedValue));
        }

        /// <summary>
        /// The domain of a query unloads during the bind. The query of domain 0 gives the export of the domain that is
        /// current then, and the query of the unloaded domain fails.
        /// </summary>
        [Test]
        public void Query_WhoseDomainUnloadsInTheBind_GivesNoTokenOfThatDomain()
        {
            ScriptCompileHelper.EnsureHrmLoaded();
            const int nextValue = kHookedValue + 1;
            byte[] next = ScriptCompileHelper.CompileAssemblyReturning(nextValue).asm;
            Task<(int Code, ulong Token)>? current = null;
            Task<(int Code, ulong Token)>? unloaded = null;
            ulong domain = 0;
            bool replaced = false;
            byte[] assembly = CompileHooked(() =>
            {
                domain = HotReloadManager.GetCurrentDomainId();
                current = StartQuery(domain: 0);
                unloaded = StartQuery(domain);
                replaced = RunsOnAnotherThread(() =>
                {
                    HotReloadManager.LoadCompiledAssembly(next);
                    HotReloadManager.UnloadDomain(domain);
                });
            });

            Assert.That(HotReloadHelper.SwapFromBytes(assembly), Is.EqualTo(0));
            Assert.That(replaced, Is.True, "a query held the manager's lock while it waited for the initializer");
            Assert.That(current!.Result.Code, Is.EqualTo(0));
            Assert.That(HotReloadHelper.TryInvoke(current.Result.Token), Is.EqualTo(nextValue));
            Assert.That(unloaded!.Result.Code, Is.LessThan(0));
            Assert.That(HotReloadHelper.TryQuery("HotReloadTest.TestMethod", out _, domain), Is.LessThan(0));
        }

        private const int kHookedValue = 7;
        private const int kAnswerTimeoutMs = 5000;
        private const int kReachBindMs = 200;

        // An assembly whose module initializer calls `inInitializer`; HotReloadTest.TestMethod gives kHookedValue.
        private static byte[] CompileHooked(Action inInitializer)
        {
            const string hook = "EagerInit.Hook";
            AppDomain.CurrentDomain.SetData(hook, inInitializer);
            return ScriptCompileHelper.CompileCustomSources($@"
public static class EagerInitHooked
{{
    [System.Runtime.CompilerServices.ModuleInitializer]
    internal static void Boot() => ((System.Action)System.AppDomain.CurrentDomain.GetData(""{hook}""))();
}}
public static class HotReloadTest {{ public static int TestMethod() => {kHookedValue}; }}",
                assemblyName: "EagerInitHooked_" + Guid.NewGuid().ToString("N")).asm;
        }

        // Starts a query on another thread and gives it the time to come to the bind.
        private static Task<(int Code, ulong Token)> StartQuery(ulong domain)
        {
            using var started = new ManualResetEventSlim();
            var query = Task.Factory.StartNew(() =>
            {
                started.Set();
                int code = HotReloadHelper.TryQuery("HotReloadTest.TestMethod", out ulong token, domain);
                return (code, token);
            }, CancellationToken.None, TaskCreationOptions.LongRunning, TaskScheduler.Default);
            started.Wait();
            Thread.Sleep(kReachBindMs);
            return query;
        }

        // False when the work does not end in the time, as when it waits for the manager's lock.
        private static bool RunsOnAnotherThread(Action work)
        {
            var thread = new Thread(() => work()) { IsBackground = true };
            thread.Start();
            return thread.Join(kAnswerTimeoutMs);
        }
    }
}
