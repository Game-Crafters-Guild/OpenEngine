using System.Runtime.InteropServices;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The timeline's method listener through the real GameEngine.Native: the engine passes the entity of a method event
    /// as the handle's 64-bit value, and the listener gets that entity whole. BindingTestScene (Tests/ScriptBindings)
    /// delivers the event, as a playing timeline does.
    /// </summary>
    [NonParallelizable]
    public class TimelineMethodListenerTests
    {
        private const string kScene = "BindingTestScene";

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_DispatchTimelineMethod(ulong entity,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string methodName);

        /// <summary>A generated call starts the standalone engine the scene needs.</summary>
        [OneTimeSetUp]
        public void StartEngine()
        {
            Assert.That(Physics.RayCast(new WorldPosition(), System.Numerics.Vector3.UnitZ, out RayHit _), Is.False);
        }

        /// <summary>The listener gets the entity of the event with its index and its version, not the low 32 bits.</summary>
        [Test]
        public void TheListenerGetsTheEntityOfTheEventWhole()
        {
            Entity entity = Entity.FromBits((3UL << 32) | 1_048_576UL);
            var heard = new List<(Entity Entity, string Method)>();
            TimelineApi.SetMethodListener((target, method, arguments) => heard.Add((target, method)));
            try
            {
                Assert.That(GE_TestScene_DispatchTimelineMethod(entity.Bits, "OnCue"), Is.EqualTo(0));
            }
            finally
            {
                TimelineApi.SetMethodListener(null);
            }

            Assert.That(heard, Is.EqualTo(new[] { (entity, "OnCue") }));
        }
    }
}
