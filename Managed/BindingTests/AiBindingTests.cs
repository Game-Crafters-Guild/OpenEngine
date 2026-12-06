using System.Runtime.InteropServices;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The generated Ai class through the real GameEngine.Native: a script posts an AI event to an AI entity and
    /// sends a signal by name, reads the entity's active state by name, and sets its program by the AssetGuid of the
    /// program. BindingTestScene (Tests/ScriptBindings) compiles the programs Guard and Watch with fixed GUIDs, adds
    /// the AI entities to the scene world and runs the AI ticks.
    /// </summary>
    [NonParallelizable]
    public class AiBindingTests
    {
        private const string kScene = "BindingTestScene";

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_AddAiMover(int program, out ulong mover);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_StepAi(int ticks);

        // GE_TestScene_AddAiMover's program, and the GUIDs that the scene gives the two programs.
        private const int kGuard = 0;
        private const int kWatch = 1;
        private static readonly AssetGuid s_WatchId = AssetGuid.Parse("6c1f0a52-3b7e-4d90-8a1c-2e3f4a5b6c7d");

        /// <summary>A generated call starts the standalone engine the scene needs.</summary>
        [OneTimeSetUp]
        public void StartEngine()
        {
            Assert.That(Entity.None.IsValid, Is.False);
            Assert.That(RenderLayers.NameOf(RenderLayerMask.Default), Is.EqualTo("Default"));
        }

        private static Entity AddMover(int program)
        {
            Assert.That(GE_TestScene_AddAiMover(program, out ulong id), Is.EqualTo(0));
            return Entity.FromBits(id);
        }

        private static void Step(int ticks)
        {
            Assert.That(GE_TestScene_StepAi(ticks), Is.EqualTo(0));
        }

        /// <summary>PostEvent by name moves the entity from Idle to Alert at the next AI tick; a name that no code
        /// registers answers false.</summary>
        [Test]
        public void PostEventByNameMovesTheEntityAtTheNextTick()
        {
            Entity guard = AddMover(kWatch);
            Step(1);
            Assert.That(guard.Ai.IsInState("Idle"), Is.True);
            Assert.That(guard.Ai.GetActiveState(), Is.EqualTo("Idle"));

            Assert.That(guard.Ai.PostEvent("BindingTest.Alarm", Entity.None, 2u), Is.True);
            Assert.That(guard.Ai.PostEvent("BindingTest.NoSuchEvent", Entity.None), Is.False);
            Step(1);
            Assert.That(guard.Ai.GetActiveState(), Is.EqualTo("Alert"));
            Assert.That(guard.Ai.IsInState("Watch"), Is.True);
            Assert.That(guard.Ai.IsInState("Idle"), Is.False);
        }

        /// <summary>SendSignal by name, in any letter case, reaches each entity whose program waits for it; a name
        /// that the game's signals do not hold answers false.</summary>
        [Test]
        public void SendSignalByNameReachesEachEntityThatWaitsForIt()
        {
            Entity first = AddMover(kWatch);
            Entity second = AddMover(kWatch);
            Step(1);

            Assert.That(Ai.SendSignal("Gate left", Entity.None), Is.False);
            Assert.That(Ai.SendSignal("gate ENTERED", first, 1u, 2u), Is.True);
            Step(1);
            Assert.That(first.Ai.GetActiveState(), Is.EqualTo("Alert"));
            Assert.That(second.Ai.GetActiveState(), Is.EqualTo("Alert"));
        }

        /// <summary>SetProgram with the AssetGuid of a program moves the entity to it at the next AI tick; a GUID that
        /// names no program and no asset answers false and changes nothing.</summary>
        [Test]
        public void SetProgramTakesTheAssetGuidOfTheProgram()
        {
            Entity unit = AddMover(kGuard);
            Step(1);
            Assert.That(unit.Ai.GetActiveState(), Is.EqualTo("Guard"));

            Assert.That(unit.Ai.SetProgram(AssetGuid.Parse("00000000-0000-4000-8000-000000000001")), Is.False);
            Assert.That(unit.Ai.SetProgram(s_WatchId), Is.True);
            Assert.That(unit.Ai.GetActiveState(), Is.EqualTo("Guard"));
            Step(1);
            Assert.That(unit.Ai.GetActiveState(), Is.EqualTo("Idle"));
        }
    }
}
