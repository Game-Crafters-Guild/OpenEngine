using System;
using System.Runtime.InteropServices;
using GameEngine.ECS;
using GameEngine.ECS.Internal;
using GameEngine.Interop;

namespace GameEngine.Scripting
{
    /// <summary>
    /// The parent of an entity, and the cut of its motion history. Each call changes the world at once. Call it on the
    /// main thread, where a C# system runs; a call from a job or a thread of your own is refused. A refused call changes
    /// nothing and throws <see cref="InvalidOperationException"/> with the engine's text, which names the fix.
    /// </summary>
    public static class HierarchyApi
    {
        /// <summary>
        /// Moves <paramref name="entity"/> under <paramref name="parent"/>, or to the scene root when
        /// <paramref name="parent"/> is <see cref="Entity.None"/>. With <paramref name="keepWorldPose"/>, the entity keeps
        /// the world pose of the last transform hierarchy pass and its <c>Transform</c> becomes the local pose that holds
        /// it there. Without it, its <c>Transform</c> stays, so it takes its place under the new parent: call
        /// <see cref="CutTransformHistory"/> too when that move is a jump.
        /// </summary>
        /// <exception cref="InvalidOperationException">
        /// The entity or the parent is not alive, the parent is the entity or under it (the hierarchy would form a loop),
        /// the chain above the parent is deeper than the hierarchy's depth limit, or the call came from another thread
        /// than the main thread.
        /// </exception>
        public static void SetParent(WorldHandle world, Entity entity, Entity parent, bool keepWorldPose)
        {
            ThrowIfRefused(Native.SetParent(world.Handle, entity.Bits, parent.Bits, keepWorldPose ? 1 : 0));
        }

        /// <summary>
        /// Marks <paramref name="root"/> and every entity under it as moved by a jump: the next frame draws them at their
        /// new place with no motion (no motion blur or anti-aliasing streak from the old place), and a particle emitter
        /// under them spawns at its new place only. Call it in the frame of a teleport or a camera cut, or in the step of
        /// a teleport in <c>OnFixedUpdate</c>: no frame then draws a place between the old one and the new one. A hold or
        /// a release of <see cref="BoneSocketApi"/> cuts the history itself. The cut reaches drawing and particles, not
        /// physics: a kinematic body under <paramref name="root"/> moves by velocity across the jump and can push the
        /// bodies on its way.
        /// </summary>
        /// <exception cref="InvalidOperationException">
        /// The entity is not alive, or the call came from another thread than the main thread.
        /// </exception>
        public static void CutTransformHistory(WorldHandle world, Entity root)
        {
            ThrowIfRefused(Native.CutTransformHistory(world.Handle, root.Bits));
        }

        private static void ThrowIfRefused(int rc)
        {
            if (rc != (int)NativeResult.Ok)
                throw new InvalidOperationException(ScriptLastError.Read());
        }

        private static class Native
        {
            private const string DllName = "GameEngine.Native";

            [DllImport(DllName, EntryPoint = "GE_Hierarchy_SetParent", CallingConvention = CallingConvention.Cdecl)]
            public static extern int SetParent(ulong worldHandle, ulong entityId, ulong parentId, int keepWorldPose);

            [DllImport(DllName, EntryPoint = "GE_Hierarchy_CutTransformHistory", CallingConvention = CallingConvention.Cdecl)]
            public static extern int CutTransformHistory(ulong worldHandle, ulong rootId);
        }
    }
}
