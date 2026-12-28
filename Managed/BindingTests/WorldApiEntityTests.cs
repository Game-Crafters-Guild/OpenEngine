using System.Numerics;
using System.Runtime.InteropServices;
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
        private const string kScene = "BindingTestScene";

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_DeriveHierarchyState();

        internal struct WorldApiProbe : IComponent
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

        /// <summary>
        /// IsEnabled is the entity's own switch. IsEnabledInHierarchy is false below a parent that is off too. Both
        /// answer for an entity that nothing switched off yet.
        /// </summary>
        [Test]
        public void TheSwitchOfAnEntityAndOfItsParentsIsRead()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity zone = world.CreateEmptyEntity("WorldApiEntityTests.Zone");
            Entity crate = world.CreateEmptyEntity("WorldApiEntityTests.Crate", zone);
            try
            {
                Assert.That(States(), Is.EqualTo("zone on on, crate on on"));

                Switch(crate, false);
                Assert.That(States(), Is.EqualTo("zone on on, crate off off"));

                Switch(crate, true);
                Switch(zone, false);
                Assert.That(GE_TestScene_DeriveHierarchyState(), Is.EqualTo(0));
                Assert.That(States(), Is.EqualTo("zone off off, crate on off"));
            }
            finally
            {
                world.DestroyEntity(crate);
                world.DestroyEntity(zone);
                ChunkQueryNative.FlushDeferredCommands(world.Handle);
            }

            void Switch(Entity entity, bool enabled)
            {
                ChunkQueryNative.SetEntityEnabled(world.Handle, entity, enabled);
                ChunkQueryNative.FlushDeferredCommands(world.Handle);
            }

            string States() => $"zone {StateOf(zone)}, crate {StateOf(crate)}";

            string StateOf(Entity entity) =>
                (world.IsEnabled(entity) ? "on" : "off") + (world.IsEnabledInHierarchy(entity) ? " on" : " off");
        }

        /// <summary>Each call on the switch of an entity that is not alive is refused, and names the fix.</summary>
        [Test]
        public void TheSwitchOfAnEntityThatIsNotAliveIsRefusedWithTheFix()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity gone = world.CreateEmptyEntity("WorldApiEntityTests.Gone");
            world.DestroyEntity(gone);
            ChunkQueryNative.FlushDeferredCommands(world.Handle);

            foreach (Action<Entity> call in new Action<Entity>[]
                     {
                         entity => world.IsEnabled(entity),
                         entity => world.IsEnabledInHierarchy(entity),
                         entity => ChunkQueryNative.SetEntityEnabled(world.Handle, entity, true),
                     })
            {
                Assert.That(() => call(Entity.None), Throws.InvalidOperationException.With.Message.EqualTo(
                    "The entity is Entity.None. Pick an entity in the field, or set it in code."));
                Assert.That(() => call(gone), Throws.InvalidOperationException.With.Message.EqualTo(
                    $"Entity {gone} was destroyed. Ask IsEntityValid before the call."));
            }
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

        /// <summary>
        /// A query with IncludeDisabled, which an [IncludeDisabled] system has, visits an entity that is off, one under a
        /// parent that is off, and one whose component is off, and reads an optional component that is off. The same
        /// query without the call visits none of them.
        /// </summary>
        [Test]
        public void AQueryWithDisabledVisitsWhatIsOff()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity zone = world.CreateEmptyEntity("WorldApiEntityTests.Zone");
            Entity inZone = CreateProbe("WorldApiEntityTests.InZone", zone);
            Entity off = CreateProbe("WorldApiEntityTests.Off", Entity.None);
            Entity componentOff = CreateProbe("WorldApiEntityTests.ComponentOff", Entity.None);
            var hidden = new[] { inZone, off, componentOff };
            try
            {
                new EntityCommands(world.Handle).SetEnabled<WorldApiProbe>(componentOff, false);
                ChunkQueryNative.SetEntityEnabled(world.Handle, zone, false);
                ChunkQueryNative.SetEntityEnabled(world.Handle, off, false);
                ChunkQueryNative.FlushDeferredCommands(world.Handle);
                Assert.That(GE_TestScene_DeriveHierarchyState(), Is.EqualTo(0));

                Assert.That(hidden.Where(entity => IsInAProbeChunk(world, entity)), Is.Empty);
                Assert.That(hidden.Where(entity => IsInAProbeChunk(world, entity, includeDisabled: true)), Is.EqualTo(hidden));
                Assert.That(ReadsTheProbeAsOptional(world, componentOff, includeDisabled: false), Is.False);
                Assert.That(ReadsTheProbeAsOptional(world, componentOff, includeDisabled: true), Is.True);
            }
            finally
            {
                foreach (Entity entity in hidden.Append(zone))
                    world.DestroyEntity(entity);
                ChunkQueryNative.FlushDeferredCommands(world.Handle);
            }

            Entity CreateProbe(string name, Entity parent)
            {
                Entity entity = world.CreateEmptyEntity(name, parent);
                ComponentType<WorldApiProbe>.Set(in world, entity, new WorldApiProbe { Value = 3 });
                return entity;
            }
        }

        /// <summary>
        /// The engine's table of the ECS functions has the size of the C# mirror. A table of the same size with another
        /// version has another function in the same place, so it is refused with the fix. A larger one is newer and fits.
        /// </summary>
        [Test]
        public void ATableOfTheSameSizeWithAnotherVersionIsRefused()
        {
            GE_ECS_Interface_v4 table = EcsInterfaceTable.Acquire();
            Assert.That(table.sizeBytes, Is.EqualTo((uint)Marshal.SizeOf<GE_ECS_Interface_v4>()));
            Assert.That(table.CachedQueryIncludeDisabled, Is.Not.EqualTo((nint)0));

            const uint kOther = (4u << 16) | 1u;
            Assert.That(() => EcsInterfaceTable.RequireThisTable(table.sizeBytes, kOther),
                Throws.InvalidOperationException.With.Message.Contains("ECS interface 4.1").And.Message.Contains("same source tree"));
            Assert.That(() => EcsInterfaceTable.RequireThisTable(table.sizeBytes + 8, kOther), Throws.Nothing);
        }

        // Whether an optional WorldApiProbe of `entity` is there for a query on its Name.
        private static bool ReadsTheProbeAsOptional(WorldHandle world, Entity entity, bool includeDisabled) =>
            IsInAChunk(world, entity, Ecs.GetComponentTypeIdByName("GameEngine::Components::Name"), includeDisabled,
                ComponentType<WorldApiProbe>.CachedId);

        // True when a chunk of a query on WorldApiProbe holds the entity.
        private static bool IsInAProbeChunk(WorldHandle world, Entity entity, bool includeDisabled = false) =>
            IsInAChunk(world, entity, ComponentType<WorldApiProbe>.CachedId, includeDisabled, optional: 0);

        // True when a chunk of a query on `required` holds the entity, and its archetype has `optional` unless that is 0.
        private static bool IsInAChunk(WorldHandle world, Entity entity, ulong required, bool includeDisabled, ulong optional)
        {
            ulong query = ChunkQueryNative.CreateCachedQuery(world.Handle, new[] { required }, ReadOnlySpan<ulong>.Empty);
            try
            {
                if (includeDisabled)
                    ChunkQueryNative.IncludeDisabled(query);
                ChunkQueryNative.ResetQuery(query, out int archetypeCount);
                for (int archetype = 0; archetype < archetypeCount; archetype++)
                {
                    ChunkQueryNative.GetArchetypeInfo(query, archetype, out _, out int chunkCount);
                    for (int chunk = 0; chunk < chunkCount; chunk++)
                    {
                        if (ChunkQueryNative.GetChunkEntities(query, archetype, chunk).Contains(entity))
                            return optional == 0 || ChunkQueryNative.ArchetypeHasComponent(query, archetype, optional);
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
