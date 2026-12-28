using System;
using System.Numerics;
using GameEngine.ECS;
using GameEngine.ECS.Internal;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// <see cref="HierarchyApi"/>, <see cref="BoneSocketApi"/> and <see cref="AnimatorApi.GetBoneWorldTransform"/>
    /// through the real GameEngine.Native: each call reaches the world, and a refused call throws with the engine's text,
    /// which names the fix. The test host runs no frame, so no socket attaches. The hold into an attached socket and the
    /// bone poses are tested natively (AnimationSystemTests, BoneSocketAbiTests).
    /// </summary>
    [NonParallelizable]
    public class BoneSocketBindingTests
    {
        /// <summary>SetParent moves an entity under another and back to the root; a parent under the entity is refused.</summary>
        [Test]
        public void SetParentMovesAnEntityAndRefusesALoop()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity table = world.CreateEmptyEntity("BoneSocketBindingTests.Table");
            Entity sword = world.CreateEmptyEntity("BoneSocketBindingTests.Sword");
            Entity flame = world.CreateEmptyEntity("BoneSocketBindingTests.Flame", sword);
            try
            {
                HierarchyApi.SetParent(world, sword, table, keepWorldPose: false);
                Assert.That(ComponentType<Parent>.Get(in world, sword).Entity, Is.EqualTo(table));

                InvalidOperationException loop = Assert.Throws<InvalidOperationException>(
                    () => HierarchyApi.SetParent(world, sword, flame, keepWorldPose: true))!;
                Assert.That(loop.Message, Does.Contain("HierarchyApi.SetParent").And.Contain("would form a loop"));
                Assert.That(ComponentType<Parent>.Get(in world, sword).Entity, Is.EqualTo(table));

                HierarchyApi.SetParent(world, sword, Entity.None, keepWorldPose: false);
                Assert.That(world.HasComponent(sword, ComponentType<Parent>.CachedId), Is.False);
                Assert.DoesNotThrow(() => HierarchyApi.CutTransformHistory(world, sword));
            }
            finally
            {
                world.DestroyEntity(flame);
                world.DestroyEntity(sword);
                world.DestroyEntity(table);
                ChunkQueryNative.FlushDeferredCommands(world.Handle);
            }
        }

        /// <summary>
        /// A hold into a socket that is not attached yet is done in the call and returns the socket's state; a release
        /// then drops the item to the scene root. A socket entity with no BoneSocket is refused.
        /// </summary>
        [Test]
        public void AHoldIsDoneInTheCallAndAReleaseDropsTheItem()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity knight = world.CreateEmptyEntity("BoneSocketBindingTests.Knight");
            Entity hand = world.CreateEmptyEntity("BoneSocketBindingTests.RightHand", knight);
            Entity sword = world.CreateEmptyEntity("BoneSocketBindingTests.Sword");
            try
            {
                InvalidOperationException notASocket = Assert.Throws<InvalidOperationException>(
                    () => BoneSocketApi.Hold(world, sword, hand, Transform.Identity))!;
                Assert.That(notASocket.Message, Does.Contain("BoneSocketApi.Hold").And.Contain("has no BoneSocket"));

                ComponentType<BoneSocket>.Set(in world, hand, new BoneSocket { HumanBone = HumanBone.RightHand });
                Transform grip = Transform.FromTRS(WorldPosition.FromVector3(new Vector3(0f, 0.05f, 0.12f)),
                    Quaternion.Identity, Vector3.One);
                Assert.That(BoneSocketApi.Hold(world, sword, hand, in grip), Is.EqualTo(BoneSocketState.Pending));
                Assert.That(ComponentType<Parent>.Get(in world, sword).Entity, Is.EqualTo(hand));
                Assert.That(ComponentType<Transform>.Get(in world, sword).Position.Z, Is.EqualTo(0.12f).Within(1e-6));

                BoneSocketApi.Release(world, sword, Entity.None);
                Assert.That(world.HasComponent(sword, ComponentType<Parent>.CachedId), Is.False);
            }
            finally
            {
                world.DestroyEntity(sword);
                world.DestroyEntity(hand);
                world.DestroyEntity(knight);
                ChunkQueryNative.FlushDeferredCommands(world.Handle);
            }
        }

        /// <summary>A bone query on an entity with no skeleton throws, and the text says which entity to pass.</summary>
        [Test]
        public void ABoneQueryWithNoSkeletonNamesTheFix()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity crate = world.CreateEmptyEntity("BoneSocketBindingTests.Crate");
            try
            {
                InvalidOperationException error = Assert.Throws<InvalidOperationException>(
                    () => AnimatorApi.GetBoneWorldTransform(world, crate, "hand_r"))!;
                Assert.That(error.Message, Does.Contain("AnimatorApi.GetBoneWorldTransform").And.Contain("SkeletonRef"));
            }
            finally
            {
                world.DestroyEntity(crate);
                ChunkQueryNative.FlushDeferredCommands(world.Handle);
            }
        }
    }
}
