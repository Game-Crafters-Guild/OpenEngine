using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using NUnit.Framework;
using GameEngine.Scripting;
using GameEngine.Scripting.Runtime;

namespace GameEngine.ManagedInteropTests
{
    /// <summary>
    /// Verifies <see cref="SystemRate"/> value semantics, validation, and fixed-step
    /// <see cref="GameSystemRunner.TickSimulation"/> rate scheduling without requiring a native world.
    /// </summary>
    public class GameSystemSimulationRateTests
    {
        private sealed class FixedRateProbeSystem : GameSystem
        {
            public int UpdateCount;
            public int FixedCount;
            public float LastUpdateDt;
            public float LastFixedDt;
            public SystemRate ConfiguredUpdateRate = SystemRate.EveryRun;
            public SystemRate ConfiguredFixedRate = SystemRate.EveryRun;

            public override SystemRate UpdateRate => ConfiguredUpdateRate;
            public override SystemRate FixedUpdateRate => ConfiguredFixedRate;

            public override void OnUpdate(float deltaTime)
            {
                UpdateCount++;
                LastUpdateDt = deltaTime;
            }

            public override void OnFixedUpdate(float fixedDeltaTime)
            {
                FixedCount++;
                LastFixedDt = fixedDeltaTime;
            }
        }

        /// <summary>Verifies default(SystemRate) matches EveryRun and invalid Hz rates are rejected.</summary>
        [Test]
        public void SystemRate_DefaultEqualsEveryRunAndValidatesHz()
        {
            Assert.That(default(SystemRate), Is.EqualTo(SystemRate.EveryRun));
            Assert.That(default(SystemRate) == SystemRate.EveryRun, Is.True);
            Assert.That(default(SystemRate).GetHashCode(), Is.EqualTo(SystemRate.EveryRun.GetHashCode()));
            Assert.That(SystemRate.EveryNRuns(3u), Is.EqualTo(SystemRate.EveryNRuns(3u)));
            Assert.That(SystemRate.EveryNRuns(1u), Is.EqualTo(SystemRate.EveryRun));
            Assert.That(SystemRate.Hz(10.0).IsValid, Is.True);
            Assert.That(SystemRate.Hz(0.0).IsValid, Is.False);
            Assert.That(SystemRate.Hz(-5.0).IsValid, Is.False);
            Assert.That(SystemRate.Hz(double.NaN).IsValid, Is.False);
            Assert.That(SystemRate.Hz(double.PositiveInfinity).IsValid, Is.False);
        }

        /// <summary>Verifies TickSimulation and Tick honor EveryNRuns, Hz catch-up caps, and NaN safety.</summary>
        [Test]
        public void TickSimulation_HonorsEveryNRunsAndHzCatchUpAndNanSafety()
        {
            string gameSysName = typeof(FixedRateProbeSystem).FullName!;
            string simEntitySysName = "GameEngine.ManagedInteropTests.SimEntityProbe";
            string frameEntitySysName = "GameEngine.ManagedInteropTests.FrameEntityProbe";

            FixedRateProbeSystem? probe = null;
            int simEntityCalls = 0;
            float simEntityLastDt = 0f;
            int frameEntityCalls = 0;

            GameSystemRunner.RegisterGameSystem(gameSysName, () =>
            {
                probe = new FixedRateProbeSystem
                {
                    ConfiguredUpdateRate = SystemRate.Hz(10.0, maxCatchUp: 2u),
                    ConfiguredFixedRate = SystemRate.EveryNRuns(3u),
                };
                return probe;
            }, order: 0);

            GameSystemRunner.RegisterEntitySystem(
                simEntitySysName, order: 0,
                execute: (_, dt) => { simEntityCalls++; simEntityLastDt = dt; },
                destroy: () => { },
                cadence: SystemCadence.Simulation,
                rate: SystemRate.EveryNRuns(2u));

            GameSystemRunner.RegisterEntitySystem(
                frameEntitySysName, order: 0,
                execute: (_, _) => { frameEntityCalls++; },
                destroy: () => { },
                cadence: SystemCadence.Frame,
                rate: SystemRate.EveryRun);

            try
            {
                GameSystemRunner.Initialize(0);
                Assert.That(probe, Is.Not.Null);

                const double kFixed = 1.0 / 60.0;
                for (ulong tick = 1; tick <= 6; tick++)
                    GameSystemRunner.TickSimulation(tick, kFixed);

                // EveryNRuns(3) fires on ticks 3 and 6 -> 2 calls with dt = 3 / 60.
                Assert.That(probe!.FixedCount, Is.EqualTo(2));
                Assert.That(probe.LastFixedDt, Is.EqualTo(3.0 * kFixed).Within(1e-6));
                // Simulation IEntitySystem with EveryNRuns(2) fires 3 times with dt = 2 / 60; Frame IEntitySystem 0.
                Assert.That(simEntityCalls, Is.EqualTo(3));
                Assert.That(simEntityLastDt, Is.EqualTo(2.0 * kFixed).Within(1e-6));
                Assert.That(frameEntityCalls, Is.EqualTo(0));

                // NaN delta must never poison the Hz accumulator; a 0.25s hitch caps at MaxCatchUp = 2.
                GameSystemRunner.Tick(float.NaN, float.NaN);
                Assert.That(probe.UpdateCount, Is.EqualTo(0));
                Assert.That(frameEntityCalls, Is.EqualTo(1));

                GameSystemRunner.Tick(0.25f, 0.25f);
                Assert.That(probe.UpdateCount, Is.EqualTo(2));
                Assert.That(probe.LastUpdateDt, Is.EqualTo(0.1f).Within(1e-6f));

                // Subsequent tiny frame must not burst.
                GameSystemRunner.Tick(0.01f, 0.01f);
                Assert.That(probe.UpdateCount, Is.EqualTo(2));
            }
            finally
            {
                GameSystemRunner.Shutdown();
            }
        }

        /// <summary>Verifies Frame cadence real-time systems advance even while gameplay simulation time is paused.</summary>
        [Test]
        public void FrameTick_SystemTimeRealAdvancesWhileGameplayDeltaIsPaused()
        {
            const string realSysName = "GameEngine.InteropTests.RealTimeHzProbe";
            const string gameplaySysName = "GameEngine.InteropTests.GameplayHzProbe";
            int realCalls = 0;
            int gameplayCalls = 0;

            GameSystemRunner.RegisterEntitySystem(
                realSysName, order: 0,
                execute: (_, _) => { realCalls++; },
                destroy: () => { },
                cadence: SystemCadence.Frame,
                rate: SystemRate.Hz(10.0, SystemTime.Real, maxCatchUp: 2u));

            GameSystemRunner.RegisterEntitySystem(
                gameplaySysName, order: 0,
                execute: (_, _) => { gameplayCalls++; },
                destroy: () => { },
                cadence: SystemCadence.Frame,
                rate: SystemRate.Hz(10.0, SystemTime.Gameplay, maxCatchUp: 4u));

            try
            {
                GameSystemRunner.Initialize(0);
                // Gameplay clock paused (0.0f) while wall clock advances 0.25s -> Real fires twice, Gameplay stays 0.
                GameSystemRunner.Tick(gameplayDeltaTime: 0.0f, realDeltaTime: 0.25f);
                Assert.That(realCalls, Is.EqualTo(2));
                Assert.That(gameplayCalls, Is.EqualTo(0));

                // Fast-forward gameplay delta (> 0.25s from TimeScale > 1) must not be clamped to 0.25s for Gameplay Hz.
                GameSystemRunner.Tick(gameplayDeltaTime: 0.40f, realDeltaTime: 0.0f);
                Assert.That(gameplayCalls, Is.EqualTo(4));
                Assert.That(SystemRate.Hz(1e-40).IsValid, Is.False);
                Assert.That(SystemRate.Hz(1e50).IsValid, Is.False);
            }
            finally
            {
                GameSystemRunner.Shutdown();
            }
        }

        /// <summary>A frame hook at each third frame runs in the first frame, and each run gets the time of all frames
        /// since the run before it. A frame delta that is not a number adds no time.</summary>
        [Test]
        public void Tick_EveryNRunsGivesTheTimeSinceTheLastRun()
        {
            float[] frames = { 0.01f, 0.02f, 0.03f, 0.04f, 0.05f, float.NaN, 0.07f };
            RateProbeSystem probe = RunFrames(new RateProbeSystem { FrameRate = _ => SystemRate.EveryNRuns(3u) }, frames);
            Assert.That(probe.UpdateDeltas, Is.EqualTo(new[] { 0.01f, 0.09f, 0.12f }).Within(1e-6f));

            var entityDeltas = new List<float>();
            const string kEntitySystem = "GameEngine.ManagedInteropTests.ThirdFrameProbe";
            GameSystemRunner.RegisterEntitySystem(kEntitySystem, order: 0, execute: (_, dt) => entityDeltas.Add(dt),
                destroy: () => { }, cadence: SystemCadence.Frame, rate: SystemRate.EveryNRuns(3u));
            try
            {
                GameSystemRunner.Initialize(0);
                foreach (float seconds in frames)
                    GameSystemRunner.Tick(seconds, seconds);
            }
            finally
            {
                GameSystemRunner.Shutdown();
            }
            Assert.That(entityDeltas, Is.EqualTo(new[] { 0.01f, 0.09f, 0.12f }).Within(1e-6f));
        }

        /// <summary>UpdateRate is read in each frame: a rate that changes keeps the time that no run has had yet.</summary>
        [Test]
        public void Tick_ARateThatChangesKeepsTheTimeOfTheFrames()
        {
            float[] second = Enumerable.Repeat(1.0f / 60.0f, 60).ToArray();
            RateProbeSystem drifting = RunFrames(
                new RateProbeSystem { FrameRate = frame => SystemRate.Hz(10.0 + 0.001 * frame) }, second);
            Assert.That(drifting.UpdateDeltas, Has.Count.EqualTo(10));

            // Frames 1 to 3 have no run. Frame 4 has another kind of rate, and its run gets the time of all four.
            RateProbeSystem toEachFrame = RunFrames(new RateProbeSystem
            {
                FrameRate = frame => frame < 4 ? SystemRate.EveryNRuns(4u) : SystemRate.EveryRun,
            }, second);
            Assert.That(toEachFrame.UpdateDeltas.Sum(), Is.EqualTo(1.0f).Within(1e-4f));
            Assert.That(toEachFrame.UpdateDeltas[1], Is.EqualTo(4.0f / 60.0f).Within(1e-6f));
            Assert.That(toEachFrame.UpdateDeltas[2], Is.EqualTo(1.0f / 60.0f));
        }

        /// <summary>The time of one clock is not the time of the other: a system that pulses in real time while the game is
        /// paused gets the time of one frame when it goes back to gameplay time.</summary>
        [Test]
        public void Tick_ARateThatChangesItsClockStartsTheTimeAgain()
        {
            const float kFrame = 1.0f / 60.0f;
            foreach (SystemRate played in new[] { SystemRate.EveryRun, SystemRate.EveryNRuns(3u) })
            {
                RateProbeSystem probe = new()
                {
                    FrameRate = frame => frame < 59 ? SystemRate.Hz(1.0, SystemTime.Real) : played,
                };
                RunWith(probe, () =>
                {
                    for (int frame = 0; frame < 60; frame++)
                        GameSystemRunner.Tick(frame < 59 ? 0.0f : kFrame, kFrame);
                });
                Assert.That(probe.UpdateDeltas, Is.EqualTo(new[] { kFrame }));
            }
        }

        /// <summary>The factories keep a wrong value, so IsValid sees it. A wrong rate of a hook is logged once, and the
        /// hook then runs in each frame or step.</summary>
        [Test]
        public void AWrongRateIsLoggedOnceAndTheHookRunsInEachFrameOrStep()
        {
            Assert.That(SystemRate.EveryNRuns(0u).IsValid, Is.False);
            Assert.That(SystemRate.Hz(10.0, maxCatchUp: 0u).IsValid, Is.False);
            Assert.That(SystemRate.Hz(10.0, SystemTime.Real, maxCatchUp: 0u).IsValid, Is.False);

            RateProbeSystem noDivisor = new() { FrameRate = _ => SystemRate.EveryNRuns(0u) };
            string[] errors = ErrorsOf(nameof(RateProbeSystem), () => RunFrames(noDivisor, new[] { 0.01f, 0.02f, 0.03f }));
            Assert.That(noDivisor.UpdateDeltas, Is.EqualTo(new[] { 0.01f, 0.02f, 0.03f }));
            Assert.That(errors, Has.Length.EqualTo(1));
            Assert.That(errors[0], Does.Contain("invalid UpdateRate"));

            RateProbeSystem realTime = new() { FixedRate = SystemRate.Hz(20.0, SystemTime.Real) };
            errors = ErrorsOf(nameof(RateProbeSystem), () => RunSteps(realTime, 3));
            Assert.That(realTime.FixedDeltas, Has.Count.EqualTo(3));
            Assert.That(errors, Has.Length.EqualTo(1));
            Assert.That(errors[0], Does.Contain("remove SystemTime.Real"));

            errors = ErrorsOf("RatedProbe", () =>
                Assert.That(TicksRunAtRate(SystemRate.Hz(20.0, SystemTime.Real), 0, 3), Has.Length.EqualTo(3)));
            Assert.That(errors, Has.Length.EqualTo(1));
            Assert.That(errors[0], Does.Contain("remove SystemTime.Real"));
        }

        /// <summary>A fixed step has nothing to catch up: runs over MaxCatchUp in one step are lost, and the log says so
        /// once.</summary>
        [Test]
        public void TickSimulation_ARateOverItsCatchUpLogsTheLostTimeOnce()
        {
            // 240 Hz has four runs in a step of 1/60 s, and 480 Hz has eight. Four is the most.
            foreach ((double rateHz, int messages) in new[] { (240.0, 0), (480.0, 1) })
            {
                RateProbeSystem probe = new() { FixedRate = SystemRate.Hz(rateHz) };
                string[] errors = ErrorsOf(nameof(RateProbeSystem), () => RunSteps(probe, 3));
                Assert.That(probe.FixedDeltas, Has.Count.EqualTo(12));
                Assert.That(errors, Has.Length.EqualTo(messages));
                Assert.That(errors, Has.All.Contains("raise maxCatchUp"));

                errors = ErrorsOf("RatedProbe", () =>
                    Assert.That(TicksRunAtRate(SystemRate.Hz(rateHz), 0, 3), Has.Length.EqualTo(12)));
                Assert.That(errors, Has.Length.EqualTo(messages));
                Assert.That(errors, Has.All.Contains("raise maxCatchUp"));
            }
        }

        // Records the delta of each run; the rate of OnUpdate can depend on the number of the frame, from 0.
        private sealed class RateProbeSystem : GameSystem
        {
            public readonly List<float> UpdateDeltas = new();
            public readonly List<float> FixedDeltas = new();
            public Func<int, SystemRate> FrameRate = _ => SystemRate.EveryRun;
            public SystemRate FixedRate = SystemRate.EveryRun;
            private int m_Frame;

            public override SystemRate UpdateRate => FrameRate(m_Frame++);
            public override SystemRate FixedUpdateRate => FixedRate;
            public override void OnUpdate(float deltaTime) => UpdateDeltas.Add(deltaTime);
            public override void OnFixedUpdate(float fixedDeltaTime) => FixedDeltas.Add(fixedDeltaTime);
        }

        private static RateProbeSystem RunFrames(RateProbeSystem probe, float[] frames)
        {
            return RunWith(probe, () =>
            {
                foreach (float seconds in frames)
                    GameSystemRunner.Tick(seconds, seconds);
            });
        }

        private static RateProbeSystem RunSteps(RateProbeSystem probe, ulong steps)
        {
            return RunWith(probe, () =>
            {
                for (ulong tick = 1; tick <= steps; tick++)
                    GameSystemRunner.TickSimulation(tick, 1.0 / 60.0);
            });
        }

        // Runs the ticks with the probe as a registered game system.
        private static RateProbeSystem RunWith(RateProbeSystem probe, Action ticks)
        {
            GameSystemRunner.RegisterGameSystem(typeof(RateProbeSystem).FullName!, () => probe, order: 0);
            try
            {
                GameSystemRunner.Initialize(0);
                ticks();
            }
            finally
            {
                GameSystemRunner.Shutdown();
            }
            return probe;
        }

        // The error lines about one system. The runner keeps the systems that other tests registered.
        private static string[] ErrorsOf(string system, Action action)
        {
            TextWriter previous = Console.Error;
            using var log = new StringWriter();
            Console.SetError(log);
            try
            {
                action();
            }
            finally
            {
                Console.SetError(previous);
            }
            return log.ToString().Split(Environment.NewLine).Where(line => line.Contains(system)).ToArray();
        }

        /// <summary>The rate of a simulation system counts from the tick: a runner that starts at a restored tick runs the
        /// system on the ticks on which an uninterrupted runner runs it.</summary>
        [Test]
        public void TickSimulation_RateContinuesFromARestoredTick()
        {
            Assert.That(TicksRunAtRate(SystemRate.EveryNRuns(3u), 0, 12), Is.EqualTo(new ulong[] { 3, 6, 9, 12 }));
            Assert.That(TicksRunAtRate(SystemRate.Hz(10.0), 0, 24), Is.EqualTo(new ulong[] { 6, 12, 18, 24 }));
            // At 150 Hz a step has two or three runs.
            foreach (SystemRate rate in new[] { SystemRate.EveryNRuns(3u), SystemRate.Hz(25.0), SystemRate.Hz(150.0) })
            {
                ulong[] uninterrupted = TicksRunAtRate(rate, 0, 120);
                foreach (ulong restoredTick in new ulong[] { 16, 17, 18 })
                {
                    Assert.That(TicksRunAtRate(rate, restoredTick, 120),
                        Is.EqualTo(uninterrupted.Where(tick => tick > restoredTick)),
                        $"{rate.Kind}, restored tick {restoredTick}");
                }
            }
        }

        // The ticks on which a simulation entity system with the rate runs, from the step after startTick to endTick, in
        // a runner that starts at startTick.
        private static ulong[] TicksRunAtRate(SystemRate rate, ulong startTick, ulong endTick)
        {
            var ticks = new List<ulong>();
            ulong current = 0;
            GameSystemRunner.RegisterEntitySystem(
                "GameEngine.ManagedInteropTests.RatedProbe", order: 0,
                execute: (_, _) => ticks.Add(current),
                destroy: () => { },
                cadence: SystemCadence.Simulation,
                rate: rate);
            try
            {
                GameSystemRunner.Initialize(0);
                for (current = startTick + 1; current <= endTick; current++)
                    GameSystemRunner.TickSimulation(current, 1.0 / 60.0);
            }
            finally
            {
                GameSystemRunner.Shutdown();
            }
            return ticks.ToArray();
        }
    }
}
