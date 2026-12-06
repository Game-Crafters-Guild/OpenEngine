using System.Numerics;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The generated GameCamera class through the real GameEngine.Native: the table binds for the committed hash, and the
    /// try call crosses a Vector2 in and a WorldRay record out. The process is a standalone engine with no host, so there
    /// is no play surface and no camera, and the call answers false.
    /// </summary>
    public class GameCameraBindingTests
    {
        /// <summary>No surface and no camera give no ray.</summary>
        [Test]
        public void ScreenPointToRayAnswersFalseWithNoHost()
        {
            Assert.That(GameCamera.ScreenPointToRay(new Vector2(10f, 20f), out WorldRay _), Is.False);
        }
    }
}
