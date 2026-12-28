using System;
using NUnit.Framework;
using GameEngine.ECS;
using GameEngine.Editor.Managed;
using GameEngine.Scripting;
using GameEngine.Scripting.Runtime;

namespace GameEngine.ManagedInteropTests
{
    /// <summary>
    /// In the editor's Play, ManagedSystemBridge ticks the C# systems in the frame's system pass, as in the Player.
    /// PlayModeDriver.Tick runs only the editor's hooks, so a system ticks once a frame.
    /// </summary>
    public class PlayModeDriverTickTests
    {
        private sealed class TickProbeSystem : GameSystem
        {
            public int UpdateCount;
            public override void OnUpdate(float deltaTime) => UpdateCount++;
        }

        /// <summary>
        /// PlayModeDriver.Tick ticks no GameSystem; GameSystemRunner.Tick, which the bridge calls, ticks it once.
        /// </summary>
        [Test]
        public void PlayModeDriverTickLeavesTheRunnerToTheBridge()
        {
            WorldHandle world;
            try
            {
                world = Ecs.PrimaryWorld;
            }
            catch (Exception ex)
            {
                Assert.Inconclusive("ECS ABI not available in this environment: " + ex.Message);
                return;
            }

            string name = typeof(TickProbeSystem).FullName!;
            TickProbeSystem? probe = null;
            GameSystemRunner.RegisterGameSystem(name, () => probe = new TickProbeSystem(), order: 0);

            try
            {
                GameSystemRunner.Initialize(world.Handle);
                Assert.That(probe, Is.Not.Null);

                PlayModeDriver.Tick(0.016f);
                Assert.That(probe!.UpdateCount, Is.EqualTo(0), "the bridge ticks the C# systems, not PlayModeDriver");

                GameSystemRunner.Tick(0.016f, 0.016f);
                Assert.That(probe.UpdateCount, Is.EqualTo(1), "the runner's tick, which the bridge calls, runs the system");
            }
            finally
            {
                GameSystemRunner.Shutdown();
            }
        }
    }
}
