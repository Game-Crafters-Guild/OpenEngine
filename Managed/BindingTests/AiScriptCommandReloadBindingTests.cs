using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The hot reload of a C# command. A loaded copy of this assembly keeps its generated names, so this fixture runs
    /// after AiScriptCommandBindingTests, which reads the generated commands of the first load.
    /// </summary>
    [NonParallelizable]
    public class AiScriptCommandReloadBindingTests
    {
        private const string kScene = "BindingTestScene";

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_CompileAiTree([MarshalAs(UnmanagedType.LPUTF8Str)] string text,
            out int program);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_AddAiProgramMover(int program, out ulong mover);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_StepAi(int ticks);

        // The copies of this assembly that the reload test keeps loaded.
        private static readonly List<AssemblyLoadContext> s_LiveCopies = new();

        /// <summary>Gives BindingTest.Reload.Command, whose class a copy of this assembly provides.</summary>
        public static class ReloadCommandGiver
        {
            /// <summary>What each IssueCommand returned.</summary>
            public static readonly List<bool> Given = new();

            /// <summary>Gives the order.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context)
            {
                Given.Add(context.IssueCommand("BindingTest.Reload.Command"));
                return AiTaskStatus.Running;
            }
        }

        /// <summary>A generated call starts the standalone engine; then the giver registers.</summary>
        [OneTimeSetUp]
        public void RegisterGiver()
        {
            Assert.That(Entity.None.IsValid, Is.False);
            AiScriptNames.RegisterTask(typeof(ReloadCommandGiver), "BindingTest.Cs.ReloadCommandGiver", 0,
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0, null,
                calls =>
                {
                    for (int index = 0; index < calls.Count; index++)
                        calls.SetResult(index, ReloadCommandGiver.Tick(calls.Context(index)));
                }, null);
        }

        private static void AddMover()
        {
            const string text =
                """{ "root": { "id": 1, "name": "Working", "tasks": ["BindingTest.Cs.ReloadCommandGiver"] } }""";
            Assert.That(GE_TestScene_CompileAiTree(text, out int program), Is.EqualTo(0), text);
            Assert.That(GE_TestScene_AddAiProgramMover(program, out _), Is.EqualTo(0));
        }

        private static void Step(int ticks)
        {
            Assert.That(GE_TestScene_StepAi(ticks), Is.EqualTo(0));
        }

        /// <summary>A hot reload that keeps the class runs the new Apply; a hot reload that drops it makes IssueCommand
        /// return false, and no Apply runs.</summary>
        [Test]
        public void HotReloadKeepsOrDropsTheCommand()
        {
            var applied = new List<string>();
            AppDomain.CurrentDomain.SetData(AiReloadCommand.AppliedKey, applied);
            AssemblyLoadContext older = LoadCopy("Older", include: true);
            AddMover();
            Step(1);
            AssemblyLoadContext newer = LoadCopy("Newer", include: true);
            older.Unload();
            Step(1);
            AssemblyLoadContext dropping = LoadCopy("Dropping", include: false);
            newer.Unload();
            Step(1);
            s_LiveCopies.Add(dropping);

            Assert.That(applied, Is.EqualTo(new[] { "Older", "Newer" }));
            Assert.That(ReloadCommandGiver.Given, Is.EqualTo(new[] { true, true, false }));
        }

        // A copy of this assembly in a collectible context, as a hot reload loads the new code, whose
        // AiReloadCommand.Register registers the reload test's command with the label `name`.
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static AssemblyLoadContext LoadCopy(string name, bool include)
        {
            var context = new AssemblyLoadContext("AiReloadCommand." + name, isCollectible: true);
            Assembly copy = context.LoadFromAssemblyPath(typeof(AiReloadCommand).Assembly.Location);
            MethodInfo register =
                copy.GetType(typeof(AiReloadCommand).FullName!)!.GetMethod(nameof(AiReloadCommand.Register))!;
            register.Invoke(null, new object[] { include, name });
            return context;
        }
    }
}
