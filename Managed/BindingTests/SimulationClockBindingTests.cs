using System.Runtime.InteropServices;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The generated SimulationClock class through the real GameEngine.Native, on the scene world's clock: the
    /// reads answer as the clock does, a setter returns false for a value the clock refuses and keeps the
    /// clock, and the game's Pause and Resume keep the time scale.
    /// </summary>
    [NonParallelizable]
    public class SimulationClockBindingTests
    {
        private const string kScene = "BindingTestScene";

        // The clock's defaults (ECS/SimulationClock.h).
        private const double kDefaultStep = 1.0 / 60.0;
        private const uint kDefaultMaxSteps = 4;

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_ResetClock();

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_AdvanceClock(double frameSeconds);

        /// <summary>A generated call starts the standalone engine the scene needs.</summary>
        [OneTimeSetUp]
        public void StartEngine()
        {
            Assert.That(RenderLayers.NameOf(RenderLayerMask.Default), Is.EqualTo("Default"));
        }

        /// <summary>Each test starts from a new clock.</summary>
        [SetUp]
        public void ResetClock()
        {
            Assert.That(GE_TestScene_ResetClock(), Is.EqualTo(0));
        }

        /// <summary>After a frame of two and a half steps, the reads answer as the clock does.</summary>
        [Test]
        public void ReadsAnswerAsTheClockAfterAFrame()
        {
            Assert.That(GE_TestScene_AdvanceClock(kDefaultStep * 2.5), Is.EqualTo(0));
            Assert.That(SimulationClock.GetTick(), Is.EqualTo(2UL));
            Assert.That(SimulationClock.GetStepsThisFrame(), Is.EqualTo(2u));
            Assert.That(SimulationClock.GetStepInFrame(), Is.EqualTo(2u));
            Assert.That(SimulationClock.GetAlpha(), Is.EqualTo(0.5f).Within(1.0e-5f));
            Assert.That(SimulationClock.GetFixedDeltaSeconds(), Is.EqualTo(kDefaultStep));
            Assert.That(SimulationClock.GetMaxStepsPerFrame(), Is.EqualTo(kDefaultMaxSteps));
            Assert.That(SimulationClock.GetTimeScale(), Is.EqualTo(1.0));
            Assert.That(SimulationClock.IsPaused(), Is.False);
        }

        /// <summary>Each setter returns true for a value the clock takes, and false for a refused value, which
        /// keeps the value before it.</summary>
        [Test]
        public void SettersReturnFalseForARefusedValueAndKeepTheClock()
        {
            Assert.That(SimulationClock.SetTimeScale(0.5), Is.True);
            Assert.That(SimulationClock.SetTimeScale(-1.0), Is.False);
            Assert.That(SimulationClock.SetTimeScale(double.PositiveInfinity), Is.False);
            Assert.That(SimulationClock.GetTimeScale(), Is.EqualTo(0.5));

            Assert.That(SimulationClock.SetFixedDeltaSeconds(kDefaultStep * 2.0), Is.True);
            Assert.That(SimulationClock.SetFixedDeltaSeconds(0.0), Is.False);
            Assert.That(SimulationClock.SetFixedDeltaSeconds(double.PositiveInfinity), Is.False);
            Assert.That(SimulationClock.GetFixedDeltaSeconds(), Is.EqualTo(kDefaultStep * 2.0));

            Assert.That(SimulationClock.SetMaxStepsPerFrame(1), Is.True);
            Assert.That(SimulationClock.SetMaxStepsPerFrame(0), Is.False);
            Assert.That(SimulationClock.GetMaxStepsPerFrame(), Is.EqualTo(1u));
        }

        /// <summary>The game's Pause stops the steps and its Resume starts them again; neither changes the
        /// time scale.</summary>
        [Test]
        public void PauseAndResumeKeepTheTimeScale()
        {
            Assert.That(SimulationClock.SetTimeScale(2.0), Is.True);
            SimulationClock.Pause();
            Assert.That(SimulationClock.IsPaused(), Is.True);
            Assert.That(SimulationClock.GetTimeScale(), Is.EqualTo(2.0));
            Assert.That(GE_TestScene_AdvanceClock(kDefaultStep), Is.EqualTo(0));
            Assert.That(SimulationClock.GetStepsThisFrame(), Is.EqualTo(0u), "a paused clock runs no step");

            SimulationClock.Resume();
            Assert.That(SimulationClock.IsPaused(), Is.False);
            Assert.That(SimulationClock.GetTimeScale(), Is.EqualTo(2.0));
            Assert.That(GE_TestScene_AdvanceClock(kDefaultStep), Is.EqualTo(0));
            Assert.That(SimulationClock.GetStepsThisFrame(), Is.EqualTo(2u), "one step of frame time at scale 2");
        }
    }
}
