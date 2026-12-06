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
    /// C# classes give the AI an input, a condition and an event through the real GameEngine.Native: they drive
    /// state-tree programs of the scene world, the C# input gives the column of its native twin, an exception is
    /// reported with the class and the method while the tick goes on, and a hot reload keeps the names that the new
    /// code registers and removes the others. The names register as the generated module initializers register them
    /// (AiScriptNames); BindingTestScene (Tests/ScriptBindings) compiles the programs and runs the AI ticks.
    /// </summary>
    [NonParallelizable]
    public class AiScriptNamesBindingTests
    {
        private const string kScene = "BindingTestScene";

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_CompileAiTree([MarshalAs(UnmanagedType.LPUTF8Str)] string text,
            out int program);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_AddAiProgramMover(int program, out ulong mover);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_StepAi(int ticks);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_ReadAiTwinColumns(uint count, float[] native, float[] managed);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_ReadAiInputColumn([MarshalAs(UnmanagedType.LPUTF8Str)] string input,
            uint count, float[] values, ulong[] entities);

        // Idle moves to Alert when BindingTest.Cs.Ready holds, and to Pinged on the event BindingTest.Cs.Ping.
        private const string kWatch = """
            { "root": { "id": 1, "name": "Watch", "children": [
              { "id": 2, "name": "Idle", "tasks": ["BindingTest.Hold"], "transitions": [
                { "to": 3, "on": "condition", "condition": "BindingTest.Cs.Ready" },
                { "to": 4, "on": "event", "event": "BindingTest.Cs.Ping" } ] },
              { "id": 3, "name": "Alert", "tasks": ["BindingTest.Hold"] },
              { "id": 4, "name": "Pinged", "tasks": ["BindingTest.Hold"] } ] } }
            """;

        // Flee scores `input`, Stay scores BindingTest.Half (0.5 for every entity).
        private static string Choose(string input) => """
            { "root": { "id": 1, "name": "Choose", "policy": "utility", "children": [
              { "id": 2, "name": "Flee", "tasks": ["BindingTest.Hold"],
                "option": { "considerations": [ { "input": "INPUT", "curve": { "preset": "linear" } } ] } },
              { "id": 3, "name": "Stay", "tasks": ["BindingTest.Hold"],
                "option": { "considerations": [ { "input": "BindingTest.Half", "curve": { "preset": "linear" } } ] } } ] } }
            """.Replace("INPUT", input);

        // Idle moves to Alert when `condition` holds.
        private static string Wait(string condition) => """
            { "root": { "id": 1, "name": "Wait", "children": [
              { "id": 2, "name": "Idle", "tasks": ["BindingTest.Hold"], "transitions": [
                { "to": 3, "on": "condition", "condition": "CONDITION" } ] },
              { "id": 3, "name": "Alert", "tasks": ["BindingTest.Hold"] } ] } }
            """.Replace("CONDITION", condition);

        private static readonly HashSet<Entity> s_Ready = new();
        private static readonly HashSet<Entity> s_Threatened = new();
        private static bool s_Registered;
        // The newer code of the reload test: it stays loaded, so the name it registered stays.
        private static readonly List<AssemblyLoadContext> s_LiveCopies = new();

        /// <summary>The index times a quarter plus the version: the value of the native twin.</summary>
        public static class TwinInput
        {
            /// <summary>The value of one entity.</summary>
            public static float Read(Entity agent)
            {
                ulong bits = Unsafe.As<Entity, ulong>(ref Unsafe.AsRef(in agent));
                return (uint)bits * 0.25f + (uint)(bits >> 32);
            }
        }

        /// <summary>1 for an entity that the test threatens, else 0.</summary>
        public static class ThreatInput
        {
            /// <summary>The value of one entity.</summary>
            public static float Read(Entity agent) => s_Threatened.Contains(agent) ? 1f : 0f;
        }

        /// <summary>Holds for an entity that the test made ready.</summary>
        public static class ReadyCondition
        {
            /// <summary>True for one entity that the test made ready.</summary>
            public static bool Test(Entity agent) => s_Ready.Contains(agent);
        }

        /// <summary>The event that a script posts to an entity by name.</summary>
        public static class PingEvent
        {
        }

        /// <summary>An input whose method throws.</summary>
        public static class ThrowingInput
        {
            /// <summary>Throws for every entity.</summary>
            public static float Read(Entity agent) => throw new InvalidOperationException("the input failed");
        }

        /// <summary>A condition that plays an animation on its own entity, which has no Animator, while the AI
        /// decides: the play would add the Animator.</summary>
        public static class PlayingCondition
        {
            /// <summary>Plays an animation on one entity; holds when the play is accepted.</summary>
            public static bool Test(Entity agent)
            {
                AnimatorApi.PlayState(Ecs.PrimaryWorld, agent, "Walk");
                return true;
            }
        }

        /// <summary>A condition whose method throws.</summary>
        public static class ThrowingCondition
        {
            /// <summary>Throws for every entity.</summary>
            public static bool Test(Entity agent) => throw new InvalidOperationException("the condition failed");
        }

        /// <summary>A component that the changing condition tries to add.</summary>
        private struct ChangeProbe
        {
            public int Value;
        }

        /// <summary>A condition that tries to destroy an entity and to add a component to its entity while the AI
        /// decides, and counts each refusal; then it lets the last refusal reach the report.</summary>
        public static class ChangingCondition
        {
            /// <summary>The entity that the condition tries to destroy.</summary>
            public static Entity Target;
            /// <summary>The changes that the world refused.</summary>
            public static int Refused;

            /// <summary>Tries the two changes for one entity; holds for none.</summary>
            public static bool Test(Entity agent)
            {
                WorldHandle world = Ecs.PrimaryWorld;
                try
                {
                    ComponentType<ChangeProbe>.Set(in world, agent, new ChangeProbe { Value = 1 });
                }
                catch (Exception)
                {
                    Refused++;
                }
                try
                {
                    world.DestroyEntity(Target);
                }
                catch (Exception)
                {
                    Refused++;
                    throw;
                }
                return true;
            }
        }

        /// <summary>A generated call starts the standalone engine; then the names register, once per process.</summary>
        [OneTimeSetUp]
        public void RegisterNames()
        {
            Assert.That(Entity.None.IsValid, Is.False);
            Assert.That(RenderLayers.NameOf(RenderLayerMask.Default), Is.EqualTo("Default"));
            if (s_Registered)
                return;
            s_Registered = true;
            _ = ComponentType<ChangeProbe>.CachedId;
            AiScriptNames.RegisterInput(typeof(TwinInput), "BindingTest.Cs.Twin", "", "",
                InputBatch(typeof(TwinInput), "BindingTest.Cs.Twin", TwinInput.Read));
            AiScriptNames.RegisterInput(typeof(ThreatInput), "BindingTest.Cs.Threat", "Threat", "",
                InputBatch(typeof(ThreatInput), "BindingTest.Cs.Threat", ThreatInput.Read));
            AiScriptNames.RegisterCondition(typeof(ReadyCondition), "BindingTest.Cs.Ready",
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0,
                ConditionBatch(typeof(ReadyCondition), "BindingTest.Cs.Ready", ReadyCondition.Test));
            AiScriptNames.RegisterEvent(typeof(PingEvent), "BindingTest.Cs.Ping");
            AiScriptNames.RegisterInput(typeof(ThrowingInput), "BindingTest.Cs.Throws", "", "",
                InputBatch(typeof(ThrowingInput), "BindingTest.Cs.Throws", ThrowingInput.Read));
            AiScriptNames.RegisterCondition(typeof(ThrowingCondition), "BindingTest.Cs.ThrowsCondition",
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0,
                ConditionBatch(typeof(ThrowingCondition), "BindingTest.Cs.ThrowsCondition", ThrowingCondition.Test));
            AiScriptNames.RegisterCondition(typeof(ChangingCondition), "BindingTest.Cs.Changes",
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0,
                ConditionBatch(typeof(ChangingCondition), "BindingTest.Cs.Changes", ChangingCondition.Test));
            AiScriptNames.RegisterCondition(typeof(PlayingCondition), "BindingTest.Cs.Plays",
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0,
                ConditionBatch(typeof(PlayingCondition), "BindingTest.Cs.Plays", PlayingCondition.Test));
        }

        // The batch that the generated code of an [AiInput] class makes: `read` for each entity, 0 and the report for
        // an entity whose read throws.
        private static AiInputBatch InputBatch(Type owner, string name, Func<Entity, float> read) =>
            (agents, values) =>
            {
                for (int index = 0; index < agents.Length; index++)
                {
                    try
                    {
                        values[index] = read(agents[index]);
                    }
                    catch (Exception exception)
                    {
                        values[index] = 0f;
                        AiScriptNames.ReportException(owner, "input", name, exception);
                    }
                }
            };

        // The batch that the generated code of an [AiCondition] class makes, like InputBatch.
        private static AiConditionBatch ConditionBatch(Type owner, string name, Func<Entity, bool> test) =>
            (agents, _, _, holds) =>
            {
                for (int index = 0; index < agents.Length; index++)
                {
                    try
                    {
                        holds[index] = test(agents[index]);
                    }
                    catch (Exception exception)
                    {
                        holds[index] = false;
                        AiScriptNames.ReportException(owner, "condition", name, exception);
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

        /// <summary>The C# condition moves the entity it holds for to Alert, the C# event moves the entity it is posted
        /// to to Pinged, and the C# input makes the entity it scores 1 choose Flee over Stay.</summary>
        [Test]
        public void CsConditionEventAndInputDriveTheirPrograms()
        {
            int watch = Compile(kWatch);
            int choose = Compile(Choose("BindingTest.Cs.Threat"));
            Entity ready = AddMover(watch);
            Entity pinged = AddMover(watch);
            Entity idle = AddMover(watch);
            Entity fleeing = AddMover(choose);
            Entity staying = AddMover(choose);
            s_Ready.Add(ready);
            s_Threatened.Add(fleeing);
            Step(2);

            Assert.That(pinged.Ai.PostEvent("BindingTest.Cs.Ping", Entity.None), Is.True);
            Step(1);

            Assert.That(ready.Ai.GetActiveState(), Is.EqualTo("Alert"));
            Assert.That(pinged.Ai.GetActiveState(), Is.EqualTo("Pinged"));
            Assert.That(idle.Ai.GetActiveState(), Is.EqualTo("Idle"));
            Assert.That(fleeing.Ai.GetActiveState(), Is.EqualTo("Flee"));
            Assert.That(staying.Ai.GetActiveState(), Is.EqualTo("Stay"));
        }

        /// <summary>The C# input gives, for the same entities, the column of its native twin.</summary>
        [Test]
        public void CsInputGivesTheColumnOfItsNativeTwin()
        {
            var native = new float[64];
            var managed = new float[64];
            Array.Fill(managed, -1f);

            Assert.That(GE_TestScene_ReadAiTwinColumns(64, native, managed), Is.EqualTo(0));

            Assert.That(native.Sum(), Is.GreaterThan(0f));
            Assert.That(managed, Is.EqualTo(native));
        }

        /// <summary>The batch that the generator makes for an [AiInput] class gives 0 to each entity whose method throws
        /// and keeps the value of each other entity of the batch; the throw is reported once.</summary>
        [Test]
        public void GeneratedBatchGivesZeroToTheEntityThatThrowsAndKeepsTheOthers()
        {
            const uint kCount = 16;
            var values = new float[kCount];
            var entities = new ulong[kCount];
            Array.Fill(values, -1f);
            TextWriter console = Console.Out;
            var report = new StringWriter();
            Console.SetOut(report);
            try
            {
                Assert.That(GE_TestScene_ReadAiInputColumn("BindingTest.Cs.Generated", kCount, values, entities),
                    Is.EqualTo(0));
            }
            finally
            {
                Console.SetOut(console);
            }

            int thrown = 0;
            for (int row = 0; row < kCount; row++)
            {
                uint index = (uint)entities[row];
                if (index % 2 == 1)
                {
                    thrown++;
                    Assert.That(values[row], Is.EqualTo(0f), $"row {row}");
                }
                else
                {
                    Assert.That(values[row], Is.EqualTo(index * 0.25f + 1f), $"row {row}");
                }
            }
            Assert.That(thrown, Is.GreaterThan(0));
            Assert.That(thrown, Is.LessThan(kCount));
            Assert.That(CountOf(report.ToString(), "AiGeneratedInput.Read"), Is.EqualTo(1), report.ToString());
        }

        /// <summary>A C# condition that plays an animation on an entity with no Animator while the AI decides: the
        /// add of the Animator is refused, the animator call fails as a script call fails (no native throw reaches
        /// the method), the batch gives false and the report shows once.</summary>
        [Test]
        public void CsConditionThatPlaysAnAnimationIsRefusedAndReportedOnce()
        {
            int wait = Compile(Wait("BindingTest.Cs.Plays"));
            Entity first = AddMover(wait);
            Entity second = AddMover(wait);
            TextWriter console = Console.Out;
            var report = new StringWriter();
            Console.SetOut(report);
            try
            {
                Step(2);
            }
            finally
            {
                Console.SetOut(console);
            }

            string text = report.ToString();
            Assert.That(first.Ai.GetActiveState(), Is.EqualTo("Idle"));
            Assert.That(second.Ai.GetActiveState(), Is.EqualTo("Idle"));
            Assert.That(CountOf(text, "PlayingCondition.Test"), Is.EqualTo(1), text);
            Assert.That(text, Does.Contain("System.InvalidOperationException: Animator PlayState failed"), text);
        }

        /// <summary>An input and a condition that throw are reported once each, with the class and the method; the AI
        /// reads 0 and false for them, and the ticks go on.</summary>
        [Test]
        public void CsExceptionIsReportedWithTheClassAndTheMethodAndTheTickGoesOn()
        {
            int choose = Compile(Choose("BindingTest.Cs.Throws"));
            int wait = Compile(Wait("BindingTest.Cs.ThrowsCondition"));
            Entity chooser = AddMover(choose);
            Entity waiter = AddMover(wait);
            TextWriter console = Console.Out;
            var report = new StringWriter();
            Console.SetOut(report);
            try
            {
                Step(3);
            }
            finally
            {
                Console.SetOut(console);
            }

            string text = report.ToString();
            Assert.That(CountOf(text, "ThrowingInput.Read"), Is.EqualTo(1), text);
            Assert.That(CountOf(text, "ThrowingCondition.Test"), Is.EqualTo(1), text);
            Assert.That(text, Does.Contain("The input 'BindingTest.Cs.Throws'"));
            Assert.That(text, Does.Contain("System.InvalidOperationException: the input failed"));
            Assert.That(chooser.Ai.GetActiveState(), Is.EqualTo("Stay"));
            Assert.That(waiter.Ai.GetActiveState(), Is.EqualTo("Idle"));
        }

        /// <summary>A C# condition that destroys an entity and adds a component while the AI decides is refused: the
        /// entity and the components stay, the entities stay in Idle, and the one report states the read rule.</summary>
        [Test]
        public void CsConditionThatChangesTheWorldIsRefusedAndTheAiStaysConsistent()
        {
            int wait = Compile(Wait("BindingTest.Cs.Changes"));
            Entity first = AddMover(wait);
            Entity second = AddMover(wait);
            WorldHandle world = Ecs.PrimaryWorld;
            ChangingCondition.Target = world.CreateEmptyEntity("AiScriptNamesBindingTests.Target");
            ChangingCondition.Refused = 0;
            TextWriter console = Console.Out;
            var report = new StringWriter();
            Console.SetOut(report);
            try
            {
                Step(2);
            }
            finally
            {
                Console.SetOut(console);
            }
            ChunkQueryNative.FlushDeferredCommands(world.Handle);

            string text = report.ToString();
            Assert.That(world.IsEntityValid(ChangingCondition.Target), Is.True);
            Assert.That(world.HasComponent(first, ComponentType<ChangeProbe>.CachedId), Is.False);
            Assert.That(world.HasComponent(second, ComponentType<ChangeProbe>.CachedId), Is.False);
            Assert.That(ChangingCondition.Refused, Is.GreaterThanOrEqualTo(4));
            Assert.That(first.Ai.GetActiveState(), Is.EqualTo("Idle"));
            Assert.That(second.Ai.GetActiveState(), Is.EqualTo("Idle"));
            Assert.That(CountOf(text, "ChangingCondition.Test"), Is.EqualTo(1), text);
            Assert.That(text, Does.Contain("only reads: while the AI decides"));
            world.DestroyEntity(ChangingCondition.Target);
            ChunkQueryNative.FlushDeferredCommands(world.Handle);
        }

        /// <summary>A hot reload: the newer code registers BindingTest.Reload.Kept again and drops
        /// BindingTest.Reload.Dropped. When the older code unloads, a program can still name the kept input and no
        /// longer the dropped one, and nothing holds the older code.</summary>
        [Test]
        public void HotReloadKeepsTheNamesThatTheNewCodeRegistersAndRemovesTheOthers()
        {
            string kept = Choose("BindingTest.Reload.Kept");
            string dropped = Choose("BindingTest.Reload.Dropped");
            WeakReference older = LoadAndUnloadOlderCode(dropped);

            Assert.That(GE_TestScene_CompileAiTree(kept, out _), Is.EqualTo(0));
            Assert.That(GE_TestScene_CompileAiTree(dropped, out _), Is.EqualTo(-1));
            for (int attempt = 0; attempt < 10 && older.IsAlive; attempt++)
            {
                GC.Collect();
                GC.WaitForPendingFinalizers();
            }
            Assert.That(older.IsAlive, Is.False);
        }

        // Loads the older code, which registers both names, and the newer code, which registers the kept one; then
        // unloads the older code as a hot reload does. Returns a weak reference to the older code's context.
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static WeakReference LoadAndUnloadOlderCode(string dropped)
        {
            AssemblyLoadContext older = LoadCopy("Older", includeDropped: true);
            Assert.That(GE_TestScene_CompileAiTree(dropped, out _), Is.EqualTo(0));
            s_LiveCopies.Add(LoadCopy("Newer", includeDropped: false));
            older.Unload();
            return new WeakReference(older);
        }

        // A copy of this assembly in a collectible context, as a hot reload loads the new code, whose
        // AiReloadNames.Register registers the reload test's names.
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static AssemblyLoadContext LoadCopy(string name, bool includeDropped)
        {
            var context = new AssemblyLoadContext("AiReload." + name, isCollectible: true);
            Assembly copy = context.LoadFromAssemblyPath(typeof(AiReloadNames).Assembly.Location);
            MethodInfo register = copy.GetType(typeof(AiReloadNames).FullName!)!.GetMethod(nameof(AiReloadNames.Register))!;
            register.Invoke(null, new object[] { includeDropped });
            return context;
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
