using GameEngine.ECS;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The generated mirrors of the engine's components through the real GameEngine.Native: <c>new T()</c> copies the
    /// engine's defaults, and <c>ComponentType&lt;T&gt;.Set</c> writes a mirror through the script entry, which
    /// refuses a component the engine owns.
    /// </summary>
    [NonParallelizable]
    public class EngineComponentMirrorTests
    {
        /// <summary><c>new MeshRenderer()</c> is <c>MeshRenderer{}</c> in C++: drawn, casting and receiving shadows.</summary>
        [Test]
        public void NewTakesTheEngineDefaults()
        {
            var renderer = new MeshRenderer();

            Assert.That(renderer.ShadowCasting, Is.EqualTo(ShadowCasting.On));
            Assert.That(renderer.ReceiveShadows, Is.True);
            Assert.That(renderer.MotionVectors, Is.True);
            Assert.That(default(MeshRenderer).ReceiveShadows, Is.False, "default(T) stays all zeros");
        }

        /// <summary>The Transform builders start from <c>default</c>, so they need no engine: a +Y yaw sends +Z toward +X.</summary>
        [Test]
        public void TransformBuildersNeedNoDefaults()
        {
            Assert.That(Transform.Identity.ToMatrix4x4(), Is.EqualTo(System.Numerics.Matrix4x4.Identity));

            var yaw = System.Numerics.Quaternion.CreateFromAxisAngle(System.Numerics.Vector3.UnitY, MathF.PI / 2f);
            Transform turned = Transform.FromTRS(new WorldPosition { X = 1.0, Y = 2.0, Z = 3.0 }, yaw, System.Numerics.Vector3.One);
            Assert.That(turned.Forward.X, Is.EqualTo(1f).Within(1e-5f));
            Assert.That(turned.Position, Is.EqualTo(new WorldPosition { X = 1.0, Y = 2.0, Z = 3.0 }));
        }

        /// <summary>The exact Position field is the one position surface: a move at 300 km stays in doubles, and no float accessor exists.</summary>
        [Test]
        public void PositionIsExactAndHasNoFloatAccessor()
        {
            Transform t = Transform.Identity;
            t.Position = new WorldPosition { X = 300000.0001, Y = 1200.0001, Z = -299000.0001 };
            t.Position += new System.Numerics.Vector3(0.5f, 0f, 0f);

            Assert.That(t.Position, Is.EqualTo(new WorldPosition { X = 300000.0001 + 0.5, Y = 1200.0001, Z = -299000.0001 }));
            var flags = System.Reflection.BindingFlags.Public | System.Reflection.BindingFlags.Instance;
            foreach (string accessor in new[] { "X", "Y", "Z", "GetPosition", "SetPosition" })
            {
                Assert.That(typeof(Transform).GetMember(accessor, flags), Is.Empty, accessor);
                Assert.That(typeof(WorldTransform).GetMember(accessor, flags), Is.Empty, accessor);
            }
        }

        /// <summary>Rotate keeps the position in doubles: an entity at 300 km does not move when it turns.</summary>
        [Test]
        public void RotateKeepsAFarPositionExact()
        {
            Transform far = Transform.Identity;
            far.Position = new WorldPosition { X = 300000.0001, Y = 1200.0001, Z = -299000.0001 };
            far.Rotate(System.Numerics.Quaternion.CreateFromAxisAngle(System.Numerics.Vector3.UnitY, MathF.PI / 2f));

            Assert.That(far.Position, Is.EqualTo(new WorldPosition { X = 300000.0001, Y = 1200.0001, Z = -299000.0001 }));
            Assert.That(far.Forward.X, Is.EqualTo(1f).Within(1e-5f));
        }

        /// <summary>The padding the hierarchy compares as bytes is not public: a script cannot make it nonzero.</summary>
        [Test]
        public void TransformPaddingIsNotPublic()
        {
            var flags = System.Reflection.BindingFlags.Public | System.Reflection.BindingFlags.Instance;
            Assert.That(typeof(Transform).GetField("Padding", flags), Is.Null);
            Assert.That(typeof(Transform).GetProperty("Padding", flags), Is.Null);
        }

        /// <summary>ToMatrix4x4 is a System.Numerics matrix: it moves and turns a point as Vector3.Transform expects.</summary>
        [Test]
        public void ToMatrix4x4WorksWithSystemNumerics()
        {
            var yaw = System.Numerics.Quaternion.CreateFromAxisAngle(System.Numerics.Vector3.UnitY, MathF.PI / 2f);
            var position = new System.Numerics.Vector3(1f, 2f, 3f);
            System.Numerics.Matrix4x4 matrix = Transform.FromTRS(WorldPosition.FromVector3(position), yaw, System.Numerics.Vector3.One).ToMatrix4x4();

            Assert.That(matrix.Translation, Is.EqualTo(position));
            System.Numerics.Vector3 moved = System.Numerics.Vector3.Transform(System.Numerics.Vector3.UnitZ, matrix);
            Assert.That(System.Numerics.Vector3.Distance(moved, new System.Numerics.Vector3(2f, 2f, 3f)), Is.LessThan(1e-5f));

            Transform back = default;
            back.FromMatrix4x4(matrix);
            Assert.That(back.ToMatrix4x4(), Is.EqualTo(matrix));
        }

        /// <summary>FromMatrix4x4 refuses a projective matrix with a message that names the fix, and leaves the transform as it was.</summary>
        [Test]
        public void FromMatrix4x4RefusesAProjectiveMatrix()
        {
            System.Numerics.Matrix4x4 projective = System.Numerics.Matrix4x4.CreatePerspectiveFieldOfView(1f, 1f, 0.1f, 100f);
            Transform t = Transform.Identity;

            var refusal = Assert.Throws<ArgumentException>(() => t.FromMatrix4x4(projective));
            Assert.That(refusal!.Message, Does.Contain("affine"));
            Assert.That(refusal.Message, Does.Contain("FromTRS"));
            Assert.That(t.ToMatrix4x4(), Is.EqualTo(System.Numerics.Matrix4x4.Identity));
        }

        /// <summary>FromMatrix4x4 accepts a fourth column within the affine tolerance and refuses one past it, as the C++ check does.</summary>
        [Test]
        public void FromMatrix4x4AcceptsRoundingInTheFourthColumn()
        {
            System.Numerics.Matrix4x4 rounded = System.Numerics.Matrix4x4.Identity;
            rounded.M34 = 1e-6f;
            Transform t = Transform.Identity;
            Assert.DoesNotThrow(() => t.FromMatrix4x4(rounded));

            System.Numerics.Matrix4x4 projective = System.Numerics.Matrix4x4.Identity;
            projective.M34 = 1e-3f;
            Assert.Throws<ArgumentException>(() => t.FromMatrix4x4(projective));
        }

        /// <summary>SendEvent queues named events until the queue is full, then refuses.</summary>
        [Test]
        public void SendEventQueuesUntilTheQueueIsFull()
        {
            ParticlePlayback playback = default;
            int queued = 0;
            while (playback.SendEvent(new StringId(7)))
                queued++;
            Assert.That(queued, Is.EqualTo(8));
            Assert.That(playback.PendingEventCount, Is.EqualTo(8u));
            Assert.That(playback.PendingEvents[7], Is.EqualTo(new StringId(7)));
        }

        /// <summary>A script adds a ground streaming source to an entity and sets its radius; a new one keeps one window.</summary>
        [Test]
        public void AScriptAddsAGroundStreamingSourceWithARadius()
        {
            Assert.That(new GroundStreamingSource().Radius, Is.EqualTo(0.0f));
            WorldHandle world = Ecs.PrimaryWorld;
            Entity spawn = world.CreateEmptyEntity("EngineComponentMirrorTests.Spawn");
            try
            {
                var source = new GroundStreamingSource { Radius = 50.0f };
                ComponentType<GroundStreamingSource>.Set(in world, spawn, in source);
                Assert.That(ComponentType<GroundStreamingSource>.Get(in world, spawn).Radius, Is.EqualTo(50.0f));
            }
            finally
            {
                world.DestroyEntity(spawn);
            }
        }

        /// <summary>A script switches a proxy to Shadows Only; WorldTransform, which the engine writes, is refused.</summary>
        [Test]
        public void SetWritesAMirrorAndRefusesAComponentTheEngineOwns()
        {
            WorldHandle world = Ecs.PrimaryWorld;
            Entity proxy = world.CreateEmptyEntity("EngineComponentMirrorTests.Proxy");
            try
            {
                var renderer = new MeshRenderer { ShadowCasting = ShadowCasting.ShadowsOnly };
                ComponentType<MeshRenderer>.Set(in world, proxy, in renderer);
                Assert.That(ComponentType<MeshRenderer>.Get(in world, proxy).ShadowCasting, Is.EqualTo(ShadowCasting.ShadowsOnly));

                WorldTransform placed = ComponentType<WorldTransform>.Get(in world, proxy);
                var refused = Assert.Throws<InvalidOperationException>(() => ComponentType<WorldTransform>.Set(in world, proxy, in placed));
                Assert.That(refused!.Message, Does.Contain("A script cannot write WorldTransform: it is owned by the engine and written by TransformHierarchySystem"));
            }
            finally
            {
                world.DestroyEntity(proxy);
            }
        }
    }
}
