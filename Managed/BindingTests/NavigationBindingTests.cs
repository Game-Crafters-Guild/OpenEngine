using System.Numerics;
using System.Runtime.InteropServices;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The generated Navigation class through the real GameEngine.Native: RequestBake and MarkDirty cross the
    /// table as members of an entity's view and reach the surface on that entity; SetDestination and GetStatus
    /// order an agent on a baked surface and follow its request. BindingTestScene (Tests/ScriptBindings) makes
    /// the surface and agent entities, reads back what the calls asked and runs the path solves.
    /// </summary>
    [NonParallelizable]
    public class NavigationBindingTests
    {
        private const string kScene = "BindingTestScene";

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_AddNavigationSurface(int kind, out ulong entity);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_NavigationBakeRequested(ulong entity);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_TakeNavigationDirtyBoxes(ulong entity, double[] box);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_AddBakedNavigationGrid(out ulong surface);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_AddNavigationAgent(ulong surface, float x, float z, out ulong agent);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_StepNavigation(int frames);

        // GE_TestScene_AddNavigationSurface's kind.
        private const int kMesh = 0;
        private const int kGrid = 1;
        private const int kNoSurface = 2;

        /// <summary>A generated call starts the standalone engine the scene needs.</summary>
        [OneTimeSetUp]
        public void StartEngine()
        {
            Assert.That(Entity.None.IsValid, Is.False);
            Assert.That(RenderLayers.NameOf(RenderLayerMask.Default), Is.EqualTo("Default"));
        }

        private static Entity AddSurface(int kind)
        {
            Assert.That(GE_TestScene_AddNavigationSurface(kind, out ulong id), Is.EqualTo(0));
            return Entity.FromBits(id);
        }

        /// <summary>RequestBake asks the entity's surface to bake; an entity with no surface answers false.</summary>
        [Test]
        public void RequestBakeAsksTheSurfaceToBake()
        {
            Entity surface = AddSurface(kMesh);
            Assert.That(GE_TestScene_NavigationBakeRequested(surface.Bits), Is.EqualTo(0));
            Assert.That(surface.Navigation.RequestBake(), Is.True);
            Assert.That(GE_TestScene_NavigationBakeRequested(surface.Bits), Is.EqualTo(1));

            Assert.That(AddSurface(kNoSurface).Navigation.RequestBake(), Is.False);
        }

        /// <summary>MarkDirty queues its box for a mesh surface, in any corner order and with corners no 32-bit
        /// value holds 300 km out; a grid surface and an entity with no surface answer false.</summary>
        [Test]
        public void MarkDirtyQueuesTheBoxForAMeshSurface()
        {
            Entity surface = AddSurface(kMesh);
            var first = new WorldPosition { X = 300000.01, Y = 5.0, Z = -2.0 };
            var second = new WorldPosition { X = -4.0, Y = 0.0, Z = 299999.99 };
            Assert.That(surface.Navigation.MarkDirty(first, second), Is.True);
            var box = new double[4];
            Assert.That(GE_TestScene_TakeNavigationDirtyBoxes(surface.Bits, box), Is.EqualTo(1));
            Assert.That(box, Is.EqualTo(new[] { -4.0, -2.0, 300000.01, 299999.99 }));

            WorldPosition one = WorldPosition.FromVector3(Vector3.One);
            Assert.That(AddSurface(kGrid).Navigation.MarkDirty(new WorldPosition(), one), Is.False);
            Assert.That(AddSurface(kNoSurface).Navigation.MarkDirty(new WorldPosition(), one), Is.False);
        }

        /// <summary>SetDestination orders an agent on a baked surface; GetStatus reports Waiting until the solve,
        /// then Walking; the order of an agent whose Surface names no surface waits with NoSurface.</summary>
        [Test]
        public void SetDestinationOrdersAnAgentAndGetStatusFollowsTheOrder()
        {
            Assert.That(GE_TestScene_AddBakedNavigationGrid(out ulong surface), Is.EqualTo(0));
            Assert.That(GE_TestScene_AddNavigationAgent(surface, 1.5f, 1.5f, out ulong id), Is.EqualTo(0));
            var unit = Entity.FromBits(id);

            Assert.That(unit.Navigation.SetDestination(new WorldPosition { X = 14.5, Y = 0.0, Z = 14.5 }), Is.True);
            Assert.That(unit.Navigation.GetStatus().State, Is.EqualTo(AgentState.Waiting));
            Assert.That(GE_TestScene_StepNavigation(1), Is.EqualTo(0));
            AgentStatus status = unit.Navigation.GetStatus();
            Assert.That(status.State, Is.EqualTo(AgentState.Walking));
            Assert.That(status.Reason, Is.EqualTo(StatusReason.None));
            Assert.That(status.PartialPath, Is.False);
            Assert.That(status.PendingTiles, Is.EqualTo(0u));

            Assert.That(GE_TestScene_AddNavigationSurface(kNoSurface, out ulong nothing), Is.EqualTo(0));
            Assert.That(GE_TestScene_AddNavigationAgent(nothing, 1.5f, 1.5f, out ulong strayId), Is.EqualTo(0));
            var stray = Entity.FromBits(strayId);
            Assert.That(stray.Navigation.SetDestination(new WorldPosition { X = 14.5, Y = 0.0, Z = 14.5 }), Is.True);
            Assert.That(GE_TestScene_StepNavigation(1), Is.EqualTo(0));
            AgentStatus strayStatus = stray.Navigation.GetStatus();
            Assert.That(strayStatus.State, Is.EqualTo(AgentState.Waiting));
            Assert.That(strayStatus.Reason, Is.EqualTo(StatusReason.NoSurface));
        }
    }
}
