using System;
using System.Runtime.InteropServices;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The generated Ground class through the real GameEngine.Native: the height, the point and the state of the
    /// answer cross the table, and a question allocates nothing. The terrain comes from BindingTestScene.
    /// </summary>
    [NonParallelizable]
    public class GroundBindingTests
    {
        private const string kScene = "BindingTestScene";
        private const float kSize = 256.0f;
        private const float kHeight = 12.5f;

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_SetTerrain(float size, float height, int hasHeights);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_RemoveTerrain();

        /// <summary>A generated call starts the standalone engine the scene needs.</summary>
        [OneTimeSetUp]
        public void StartEngine()
        {
            Assert.That(RenderLayers.NameOf(RenderLayerMask.Default), Is.EqualTo("Default"));
        }

        /// <summary>The next test starts with no terrain.</summary>
        [TearDown]
        public void RemoveTerrain()
        {
            Assert.That(GE_TestScene_RemoveTerrain(), Is.EqualTo(0));
        }

        /// <summary>A height that is there comes with its point, which keeps the place's X and Z.</summary>
        [Test]
        public void AHeightThatIsThereComesWithItsPoint()
        {
            Assert.That(GE_TestScene_SetTerrain(kSize, kHeight, 1), Is.EqualTo(0));
            var place = new WorldPosition { X = 20.25, Y = 300.0, Z = -7.125 };
            Assert.That(Ground.TryGetHeight(place, out GroundHeight ground), Is.True);
            Assert.That(ground.State, Is.EqualTo(GroundHeightState.Ready));
            Assert.That(ground.Height, Is.EqualTo(kHeight));
            Assert.That(ground.Point.X, Is.EqualTo(place.X));
            Assert.That(ground.Point.Y, Is.EqualTo((double)kHeight));
            Assert.That(ground.Point.Z, Is.EqualTo(place.Z));
        }

        /// <summary>A place with no height answers false, and the state tells whether to ask again.</summary>
        [Test]
        public void TheStateTellsWhetherToAskAgain()
        {
            var place = new WorldPosition { X = 20.0, Y = 0.0, Z = 0.0 };
            Assert.That(Ground.TryGetHeight(place, out GroundHeight none), Is.False);
            Assert.That(none.State, Is.EqualTo(GroundHeightState.NoGround));

            Assert.That(GE_TestScene_SetTerrain(kSize, kHeight, 0), Is.EqualTo(0));
            Assert.That(Ground.TryGetHeight(place, out GroundHeight loading), Is.False);
            Assert.That(loading.State, Is.EqualTo(GroundHeightState.Loading));

            place.X = double.NaN;
            Assert.That(Ground.TryGetHeight(place, out GroundHeight nowhere), Is.False);
            Assert.That(nowhere.State, Is.EqualTo(GroundHeightState.NoGround));
        }

        /// <summary>The value of an answer that never came is Loading, so a script asks again.</summary>
        [Test]
        public void TheDefaultAnswerIsLoading()
        {
            Assert.That(default(GroundHeight).State, Is.EqualTo(GroundHeightState.Loading));
        }

        /// <summary>A hundred questions in one frame make no garbage.</summary>
        [Test]
        public void AQuestionAllocatesNothing()
        {
            Assert.That(GE_TestScene_SetTerrain(kSize, kHeight, 1), Is.EqualTo(0));
            var place = new WorldPosition { X = 0.0, Y = 0.0, Z = 0.0 };
            Assert.That(Ground.TryGetHeight(place, out _), Is.True);
            int ready = 0;
            long before = GC.GetAllocatedBytesForCurrentThread();
            for (int i = 0; i < 100; i++)
            {
                place.X = i;
                ready += Ground.TryGetHeight(place, out _) ? 1 : 0;
            }
            Assert.That(GC.GetAllocatedBytesForCurrentThread() - before, Is.EqualTo(0));
            Assert.That(ready, Is.EqualTo(100));
        }
    }
}
