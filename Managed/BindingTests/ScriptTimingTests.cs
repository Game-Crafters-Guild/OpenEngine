using System.Runtime.InteropServices;
using GameEngine.ECS;
using GameEngine.ECS.Internal;
using GameEngine.Scripting;
using GameEngine.Scripting.Runtime;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// When the changes of a C# script apply, and in which steps a rate runs it, with the engine's real bridges, runner
    /// link and world: a change from a fixed step applies at the end of the step, a change from a frame when all C#
    /// systems of the frame have run. The observer stands where the character controller and the physics step stand.
    /// </summary>
    [NonParallelizable]
    public class ScriptTimingTests
    {
        private const string kScene = "BindingTestScene";
        private const float kStep = 1.0f / 60.0f;

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate void ObserveCallback(int afterStep);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_StartScripts(nint initialize, nint tickFrame, nint tickSimulation,
            nint shutdown, ObserveCallback observe);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_RunScriptFrames(int frames, float frameSeconds, out ulong allocations);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_StopScripts();

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_ResetClock();

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_RestoreClock(ulong tick);

        // Native code calls the delegate, so the field keeps it alive.
        private ObserveCallback m_observe = null!;
        private Action? m_afterStepScripts;
        private Action? m_afterFrameScripts;
        private readonly List<Entity> m_entities = new();

        /// <summary>A generated call starts the standalone engine that the scene needs.</summary>
        [OneTimeSetUp]
        public void StartEngine()
        {
            Assert.That(RenderLayers.NameOf(RenderLayerMask.Default), Is.EqualTo("Default"));
            // PhysicsBindingTests loads a second copy of this assembly. The copy takes over the registrations of the
            // same names, and its unload removes them.
            ScriptTimingSystem.__RegisterGameSystem();
            ScriptTimingLaterSystem.__RegisterGameSystem();
            ScriptTimingCounterSystem.__RegisterSystem();
            m_observe = afterStep => (afterStep != 0 ? m_afterStepScripts : m_afterFrameScripts)?.Invoke();
        }

        /// <summary>Each test starts with a new clock and a new runner.</summary>
        [SetUp]
        public void StartScripts()
        {
            Assert.That(GE_TestScene_ResetClock(), Is.EqualTo(0));
            StartRunner();
        }

        /// <summary>Stops the runner and removes the test's code and entities.</summary>
        [TearDown]
        public void StopScripts()
        {
            Assert.That(GE_TestScene_StopScripts(), Is.EqualTo(0));
            ScriptTimingSystem.FixedUpdate = null;
            ScriptTimingSystem.Update = null;
            ScriptTimingSystem.FixedRate = SystemRate.EveryRun;
            ScriptTimingLaterSystem.Update = null;
            m_afterStepScripts = null;
            m_afterFrameScripts = null;
            WorldHandle world = Ecs.PrimaryWorld;
            foreach (Entity entity in m_entities)
            {
                if (world.IsEntityValid(entity))
                    world.DestroyEntity(entity);
            }
            ChunkQueryNative.FlushDeferredCommands(world.Handle);
            m_entities.Clear();
        }

        /// <summary>Set and DestroyEntity from OnFixedUpdate apply at the end of the step: a native system later in the
        /// step sees the world before them, and the next step sees them.</summary>
        [Test]
        public void AChangeFromOnFixedUpdateAppliesAtTheEndOfItsStep()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity changed = CreateEntity(new ScriptTimingValue { Value = 1 });
            Entity destroyed = CreateEntity(new ScriptTimingValue());
            var seenLaterInEachStep = new List<(int Value, bool DestroyedLives)>();
            ScriptTimingSystem.FixedUpdate = () =>
            {
                ScriptTimingSystem.FixedUpdate = null;
                ComponentType<ScriptTimingValue>.Set(in world, changed, new ScriptTimingValue { Value = 2 });
                world.DestroyEntity(destroyed);
            };
            m_afterStepScripts = () => seenLaterInEachStep.Add(
                (ComponentType<ScriptTimingValue>.Get(in world, changed).Value, world.IsEntityValid(destroyed)));

            RunFrame(2.0f * kStep);
            Assert.That(seenLaterInEachStep, Is.EqualTo(new[] { (1, true), (2, false) }));
        }

        /// <summary>A write through a ref parameter of a [SimulationSystem] is there for a native system later in the same
        /// step.</summary>
        [Test]
        public void ARefWriteOfASimulationSystemIsSeenInItsStep()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity entity = CreateEntity(new ScriptTimingCounter());
            var seenLaterInEachStep = new List<int>();
            m_afterStepScripts = () =>
                seenLaterInEachStep.Add(ComponentType<ScriptTimingCounter>.Get(in world, entity).Steps);

            RunFrame(2.0f * kStep);
            Assert.That(seenLaterInEachStep, Is.EqualTo(new[] { 1, 2 }));
        }

        /// <summary>Set from OnUpdate applies when all C# systems of the frame have run: the next C# system does not see it,
        /// and a native system after the C# systems does.</summary>
        [Test]
        public void AChangeFromOnUpdateAppliesWhenTheCSharpSystemsOfTheFrameHaveRun()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity changed = CreateEntity(new ScriptTimingValue { Value = 1 });
            int seenByTheLaterScript = 0;
            int seenAfterTheScripts = 0;
            ScriptTimingSystem.Update = () =>
                ComponentType<ScriptTimingValue>.Set(in world, changed, new ScriptTimingValue { Value = 2 });
            ScriptTimingLaterSystem.Update = () =>
                seenByTheLaterScript = ComponentType<ScriptTimingValue>.Get(in world, changed).Value;
            m_afterFrameScripts = () =>
                seenAfterTheScripts = ComponentType<ScriptTimingValue>.Get(in world, changed).Value;

            RunFrame(kStep);
            Assert.That(seenByTheLaterScript, Is.EqualTo(1));
            Assert.That(seenAfterTheScripts, Is.EqualTo(2));
        }

        /// <summary>A warm frame with a step asks no managed memory on its thread and no native memory of the engine.</summary>
        [Test]
        public void AWarmFrameWithAStepAsksNoMemory()
        {
            CreateEntity(new ScriptTimingCounter());
            Assert.That(GE_TestScene_RunScriptFrames(30, kStep, out _), Is.EqualTo(0));

            long managedBefore = GC.GetAllocatedBytesForCurrentThread();
            int result = GE_TestScene_RunScriptFrames(30, kStep, out ulong nativeAllocations);
            long managedBytes = GC.GetAllocatedBytesForCurrentThread() - managedBefore;
            Assert.That(result, Is.EqualTo(0));
            Assert.That(managedBytes, Is.EqualTo(0L));
            Assert.That(nativeAllocations, Is.EqualTo(0UL));
        }

        /// <summary>The rate of OnFixedUpdate counts from the clock's tick: a new runner on a world with a restored tick
        /// runs it in the steps in which the uninterrupted world runs it.</summary>
        [Test]
        public void ARateOfOnFixedUpdateContinuesFromARestoredTick()
        {
            const int kTicks = 60;
            const ulong kRestoredTick = 16;
            foreach (SystemRate rate in new[] { SystemRate.EveryNRuns(3), SystemRate.Hz(25.0) })
            {
                var ticks = new List<ulong>();
                ScriptTimingSystem.FixedRate = rate;
                ScriptTimingSystem.FixedUpdate = () => ticks.Add(SimulationClock.GetTick());
                RestartAtTick(0);
                Assert.That(GE_TestScene_RunScriptFrames(kTicks, kStep, out _), Is.EqualTo(0));
                ulong[] uninterrupted = ticks.ToArray();
                if (rate.Kind == SystemRateKind.EveryNRuns)
                    Assert.That(uninterrupted, Is.EqualTo(Enumerable.Range(1, 20).Select(run => 3UL * (ulong)run).ToArray()));
                Assert.That(uninterrupted, Is.Not.Empty);

                ticks.Clear();
                RestartAtTick(kRestoredTick);
                Assert.That(GE_TestScene_RunScriptFrames(kTicks - (int)kRestoredTick, kStep, out _), Is.EqualTo(0));
                Assert.That(ticks, Is.EqualTo(uninterrupted.Where(tick => tick > kRestoredTick).ToArray()), rate.Kind.ToString());
            }
        }

        private void StartRunner()
        {
            Assert.That(GE_TestScene_StartScripts(
                ExportOf(nameof(GameSystemRunnerExports.NativeInitialize)),
                ExportOf(nameof(GameSystemRunnerExports.NativeTickFrame)),
                ExportOf(nameof(GameSystemRunnerExports.NativeTickSimulation)),
                ExportOf(nameof(GameSystemRunnerExports.NativeShutdown)), m_observe), Is.EqualTo(0));
        }

        private void RestartAtTick(ulong tick)
        {
            Assert.That(GE_TestScene_StopScripts(), Is.EqualTo(0));
            Assert.That(GE_TestScene_ResetClock(), Is.EqualTo(0));
            Assert.That(GE_TestScene_RestoreClock(tick), Is.EqualTo(0));
            StartRunner();
        }

        private Entity CreateEntity<T>(T component) where T : unmanaged
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity entity = world.CreateEmptyEntity("ScriptTimingTests");
            ComponentType<T>.Set(in world, entity, in component);
            m_entities.Add(entity);
            return entity;
        }

        private static void RunFrame(float seconds) =>
            Assert.That(GE_TestScene_RunScriptFrames(1, seconds, out _), Is.EqualTo(0));

        // The native address of an [UnmanagedCallersOnly] export of the runner.
        private static nint ExportOf(string name) =>
            typeof(GameSystemRunnerExports).GetMethod(name)!.MethodHandle.GetFunctionPointer();
    }
}
