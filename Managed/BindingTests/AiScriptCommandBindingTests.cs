using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using GameEngine.ECS;
using GameEngine.ECS.Internal;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// C# AI commands through the real GameEngine.Native, with the programs and the AI ticks of BindingTestScene
    /// (Tests/ScriptBindings). AiScriptCommandReloadBindingTests holds the hot reload.
    /// </summary>
    [NonParallelizable]
    public class AiScriptCommandBindingTests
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
        private static extern int GE_TestScene_SetAiDestroyTarget(ulong target);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_TakeAiEaten(out int eaten);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_AiOrderDataLayout(out uint size, out uint targetOffset,
            out uint argumentOffset);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_RunAiCommandInOtherWorld(
            [MarshalAs(UnmanagedType.LPUTF8Str)] string command, int ticks);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_RegisterAiModuleCommand(
            [MarshalAs(UnmanagedType.LPUTF8Str)] string command);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_RetireAiModule();

        // The most AI entities that the test of the loop adds to find one before the native one in entity order.
        private const int kMostActAgents = 64;

        private static readonly AssetGuid s_GuardId = AssetGuid.Parse("1a7e3c90-4b2d-4e61-9f08-7c6b5a493827");

        private static bool s_Registered;
        // The AI entities of the running test; the test's end destroys them, so their tasks give no order in another test.
        private static readonly List<Entity> s_Movers = new();

        private struct AddedProbe
        {
            public int Value;
        }

        private struct RemovedProbe
        {
            public int Value;
        }

        private struct SharedData
        {
            public int Value;
        }

        // The struct of a class of another assembly that takes the name of BindingTest.Cs.Shared.
        private struct OtherData
        {
        }

        // A struct of the size of AiOrderData, for the class that takes the name of a removed native command.
        private readonly record struct SwappedData(int First, int Second, int Third, int Fourth);

        // More bytes than the record of an order holds.
        [StructLayout(LayoutKind.Sequential, Size = 80)]
        private struct HugeData
        {
            public int First;
        }

        /// <summary>Gives a command of a name that no code provides, and records what IssueCommand returned.</summary>
        public static class AskUnknown
        {
            /// <summary>What each IssueCommand returned.</summary>
            public static readonly List<bool> Given = new();

            /// <summary>Gives the order.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context)
            {
                Given.Add(context.IssueCommand("BindingTest.Cs.NoSuchCommand"));
                return AiTaskStatus.Running;
            }
        }

        /// <summary>Gives Strike with AiOrderData, which is not its data.</summary>
        public static class AskWrongData
        {
            /// <summary>What each IssueCommand returned.</summary>
            public static readonly List<bool> Given = new();

            /// <summary>Gives the order.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context)
            {
                Given.Add(context.IssueCommand("BindingTest.Cs.Strike",
                    new AiOrderData { Target = context.Agent, Argument = 2 }));
                return AiTaskStatus.Running;
            }
        }

        /// <summary>Gives BindingTest.Cs.Shared, whose name a class of another assembly also takes.</summary>
        public static class AskShared
        {
            /// <summary>What each IssueCommand returned.</summary>
            public static readonly List<bool> Given = new();

            /// <summary>The data of each order that Apply got.</summary>
            public static readonly List<int> Applied = new();

            /// <summary>Gives the order.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context)
            {
                Given.Add(context.IssueCommand("BindingTest.Cs.Shared", new SharedData { Value = 5 }));
                return AiTaskStatus.Running;
            }

            /// <summary>The batch of the command's Apply: records the data of each order.</summary>
            public static void ApplyBatch(AiCommandCalls calls)
            {
                for (int index = 0; index < calls.Count; index++)
                    Applied.Add(calls.Data<SharedData>(index).Value);
            }
        }

        /// <summary>Gives the native command BindingTest.Eat with AiOrderData.</summary>
        public static class AskEat
        {
            /// <summary>What each IssueCommand returned.</summary>
            public static readonly List<bool> Given = new();

            /// <summary>Gives the order.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context)
            {
                Given.Add(context.IssueCommand("BindingTest.Eat", new AiOrderData { Target = context.Agent, Argument = 3 }));
                return AiTaskStatus.Running;
            }
        }

        /// <summary>Gives BindingTest.Cs.Swapped with AiOrderData: first a native command, then a C# class takes the
        /// name.</summary>
        public static class AskSwapped
        {
            /// <summary>What each IssueCommand returned.</summary>
            public static readonly List<bool> Given = new();

            /// <summary>The third field of the data of each order that the C# Apply got.</summary>
            public static readonly List<int> Applied = new();

            /// <summary>Gives the order.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context)
            {
                Given.Add(context.IssueCommand("BindingTest.Cs.Swapped",
                    new AiOrderData { Target = context.Agent, Argument = 3 }));
                return AiTaskStatus.Running;
            }

            /// <summary>The batch of the C# Apply: records the data of each order.</summary>
            public static void ApplyBatch(AiCommandCalls calls)
            {
                for (int index = 0; index < calls.Count; index++)
                    Applied.Add(calls.Data<SwappedData>(index).Third);
            }
        }

        /// <summary>Gives Strike with a struct that no record of an order holds, then with its own data.</summary>
        public static class AskHuge
        {
            /// <summary>What each IssueCommand returned.</summary>
            public static readonly List<bool> Given = new();

            /// <summary>Gives the two orders.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context)
            {
                Given.Add(context.IssueCommand("BindingTest.Cs.Strike", new HugeData { First = 1 }));
                Given.Add(context.IssueCommand("BindingTest.Cs.Strike",
                    new AiGeneratedCommand.Strike.Data { Target = context.Agent, Amount = 3 }));
                return AiTaskStatus.Running;
            }
        }

        private delegate AiTaskStatus TickMethod(in AiTaskContext context);

        // The batch that the generated code of an [AiTask] class with no memory and only a Tick makes.
        private static AiTaskBatch TickBatch(TickMethod tick) =>
            calls =>
            {
                for (int index = 0; index < calls.Count; index++)
                    calls.SetResult(index, tick(calls.Context(index)));
            };

        /// <summary>A generated call starts the standalone engine; then the tasks register, once per process.</summary>
        [OneTimeSetUp]
        public void RegisterTasks()
        {
            Assert.That(Entity.None.IsValid, Is.False);
            if (s_Registered)
                return;
            s_Registered = true;
            AiScriptNames.RegisterTask(typeof(AskUnknown), "BindingTest.Cs.AskUnknown", 0,
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0, null,
                TickBatch(AskUnknown.Tick), null);
            AiScriptNames.RegisterTask(typeof(AskWrongData), "BindingTest.Cs.AskWrongData", 0,
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0, null,
                TickBatch(AskWrongData.Tick), null);
            AiScriptNames.RegisterTask(typeof(AskShared), "BindingTest.Cs.AskShared", 0,
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0, null,
                TickBatch(AskShared.Tick), null);
            AiScriptNames.RegisterTask(typeof(AskHuge), "BindingTest.Cs.AskHuge", 0,
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0, null, TickBatch(AskHuge.Tick),
                null);
            AiScriptNames.RegisterTask(typeof(AskEat), "BindingTest.Cs.AskEat", 0,
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0, null, TickBatch(AskEat.Tick),
                null);
            AiScriptNames.RegisterTask(typeof(AskSwapped), "BindingTest.Cs.AskSwapped", 0,
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0, null,
                TickBatch(AskSwapped.Tick), null);
            AiScriptNames.RegisterCommand(typeof(AskShared), "BindingTest.Cs.Shared", typeof(SharedData), sizeof(int),
                AskShared.ApplyBatch);
            // A class of another assembly (here NUnit's) with the same name: the engine refuses it.
            AiScriptNames.RegisterCommand(typeof(Assert), "BindingTest.Cs.Shared", typeof(OtherData), 1,
                AskShared.ApplyBatch);
        }

        /// <summary>Each test starts with empty records and no action.</summary>
        [SetUp]
        public void ClearRecords()
        {
            AiGeneratedCommand.Strike.Applied.Clear();
            AiGeneratedCommand.StrikeTask.Given.Clear();
            AiGeneratedCommand.Act.Applied.Clear();
            AiGeneratedCommand.Act.Action = null;
            AiGeneratedCommand.Throwing.Written.Clear();
            AskUnknown.Given.Clear();
            AskWrongData.Given.Clear();
            AskShared.Given.Clear();
            AskShared.Applied.Clear();
            AskHuge.Given.Clear();
            AskEat.Given.Clear();
            AskSwapped.Given.Clear();
            AskSwapped.Applied.Clear();
        }

        // A program whose one state runs `task`.
        private static int Compile(string task)
        {
            string text = """{ "root": { "id": 1, "name": "Working", "tasks": ["TASK"] } }""".Replace("TASK", task);
            Assert.That(GE_TestScene_CompileAiTree(text, out int program), Is.EqualTo(0), text);
            return program;
        }

        private static Entity AddMover(int program)
        {
            Assert.That(GE_TestScene_AddAiProgramMover(program, out ulong id), Is.EqualTo(0));
            s_Movers.Add(Entity.FromBits(id));
            return Entity.FromBits(id);
        }

        /// <summary>Destroys the AI entities of the test that are still valid.</summary>
        [TearDown]
        public void DestroyMovers()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            foreach (Entity mover in s_Movers)
            {
                if (world.IsEntityValid(mover))
                    world.DestroyEntity(mover);
            }
            ChunkQueryNative.FlushDeferredCommands(world.Handle);
            s_Movers.Clear();
        }

        private static void Step(int ticks)
        {
            Assert.That(GE_TestScene_StepAi(ticks), Is.EqualTo(0));
        }

        // Runs `action` with the console report captured, and returns the report.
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

        private static int CountOf(string text, string part)
        {
            int count = 0;
            for (int at = text.IndexOf(part, StringComparison.Ordinal); at >= 0;
                 at = text.IndexOf(part, at + part.Length, StringComparison.Ordinal))
                count++;
            return count;
        }

        /// <summary>A generated command gets Apply with the data that a generated task gave, in the AI tick of the
        /// order.</summary>
        [Test]
        public void GeneratedCommandGetsTheDataOfAGeneratedTask()
        {
            Entity mover = AddMover(Compile("BindingTest.Cs.StrikeTask"));

            Step(1);

            Assert.That(AiGeneratedCommand.StrikeTask.Given, Is.EqualTo(new[] { true }));
            Assert.That(AiGeneratedCommand.Strike.Applied.Count, Is.EqualTo(1));
            Assert.That(AiGeneratedCommand.Strike.Applied[0].Agent, Is.EqualTo(mover));
            Assert.That(AiGeneratedCommand.Strike.Applied[0].Data.Target, Is.EqualTo(mover));
            Assert.That(AiGeneratedCommand.Strike.Applied[0].Data.Amount, Is.EqualTo(7));
        }

        /// <summary>IssueCommand with a name that no code provides returns false and logs the text once.</summary>
        [Test]
        public void IssueCommandOfANameThatNoCodeProvidesIsRefusedOnce()
        {
            int program = Compile("BindingTest.Cs.AskUnknown");
            AddMover(program);
            AddMover(program);

            string text = Reported(() => Step(3));

            Assert.That(AskUnknown.Given, Is.Not.Empty);
            Assert.That(AskUnknown.Given, Has.All.False);
            Assert.That(CountOf(text, "AiTaskContext.IssueCommand: no loaded code provides the command " +
                                      "'BindingTest.Cs.NoSuchCommand', so the order is dropped. Add a class with " +
                                      "[AiCommand(\"BindingTest.Cs.NoSuchCommand\")]"), Is.EqualTo(1), text);
        }

        /// <summary>IssueCommand with another struct than the command takes returns false and logs the text once.
        /// </summary>
        [Test]
        public void IssueCommandWithAnotherStructIsRefusedOnce()
        {
            int program = Compile("BindingTest.Cs.AskWrongData");
            AddMover(program);
            AddMover(program);

            string text = Reported(() => Step(3));

            Assert.That(AskWrongData.Given, Is.Not.Empty);
            Assert.That(AskWrongData.Given, Has.All.False);
            Assert.That(AiGeneratedCommand.Strike.Applied, Is.Empty);
            Assert.That(CountOf(text, "the command 'BindingTest.Cs.Strike' takes the data " +
                                      "'AiGeneratedCommand.Strike.Data', and the task gave 'AiOrderData', so the order " +
                                      "is dropped"), Is.EqualTo(1), text);
        }

        /// <summary>The C# AiOrderData has the size and the field offsets of GE_AI_OrderData of the C interface.</summary>
        [Test]
        public void OrderDataHasTheLayoutOfTheCInterface()
        {
            Assert.That(GE_TestScene_AiOrderDataLayout(out uint size, out uint targetOffset, out uint argumentOffset),
                Is.EqualTo(0));

            Assert.That(Unsafe.SizeOf<AiOrderData>(), Is.EqualTo((int)size));
            Assert.That(Marshal.OffsetOf<AiOrderData>(nameof(AiOrderData.Target)), Is.EqualTo((nint)targetOffset));
            Assert.That(Marshal.OffsetOf<AiOrderData>(nameof(AiOrderData.Argument)), Is.EqualTo((nint)argumentOffset));
        }

        /// <summary>A C# task gives a native command by its name with AiOrderData, and the native function carries out
        /// the order with its number.</summary>
        [Test]
        public void ACsTaskGivesANativeCommandWithOrderData()
        {
            Assert.That(GE_TestScene_TakeAiEaten(out _), Is.EqualTo(0));
            AddMover(Compile("BindingTest.Cs.AskEat"));

            Step(1);

            Assert.That(AskEat.Given, Is.EqualTo(new[] { true }));
            Assert.That(GE_TestScene_TakeAiEaten(out int eaten), Is.EqualTo(0));
            Assert.That(eaten, Is.EqualTo(3));
        }

        /// <summary>When a class of another assembly takes the name of a command and the engine refuses it, IssueCommand
        /// takes the struct of the class that the engine runs, and Apply gets it.</summary>
        [Test]
        public void ARefusedClassOfAnotherAssemblyLeavesTheCommandItsOwnData()
        {
            AddMover(Compile("BindingTest.Cs.AskShared"));

            Step(1);

            Assert.That(AskShared.Given, Is.EqualTo(new[] { true }));
            Assert.That(AskShared.Applied, Is.EqualTo(new[] { 5 }));
        }

        /// <summary>After a reload of a C++ module removed a native command and a C# class took its name with a struct
        /// of the size of AiOrderData, IssueCommand refuses AiOrderData for the name, and Apply gets no order.</summary>
        [Test]
        public void ACsClassThatTakesTheNameOfARemovedNativeCommandGetsNoOrderData()
        {
            Assert.That(GE_TestScene_RegisterAiModuleCommand("BindingTest.Cs.Swapped"), Is.EqualTo(0));
            Assert.That(GE_TestScene_TakeAiEaten(out _), Is.EqualTo(0));
            AddMover(Compile("BindingTest.Cs.AskSwapped"));
            Step(1);
            Assert.That(GE_TestScene_TakeAiEaten(out int eaten), Is.EqualTo(0));
            Assert.That(eaten, Is.EqualTo(3));
            Assert.That(GE_TestScene_RetireAiModule(), Is.EqualTo(0));
            AiScriptNames.RegisterCommand(typeof(AskSwapped), "BindingTest.Cs.Swapped", typeof(SwappedData),
                Unsafe.SizeOf<SwappedData>(), AskSwapped.ApplyBatch);

            string text = Reported(() => Step(1));

            Assert.That(AskSwapped.Given, Is.EqualTo(new[] { true, false }));
            Assert.That(AskSwapped.Applied, Is.Empty);
            Assert.That(CountOf(text, "the command 'BindingTest.Cs.Swapped' takes the data " +
                                      "'AiScriptCommandBindingTests.SwappedData', and the task gave 'AiOrderData', so " +
                                      "the order is dropped"), Is.EqualTo(1), text);
        }

        /// <summary>A struct that the record of an order cannot hold is refused with one message, and the decision keeps
        /// its room for the next order.</summary>
        [Test]
        public void IssueCommandWithAStructThatNoRecordHoldsIsRefusedOnce()
        {
            AddMover(Compile("BindingTest.Cs.AskHuge"));

            string text = Reported(() => Step(2));

            Assert.That(AskHuge.Given, Is.EqualTo(new[] { false, true, false, true }));
            Assert.That(AiGeneratedCommand.Strike.Applied.Count, Is.EqualTo(2));
            Assert.That(CountOf(text, "AiTaskContext.IssueCommand: the data 'AiScriptCommandBindingTests.HugeData' is 80 " +
                                      "bytes, and an order holds 64 bytes at most"), Is.EqualTo(1), text);
        }

        /// <summary>An Apply that throws: the other orders of the call run, one message shows, and what the method
        /// wrote stays.</summary>
        [Test]
        public void ApplyThatThrowsDropsOnlyItsOrderAndIsReportedOnce()
        {
            int program = Compile("BindingTest.Cs.ThrowingTask");
            Entity first = AddMover(program);
            Entity second = AddMover(program);
            // The order of the walk is the entity order; the first order of each call throws.
            Entity[] inEntityOrder = new[] { first, second }.OrderBy(entity => entity.Bits).ToArray();
            AiGeneratedCommand.Throwing.ThrowFor = inEntityOrder[0];

            string text = Reported(() => Step(2));

            Assert.That(AiGeneratedCommand.Throwing.Written, Is.EqualTo(inEntityOrder.Concat(inEntityOrder)));
            Assert.That(CountOf(text, "The command 'BindingTest.Cs.Throwing'"), Is.EqualTo(1), text);
            Assert.That(text, Does.Contain("System.InvalidOperationException: the apply failed. The AI drops the order"));
        }

        /// <summary>Create, add, remove and disable from Apply take effect in front of the next line of Apply. A
        /// destroy waits: the entity is valid in the next line and is gone after the simulation step.</summary>
        [Test]
        public void ApplyChangesTheWorldAtOnceAndItsDestroyWaitsForTheEndOfTheStep()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity victim = world.CreateEmptyEntity("AiScriptCommandBindingTests.Victim");
            Entity created = Entity.None;
            var seen = new List<bool>();
            AiGeneratedCommand.Act.Action = agent =>
            {
                AiGeneratedCommand.Act.Action = null;
                created = world.CreateEmptyEntity("AiScriptCommandBindingTests.Created");
                seen.Add(world.IsEntityValid(created));
                ComponentType<AddedProbe>.Set(in world, created, new AddedProbe { Value = 3 });
                seen.Add(world.HasComponent(created, ComponentType<AddedProbe>.CachedId));
                ComponentType<RemovedProbe>.Set(in world, created, new RemovedProbe { Value = 4 });
                world.RemoveComponent(created, ComponentType<RemovedProbe>.CachedId);
                seen.Add(!world.HasComponent(created, ComponentType<RemovedProbe>.CachedId));
                ChunkQueryNative.SetEntityEnabled(world.Handle, created, false);
                seen.Add(!IsInAddedProbeChunk(world, created));
                world.DestroyEntity(victim);
                seen.Add(world.IsEntityValid(victim));
            };
            AddMover(Compile("BindingTest.Cs.ActTask"));

            Step(2);

            Assert.That(seen, Is.EqualTo(new[] { true, true, true, true, true }));
            Assert.That(world.IsEntityValid(victim), Is.False);
            Assert.That(world.IsEntityValid(created), Is.True);
            world.DestroyEntity(created);
            ChunkQueryNative.FlushDeferredCommands(world.Handle);
        }

        // True when a chunk of a query on AddedProbe holds the entity.
        private static bool IsInAddedProbeChunk(WorldHandle world, Entity entity)
        {
            ulong query = ChunkQueryNative.CreateCachedQuery(world.Handle,
                new[] { ComponentType<AddedProbe>.CachedId }, ReadOnlySpan<ulong>.Empty);
            try
            {
                ChunkQueryNative.ResetQuery(query, out int archetypeCount);
                for (int archetype = 0; archetype < archetypeCount; archetype++)
                {
                    ChunkQueryNative.GetArchetypeInfo(query, archetype, out _, out int chunkCount);
                    for (int chunk = 0; chunk < chunkCount; chunk++)
                    {
                        if (ChunkQueryNative.GetChunkEntities(query, archetype, chunk).Contains(entity))
                            return true;
                    }
                }
                return false;
            }
            finally
            {
                ChunkQueryNative.DestroyCachedQuery(query);
            }
        }

        /// <summary>Apply gives its agent another program with SetProgram, and the agent runs it from its next
        /// decision.</summary>
        [Test]
        public void ApplySetsTheProgramOfItsAgent()
        {
            bool set = false;
            AiGeneratedCommand.Act.Action = agent =>
            {
                AiGeneratedCommand.Act.Action = null;
                set = agent.Ai.SetProgram(s_GuardId);
            };
            Entity mover = AddMover(Compile("BindingTest.Cs.ActTask"));

            Step(3);

            Assert.That(set, Is.True);
            Assert.That(mover.Ai.GetActiveState(), Is.EqualTo("Guard"));
        }

        /// <summary>From Apply, each kind of write to an entity that is gone is refused and changes nothing: set a
        /// component, add one, remove one, enable and disable the entity.</summary>
        [Test]
        public void ApplyCannotWriteAnEntityThatIsGone()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity gone = world.CreateEmptyEntity("AiScriptCommandBindingTests.Gone");
            ComponentType<RemovedProbe>.Set(in world, gone, new RemovedProbe { Value = 1 });
            world.DestroyEntity(gone);
            ChunkQueryNative.FlushDeferredCommands(world.Handle);
            var refused = new List<string>();
            var writes = new (string Kind, Action Write)[]
            {
                ("set", () => ComponentType<RemovedProbe>.Set(in world, gone, new RemovedProbe { Value = 2 })),
                ("add", () => ComponentType<AddedProbe>.Set(in world, gone, new AddedProbe { Value = 2 })),
                ("remove", () => world.RemoveComponent(gone, ComponentType<RemovedProbe>.CachedId)),
                ("enable", () => ChunkQueryNative.SetEntityEnabled(world.Handle, gone, true)),
                ("disable", () => ChunkQueryNative.SetEntityEnabled(world.Handle, gone, false)),
            };
            AiGeneratedCommand.Act.Action = agent =>
            {
                AiGeneratedCommand.Act.Action = null;
                foreach ((string kind, Action write) in writes)
                {
                    try
                    {
                        write();
                    }
                    catch (InvalidOperationException)
                    {
                        refused.Add(kind);
                    }
                }
            };
            AddMover(Compile("BindingTest.Cs.ActTask"));

            Step(2);

            Assert.That(refused, Is.EqualTo(new[] { "set", "add", "remove", "enable", "disable" }));
            Assert.That(world.IsEntityValid(gone), Is.False);
        }

        /// <summary>An order whose agent a native command destroyed at once later in the walk gets no Apply; an order
        /// whose agent an earlier C# order of the same call destroyed gets its Apply, and the agent is gone after the
        /// step.</summary>
        [Test]
        public void TheLoopSkipsAnAgentThatIsGoneAndRunsOneWhoseDestroyWaits()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            int act = Compile("BindingTest.Cs.ActTask");
            Entity native = AddMover(Compile("BindingTest.DestroyTarget"));
            // The walk goes in entity order, which a reused slot changes: the roles follow that order.
            var acts = new List<Entity>();
            while (acts.Count < 3 || !acts.Any(entity => entity.Bits < native.Bits))
            {
                Assert.That(acts.Count, Is.LessThan(kMostActAgents));
                acts.Add(AddMover(act));
            }
            Entity destroyedByNative =
                acts.Where(entity => entity.Bits < native.Bits).OrderBy(entity => entity.Bits).First();
            Entity[] alive = acts.Where(entity => entity != destroyedByNative).OrderBy(entity => entity.Bits).ToArray();
            Entity destroyer = alive[0];
            Entity destroyedByCs = alive[1];
            Assert.That(GE_TestScene_SetAiDestroyTarget(destroyedByNative.Bits), Is.EqualTo(0));
            AiGeneratedCommand.Act.Action = agent =>
            {
                if (agent == destroyer)
                    world.DestroyEntity(destroyedByCs);
            };

            Step(1);

            Assert.That(AiGeneratedCommand.Act.Applied, Is.EqualTo(alive));
            Assert.That(world.IsEntityValid(destroyedByNative), Is.False);
            Assert.That(world.IsEntityValid(destroyedByCs), Is.False);
            Assert.That(world.IsEntityValid(native), Is.True);
            Assert.That(GE_TestScene_SetAiDestroyTarget(Entity.None.Bits), Is.EqualTo(0));
        }

        /// <summary>The orders of the AI of a world that is not the scene's world get no Apply, and one message shows
        /// for the command.</summary>
        [Test]
        public void OrdersOfAnotherWorldGetNoApply()
        {
            string text = Reported(() =>
                Assert.That(GE_TestScene_RunAiCommandInOtherWorld("BindingTest.Cs.Act", 3), Is.EqualTo(0)));

            Assert.That(AiGeneratedCommand.Act.Applied, Is.Empty);
            Assert.That(CountOf(text, "The command 'BindingTest.Cs.Act' (GameEngine.ManagedBindingTests." +
                                      "AiGeneratedCommand+Act.Apply) got orders from the AI of a world that is not " +
                                      "the scene's world, so no order is applied."), Is.EqualTo(1), text);
        }
    }
}
