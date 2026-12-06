using System.Numerics;
using GameEngine.ECS;
using GameEngine.ECS.Internal;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The ECS world API (<see cref="WorldHandle"/>, <see cref="ComponentType{T}"/>, <see cref="ChunkQueryNative"/>)
    /// takes and returns <see cref="Entity"/>, through the real GameEngine.Native: each call acts on the entity that it
    /// gets.
    /// </summary>
    [NonParallelizable]
    public class WorldApiEntityTests
    {
        private struct WorldApiProbe
        {
            public int Value;
        }

        /// <summary>An entity created under a parent has that parent, takes a name and a transform, and goes at the flush.</summary>
        [Test]
        public void AnEntityIsCreatedUnderItsParentNamedPlacedAndDestroyed()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity parent = world.CreateEmptyEntity("WorldApiEntityTests.Parent");
            Entity child = world.CreateEmptyEntity("WorldApiEntityTests.Child", parent);

            Assert.That(child.IsValid && child != parent, Is.True);
            Assert.That(world.IsEntityValid(child), Is.True);
            Assert.That(ComponentType<Parent>.Get(in world, child).Entity, Is.EqualTo(parent));

            world.SetName(child, "WorldApiEntityTests.Renamed");
            Assert.That(world.GetName(child), Is.EqualTo("WorldApiEntityTests.Renamed"));

            // The pose round trips through the Transform component.
            Matrix4x4 pose = Matrix4x4.CreateRotationY(0.5f) * Matrix4x4.CreateTranslation(3f, 1f, 2f);
            Transform placed = Transform.Identity;
            placed.FromMatrix4x4(pose);
            ComponentType<Transform>.Set(in world, child, in placed);
            Assert.That(ComponentType<Transform>.Get(in world, child).ToMatrix4x4(), Is.EqualTo(pose));

            world.DestroyEntity(child);
            world.DestroyEntity(parent);
            ChunkQueryNative.FlushDeferredCommands(world.Handle);
            Assert.That(world.IsEntityValid(child), Is.False);
            Assert.That(world.IsEntityValid(parent), Is.False);
        }

        /// <summary>The component calls write, read, test and remove the component of the entity that they get.</summary>
        [Test]
        public void TheComponentCallsActOnTheEntity()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity entity = world.CreateEmptyEntity("WorldApiEntityTests.Components");
            ulong type = ComponentType<WorldApiProbe>.CachedId;
            try
            {
                ComponentType<WorldApiProbe>.Set(in world, entity, new WorldApiProbe { Value = 7 });
                Assert.That(ComponentType<WorldApiProbe>.Get(in world, entity).Value, Is.EqualTo(7));

                world.SetComponentBytes(entity, type, new byte[] { 9, 0, 0, 0 });
                Assert.That(world.GetComponentBytes(entity, type), Is.EqualTo(new byte[] { 9, 0, 0, 0 }));
                var into = new byte[4];
                Assert.That(world.TryGetComponentBytesInto(entity, type, into, out uint written), Is.True);
                Assert.That(written, Is.EqualTo(4u));
                Assert.That(into[0], Is.EqualTo(9));

                Assert.That(world.HasComponent(entity, type), Is.True);
                Assert.That(world.IsEnabled<WorldApiProbe>(entity), Is.True);
                world.RemoveComponent(entity, type);
                Assert.That(world.HasComponent(entity, type), Is.False);
            }
            finally
            {
                world.DestroyEntity(entity);
                ChunkQueryNative.FlushDeferredCommands(world.Handle);
            }
        }

        /// <summary>A despawn destroys the root that it gets.</summary>
        [Test]
        public void ADespawnDestroysTheRootThatItGets()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity root = world.CreateEmptyEntity("WorldApiEntityTests.Root");

            ChunkQueryNative.DespawnPrefab(world.Handle, root);
            ChunkQueryNative.FlushDeferredCommands(world.Handle);
            Assert.That(world.IsEntityValid(root), Is.False);
        }

        /// <summary>An entity that CreateEntityRaw creates is in the entities of its chunk.</summary>
        [Test]
        public void TheChunkCallsReadTheEntity()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            ulong type = ComponentType<WorldApiProbe>.CachedId;
            Entity entity = ChunkQueryNative.CreateEntityRaw(world.Handle);
            ComponentType<WorldApiProbe>.Set(in world, entity, new WorldApiProbe { Value = 1 });
            Assert.That(ChunkQueryNative.HasComponent(world.Handle, entity, type), Is.True);

            bool inChunk = IsInAProbeChunk(world, entity);
            world.DestroyEntity(entity);
            ChunkQueryNative.FlushDeferredCommands(world.Handle);
            Assert.That(inChunk, Is.True);
        }

        /// <summary>An entity that SetEntityEnabled switches off leaves the queries.</summary>
        [Test]
        public void AnEntitySwitchedOffLeavesTheQueries()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity entity = world.CreateEmptyEntity("WorldApiEntityTests.Disabled");
            try
            {
                ComponentType<WorldApiProbe>.Set(in world, entity, new WorldApiProbe { Value = 2 });
                Assert.That(IsInAProbeChunk(world, entity), Is.True);

                ChunkQueryNative.SetEntityEnabled(world.Handle, entity, false);
                ChunkQueryNative.FlushDeferredCommands(world.Handle);
                Assert.That(IsInAProbeChunk(world, entity), Is.False);
            }
            finally
            {
                world.DestroyEntity(entity);
                ChunkQueryNative.FlushDeferredCommands(world.Handle);
            }
        }

        // True when a chunk of a query on WorldApiProbe holds the entity.
        private static bool IsInAProbeChunk(WorldHandle world, Entity entity)
        {
            ulong query = ChunkQueryNative.CreateCachedQuery(world.Handle,
                new[] { ComponentType<WorldApiProbe>.CachedId }, ReadOnlySpan<ulong>.Empty);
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
    }
}
