using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using GameEngine.ECS;
using GameEngine.ECS.Internal;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// C# classes give a state-tree program a task through the real GameEngine.Native: the generated task completes one
    /// AI tick after its native twin, a task posts an event by name that a transition fires on, a hot reload keeps a
    /// running task and its memory, and an exception fails only its row and is reported once with the class and the
    /// method. BindingTestScene (Tests/ScriptBindings) compiles the programs and runs the AI ticks.
    /// </summary>
    [NonParallelizable]
    public class AiScriptTaskBindingTests
    {
        private const string kScene = "BindingTestScene";

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_CompileAiTree([MarshalAs(UnmanagedType.LPUTF8Str)] string text,
            out int program);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_AddAiProgramMover(int program, out ulong mover);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_StepAi(int ticks);

        // Trying runs `task`; it moves to Done when the task succeeds and to Failed when it fails.
        private static string Try(string task) => """
            { "root": { "id": 1, "name": "Root", "children": [
              { "id": 2, "name": "Trying", "tasks": ["TASK"], "transitions": [
                { "to": 3, "on": "completion", "result": "succeeded" },
                { "to": 4, "on": "completion", "result": "failed" } ] },
              { "id": 3, "name": "Done", "tasks": ["BindingTest.Hold"] },
              { "id": 4, "name": "Failed", "tasks": ["BindingTest.Hold"] } ] } }
            """.Replace("TASK", task);

        // Calling runs BindingTest.Cs.Shout, and moves to Heard on the event it posts.
        private const string kShout = """
            { "root": { "id": 1, "name": "Root", "children": [
              { "id": 2, "name": "Calling", "tasks": ["BindingTest.Cs.Shout"], "transitions": [
                { "to": 3, "on": "event", "event": "BindingTest.Cs.Shouted" } ] },
              { "id": 3, "name": "Heard", "tasks": ["BindingTest.Hold"] } ] } }
            """;

        private static bool s_Registered;
        // The copies of this assembly that the reload test keeps loaded.
        private static readonly List<AssemblyLoadContext> s_LiveCopies = new();

        /// <summary>Posts BindingTest.Cs.Shouted to its own entity, and an event of a name that no code
        /// registered.</summary>
        public static class ShoutTask
        {
            /// <summary>What PostEvent returned for the name that no code registered.</summary>
            public static bool UnknownAccepted = true;

            /// <summary>Posts the two events.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context)
            {
                UnknownAccepted = context.PostEvent("BindingTest.Cs.NoSuchEvent", context.Agent);
                context.PostEvent("BindingTest.Cs.Shouted", context.Agent, 7);
                return AiTaskStatus.Running;
            }
        }

        /// <summary>The event of ShoutTask.</summary>
        public static class ShoutedEvent
        {
        }

        /// <summary>Posts BindingTest.Reload.Event, whose class a copy of this assembly provides, to its own
        /// entity.</summary>
        public static class ReloadEventPoster
        {
            /// <summary>What each PostEvent returned, in call order.</summary>
            public static readonly List<bool> Accepted = new();

            /// <summary>Posts the event.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context)
            {
                Accepted.Add(context.PostEvent("BindingTest.Reload.Event", context.Agent));
                return AiTaskStatus.Running;
            }
        }

        /// <summary>A task whose Tick throws.</summary>
        public static class ThrowingTick
        {
            /// <summary>Throws for every entity.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context) =>
                throw new InvalidOperationException("the tick failed");
        }

        /// <summary>A task whose Enter throws; its Tick counts its calls.</summary>
        public static class ThrowingEnter
        {
            /// <summary>The calls of Tick.</summary>
            public static int Ticks;

            /// <summary>Throws for every entity.</summary>
            public static void Enter(in AiTaskContext context) => throw new InvalidOperationException("the enter failed");

            /// <summary>Counts the call.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context)
            {
                Ticks++;
                return AiTaskStatus.Running;
            }
        }

        /// <summary>A task that succeeds at its first tick and whose Exit throws.</summary>
        public static class ThrowingExit
        {
            /// <summary>Succeeds.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context) => AiTaskStatus.Succeeded;

            /// <summary>Throws for every entity.</summary>
            public static void Exit(in AiTaskContext context, AiTaskExitReason reason) =>
                throw new InvalidOperationException("the exit failed");
        }

        /// <summary>A task that tries to destroy an entity while the AI runs, and counts the refusals.</summary>
        public static class ChangingTask
        {
            /// <summary>The entity that the task tries to destroy.</summary>
            public static Entity Target;
            /// <summary>The destroys that the world refused.</summary>
            public static int Refused;

            /// <summary>Tries the destroy.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context)
            {
                try
                {
                    Ecs.PrimaryWorld.DestroyEntity(Target);
                }
                catch (Exception)
                {
                    Refused++;
                }
                return AiTaskStatus.Running;
            }
        }

        /// <summary>A generated call starts the standalone engine; then the tasks register, once per process.</summary>
        [OneTimeSetUp]
        public void RegisterTasks()
        {
            Assert.That(Entity.None.IsValid, Is.False);
            if (s_Registered)
                return;
            s_Registered = true;
            AiScriptNames.RegisterEvent(typeof(ShoutedEvent), "BindingTest.Cs.Shouted");
            AiScriptNames.RegisterTask(typeof(ShoutTask), "BindingTest.Cs.Shout", 0,
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0, null,
                TickBatch(typeof(ShoutTask), "BindingTest.Cs.Shout", ShoutTask.Tick), null);
            AiScriptNames.RegisterTask(typeof(ThrowingTick), "BindingTest.Cs.ThrowingTick", 0,
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0, null,
                TickBatch(typeof(ThrowingTick), "BindingTest.Cs.ThrowingTick", ThrowingTick.Tick), null);
            AiScriptNames.RegisterTask(typeof(ThrowingEnter), "BindingTest.Cs.ThrowingEnter", 0,
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0,
                EnterBatch(typeof(ThrowingEnter), "BindingTest.Cs.ThrowingEnter", ThrowingEnter.Enter),
                TickBatch(typeof(ThrowingEnter), "BindingTest.Cs.ThrowingEnter", ThrowingEnter.Tick), null);
            AiScriptNames.RegisterTask(typeof(ThrowingExit), "BindingTest.Cs.ThrowingExit", 0,
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0, null,
                TickBatch(typeof(ThrowingExit), "BindingTest.Cs.ThrowingExit", ThrowingExit.Tick),
                ExitBatch(typeof(ThrowingExit), "BindingTest.Cs.ThrowingExit", ThrowingExit.Exit));
            AiScriptNames.RegisterTask(typeof(ChangingTask), "BindingTest.Cs.Changing", 0,
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0, null,
                TickBatch(typeof(ChangingTask), "BindingTest.Cs.Changing", ChangingTask.Tick), null);
            AiScriptNames.RegisterTask(typeof(ReloadEventPoster), "BindingTest.Cs.ReloadEventPoster", 0,
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0, null,
                TickBatch(typeof(ReloadEventPoster), "BindingTest.Cs.ReloadEventPoster", ReloadEventPoster.Tick), null);
        }

        private delegate AiTaskStatus TickMethod(in AiTaskContext context);
        private delegate void EnterMethod(in AiTaskContext context);
        private delegate void ExitMethod(in AiTaskContext context, AiTaskExitReason reason);

        // The batches that the generated code of an [AiTask] class with no memory makes: the method for each call; a
        // call whose Enter or Tick throws fails, and the method's report.
        private static AiTaskBatch TickBatch(Type owner, string name, TickMethod tick) =>
            calls =>
            {
                for (int index = 0; index < calls.Count; index++)
                {
                    try
                    {
                        calls.SetResult(index, tick(calls.Context(index)));
                    }
                    catch (Exception exception)
                    {
                        calls.SetResult(index, AiTaskStatus.Failed);
                        AiScriptNames.ReportTaskException(owner, name, "Tick", exception);
                    }
                }
            };

        private static AiTaskBatch EnterBatch(Type owner, string name, EnterMethod enter) =>
            calls =>
            {
                for (int index = 0; index < calls.Count; index++)
                {
                    try
                    {
                        enter(calls.Context(index));
                    }
                    catch (Exception exception)
                    {
                        calls.SetResult(index, AiTaskStatus.Failed);
                        AiScriptNames.ReportTaskException(owner, name, "Enter", exception);
                    }
                }
            };

        private static AiTaskBatch ExitBatch(Type owner, string name, ExitMethod exit) =>
            calls =>
            {
                for (int index = 0; index < calls.Count; index++)
                {
                    try
                    {
                        exit(calls.Context(index), calls.Reason(index));
                    }
                    catch (Exception exception)
                    {
                        AiScriptNames.ReportTaskException(owner, name, "Exit", exception);
                    }
                }
            };

        private static int Compile(string text)
        {
            Assert.That(GE_TestScene_CompileAiTree(text, out int program), Is.EqualTo(0), text);
            return program;
        }

        private static Entity AddMover(int program)
        {
            Assert.That(GE_TestScene_AddAiProgramMover(program, out ulong id), Is.EqualTo(0));
            return Entity.FromBits(id);
        }

        private static void Step(int ticks)
        {
            Assert.That(GE_TestScene_StepAi(ticks), Is.EqualTo(0));
        }

        // Steps the AI ticks of `action` with the console report captured, and returns the report.
        private static string Reported(Action action)
        {
            TextWriter console = Console.Out;
            var report = new StringWriter();
            Console.SetOut(report);
            try
            {
                action();
            }
            finally
            {
                Console.SetOut(console);
            }
            return report.ToString();
        }

        /// <summary>The generated C# task runs in a state, keeps its memory from tick to tick, and its state completes
        /// one AI tick after the state of its native twin.</summary>
        [Test]
        public void GeneratedTaskCompletesOneAiTickAfterItsNativeTwin()
        {
            Entity managed = AddMover(Compile(Try("BindingTest.Cs.Rest")));
            Entity native = AddMover(Compile(Try("BindingTest.Count")));
            int managedDone = -1;
            int nativeDone = -1;
            for (int tick = 0; tick < 12 && managedDone < 0; tick++)
            {
                Step(1);
                if (nativeDone < 0 && native.Ai.GetActiveState() == "Done")
                    nativeDone = tick;
                if (managedDone < 0 && managed.Ai.GetActiveState() == "Done")
                    managedDone = tick;
            }

            Assert.That(nativeDone, Is.GreaterThanOrEqualTo((int)AiGeneratedTask.RestTicks));
            Assert.That(managedDone, Is.EqualTo(nativeDone + 1));
        }

        /// <summary>A C# task posts an event by name and the transition of its state fires on it; a name that no code
        /// registered is refused.</summary>
        [Test]
        public void CsTaskPostsAnEventThatATransitionFiresOn()
        {
            Entity mover = AddMover(Compile(kShout));
            ShoutTask.UnknownAccepted = true;

            Step(2);

            Assert.That(mover.Ai.GetActiveState(), Is.EqualTo("Heard"));
            Assert.That(ShoutTask.UnknownAccepted, Is.False);
        }

        /// <summary>A hot reload: new code that registers the task again keeps the running instance and its memory with
        /// no Enter; new code that drops the class stops the program with no call; code that has the class again goes
        /// on with the old memory and no Enter.</summary>
        [Test]
        public void HotReloadKeepsARunningTaskAndItsMemory()
        {
            AppDomain.CurrentDomain.SetData(AiReloadTask.CallsKey, new List<string>());
            AssemblyLoadContext older = LoadCopy("Older", include: true);
            Entity mover = AddMover(Compile("""{ "root": { "id": 1, "name": "Working", "tasks": ["BindingTest.Reload.Task"] } }"""));
            Step(2);
            AssemblyLoadContext newer = LoadCopy("Newer", include: true);
            older.Unload();
            Step(1);
            AssemblyLoadContext dropping = LoadCopy("Dropping", include: false);
            newer.Unload();
            Step(2);
            s_LiveCopies.Add(dropping);
            s_LiveCopies.Add(LoadCopy("Back", include: true));
            Step(1);

            var calls = (List<string>)AppDomain.CurrentDomain.GetData(AiReloadTask.CallsKey)!;
            Assert.That(calls, Is.EqualTo(new[] { "enter", "tick 1", "tick 2", "tick 3", "tick 4" }));
            Assert.That(mover.Ai.GetActiveState(), Is.EqualTo("Working"));
        }

        // A copy of this assembly in a collectible context, as a hot reload loads the new code, whose
        // AiReloadTask.Register registers the reload test's task.
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static AssemblyLoadContext LoadCopy(string name, bool include)
        {
            var context = new AssemblyLoadContext("AiReloadTask." + name, isCollectible: true);
            Assembly copy = context.LoadFromAssemblyPath(typeof(AiReloadTask).Assembly.Location);
            MethodInfo register = copy.GetType(typeof(AiReloadTask).FullName!)!.GetMethod(nameof(AiReloadTask.Register))!;
            register.Invoke(null, new object[] { include });
            return context;
        }

        /// <summary>A C# task posts an event whose class a copy of the code provides: true while that code is loaded,
        /// false after it unloads and no new code provides the class.</summary>
        [Test]
        public void PostOfAnEventWhoseCodeUnloadedIsRefused()
        {
            ReloadEventPoster.Accepted.Clear();
            WeakReference eventCode = LoadEventCodeAndPost();
            for (int attempt = 0; attempt < 10 && eventCode.IsAlive; attempt++)
            {
                GC.Collect();
                GC.WaitForPendingFinalizers();
            }
            Step(1);

            Assert.That(ReloadEventPoster.Accepted, Is.EqualTo(new[] { true, false }));
        }

        // Loads a copy whose AiReloadTask.RegisterEvent registers the event, posts it in one AI tick, then unloads the
        // copy as a hot reload does. Returns a weak reference to the copy's context.
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static WeakReference LoadEventCodeAndPost()
        {
            var context = new AssemblyLoadContext("AiReloadTask.Event", isCollectible: true);
            Assembly copy = context.LoadFromAssemblyPath(typeof(AiReloadTask).Assembly.Location);
            copy.GetType(typeof(AiReloadTask).FullName!)!.GetMethod(nameof(AiReloadTask.RegisterEvent))!
                .Invoke(null, null);
            AddMover(Compile(Try("BindingTest.Cs.ReloadEventPoster")));
            Step(1);
            context.Unload();
            return new WeakReference(context);
        }

        /// <summary>An exception in Tick fails its row and is reported once with the class and the method; an exception
        /// in Enter fails the task with no tick; an exception in Exit changes nothing.</summary>
        [Test]
        public void CsTaskExceptionFailsItsRowAndIsReportedOnce()
        {
            Entity tick = AddMover(Compile(Try("BindingTest.Cs.ThrowingTick")));
            Entity secondTick = AddMover(Compile(Try("BindingTest.Cs.ThrowingTick")));
            Entity enter = AddMover(Compile(Try("BindingTest.Cs.ThrowingEnter")));
            Entity exit = AddMover(Compile(Try("BindingTest.Cs.ThrowingExit")));
            ThrowingEnter.Ticks = 0;

            string text = Reported(() => Step(3));

            Assert.That(tick.Ai.GetActiveState(), Is.EqualTo("Failed"));
            Assert.That(secondTick.Ai.GetActiveState(), Is.EqualTo("Failed"));
            Assert.That(enter.Ai.GetActiveState(), Is.EqualTo("Failed"));
            Assert.That(ThrowingEnter.Ticks, Is.EqualTo(0));
            Assert.That(exit.Ai.GetActiveState(), Is.EqualTo("Done"));
            Assert.That(CountOf(text, "ThrowingTick.Tick"), Is.EqualTo(1), text);
            Assert.That(CountOf(text, "ThrowingEnter.Enter"), Is.EqualTo(1), text);
            Assert.That(CountOf(text, "ThrowingExit.Exit"), Is.EqualTo(1), text);
            Assert.That(text, Does.Contain("The task 'BindingTest.Cs.ThrowingTick'"));
            Assert.That(text, Does.Contain("System.InvalidOperationException: the tick failed"));
            Assert.That(text, Does.Contain("The AI exits the task as it does without the exception"));
        }

        /// <summary>A C# task that destroys an entity while the AI runs is refused: the entity stays, and the task
        /// goes on.</summary>
        [Test]
        public void CsTaskThatChangesTheWorldIsRefused()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            ChangingTask.Target = world.CreateEmptyEntity("AiScriptTaskBindingTests.Target");
            ChangingTask.Refused = 0;
            Entity mover = AddMover(Compile(Try("BindingTest.Cs.Changing")));

            Step(2);
            ChunkQueryNative.FlushDeferredCommands(world.Handle);

            Assert.That(world.IsEntityValid(ChangingTask.Target), Is.True);
            Assert.That(ChangingTask.Refused, Is.EqualTo(2));
            Assert.That(mover.Ai.GetActiveState(), Is.EqualTo("Trying"));
            world.DestroyEntity(ChangingTask.Target);
            ChunkQueryNative.FlushDeferredCommands(world.Handle);
        }

        private static int CountOf(string text, string part)
        {
            int count = 0;
            for (int at = text.IndexOf(part, StringComparison.Ordinal); at >= 0;
                 at = text.IndexOf(part, at + part.Length, StringComparison.Ordinal))
                count++;
            return count;
        }
    }
}
