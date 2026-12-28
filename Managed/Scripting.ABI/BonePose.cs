using System.Numerics;
using System.Runtime.InteropServices;

namespace GameEngine.Scripting
{
    /// <summary>
    /// The world pose of a bone, as <see cref="AnimatorApi.GetBoneWorldTransform"/> returns it: an exact position in
    /// world meters and a rotation, with no scale. Mirrors the native <c>GE_BonePose</c> (40 bytes).
    /// </summary>
    [StructLayout(LayoutKind.Sequential)]
    public readonly struct BonePose
    {
        /// <summary>The position of the bone in world meters.</summary>
        public readonly WorldPosition Position;

        /// <summary>The rotation of the bone in the world, x, y, z, w.</summary>
        public readonly Quaternion Rotation;
    }
}
