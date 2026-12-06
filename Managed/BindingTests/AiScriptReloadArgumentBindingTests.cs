using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// A hot reload that changes the arguments of a C# task, through the real GameEngine.Native: new code that adds an
    /// argument with a default keeps the running task, which reads the default; new code that adds an argument with no
    /// default stops the program until its file gives the argument. Each copy of this assembly takes over the generated
    /// names while it stays loaded, so the fixture runs after the fixtures that read the state of a generated class, and
    /// its last copy stays loaded.
    /// </summary>
    [NonParallelizable]
    public class AiScriptReloadArgumentBindingTests
    {
        private const string kScene = "BindingTestScene";

        // The copy of this assembly that the reload test leaves loaded.
        private static readonly List<AssemblyLoadContext> s_LiveCopies = new();

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_LoadAiTreeFile([MarshalAs(UnmanagedType.LPUTF8Str)] string path,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string text, out int program);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_RewriteAiTreeFile([MarshalAs(UnmanagedType.LPUTF8Str)] string path,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string text);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_AddAiProgramMover(int program, out ulong mover);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_StepAi(int ticks);

        // Working runs the reload task with "ticks" 9, and "speed" when `speed` is not null.
        private static string Working(string? speed) =>
            "{ \"root\": { \"id\": 1, \"name\": \"Working\", \"tasks\": [ { \"name\": " +
            "\"BindingTest.Reload.Arguments\", \"arguments\": { \"ticks\": 9" +
            (speed != null ? ", \"speed\": " + speed : "") + " } } ] } }";

        private static void Step(int ticks)
        {
            Assert.That(GE_TestScene_StepAi(ticks), Is.EqualTo(0));
        }

        /// <summary>New code that adds an argument with a default keeps the running task, which reads the default at
        /// its next tick; new code that adds an argument with no default stops the program, and the program runs again
        /// with the value when its file gives the argument.</summary>
        [Test]
        public void HotReloadThatAddsAnArgumentKeepsOrStopsTheTask()
        {
            var calls = new List<string>();
            AppDomain.CurrentDomain.SetData(AiReloadArguments.CallsKey, calls);
            string path = Path.Combine(TestContext.CurrentContext.WorkDirectory, "reload-arguments.scribe");
            AssemblyLoadContext first = LoadCopy("First", 1);
            Assert.That(GE_TestScene_LoadAiTreeFile(path, Working(null), out int program), Is.EqualTo(0));
            Assert.That(GE_TestScene_AddAiProgramMover(program, out _), Is.EqualTo(0));
            Step(2);
            Assert.That(calls, Is.EqualTo(new[] { "tick 9", "tick 9" }));

            AssemblyLoadContext second = LoadCopy("Second", 2);
            first.Unload();
            calls.Clear();
            Step(2);
            Assert.That(calls, Is.EqualTo(new[] { "tick 9 1.5", "tick 9 1.5" }), "the running task reads the default");

            AssemblyLoadContext third = LoadCopy("Third", 3);
            second.Unload();
            calls.Clear();
            Step(2);
            Assert.That(calls, Is.Empty, "the file gives no speed, so the program does not run");

            Assert.That(GE_TestScene_RewriteAiTreeFile(path, Working("4")), Is.EqualTo(0));
            Step(2);
            Assert.That(calls, Is.EqualTo(new[] { "tick 9 1.5 4", "tick 9 1.5 4" }));
            s_LiveCopies.Add(third);
        }

        // A copy of this assembly in a collectible context, as a hot reload loads the new code, whose
        // AiReloadArguments.Register registers the reload task with the arguments of `version`.
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static AssemblyLoadContext LoadCopy(string name, int version)
        {
            var context = new AssemblyLoadContext("AiReloadArguments." + name, isCollectible: true);
            Assembly copy = context.LoadFromAssemblyPath(typeof(AiReloadArguments).Assembly.Location);
            MethodInfo register =
                copy.GetType(typeof(AiReloadArguments).FullName!)!.GetMethod(nameof(AiReloadArguments.Register))!;
            register.Invoke(null, new object[] { version });
            return context;
        }
    }
}
