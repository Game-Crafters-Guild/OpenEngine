using System;
using System.Runtime.InteropServices;
using GameEngine.ECS;
using GameEngine.ECS.Internal;
using GameEngine.Interop;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Picks up, drops and swaps a held item between the bone sockets of characters. A socket is an entity with a
    /// <see cref="BoneSocket"/> under a character; a held item is any entity under a socket. Call each method on the main
    /// thread, where a C# system runs; a call from a job or a thread of your own is refused. A refused call changes
    /// nothing and throws <see cref="InvalidOperationException"/> with the engine's text, which names the fix.
    /// </summary>
    public static class BoneSocketApi
    {
        /// <summary>
        /// Puts <paramref name="item"/> under <paramref name="socket"/> at the local pose <paramref name="grip"/>, its
        /// place and turn in the hand in the socket's space, and cuts the motion history of the item and of everything
        /// under it, so the move draws no streak. A hold into another socket is a swap. The item is at the socket when the
        /// call returns only when the socket is Attached and a hierarchy pass has composed it; otherwise it takes its
        /// place from the next resolve pass. Returns the socket's state: <see cref="BoneSocketState.Attached"/> when the
        /// socket follows its bone; any other state says why it does not yet (a socket added in this frame is
        /// <see cref="BoneSocketState.Pending"/> until the next frame). The cut reaches drawing and particles, not
        /// physics: a kinematic body under the item moves by velocity across the jump and can push the bodies on its way.
        /// </summary>
        /// <exception cref="InvalidOperationException">
        /// The item or the socket is not alive (a socket that <c>Commands</c> creates exists from the next frame), the
        /// socket has no <see cref="BoneSocket"/>, the item has one, the socket is the item or under it, the grip holds a
        /// NaN or an infinity, or the call came from another thread than the main thread.
        /// </exception>
        public static unsafe BoneSocketState Hold(WorldHandle world, Entity item, Entity socket, in Transform grip)
        {
            Transform pose = grip;
            ThrowIfRefused(Native.Hold(world.Handle, item.Bits, socket.Bits, &pose, out byte state));
            return (BoneSocketState)state;
        }

        /// <summary>
        /// Drops <paramref name="item"/>: moves it under <paramref name="newParent"/>, or to the scene root when
        /// <paramref name="newParent"/> is <see cref="Entity.None"/>, with the world pose of its current
        /// <c>Transform</c>, and cuts the motion history of the item and of everything under it.
        /// </summary>
        /// <exception cref="InvalidOperationException">
        /// The item or the new parent is not alive, the item has a <see cref="BoneSocket"/>, the new parent is the item or
        /// under it, or the call came from another thread than the main thread.
        /// </exception>
        public static void Release(WorldHandle world, Entity item, Entity newParent)
        {
            ThrowIfRefused(Native.Release(world.Handle, item.Bits, newParent.Bits));
        }

        private static void ThrowIfRefused(int rc)
        {
            if (rc != (int)NativeResult.Ok)
                throw new InvalidOperationException(ScriptLastError.Read());
        }

        private static class Native
        {
            private const string DllName = "GameEngine.Native";

            [DllImport(DllName, EntryPoint = "GE_BoneSocket_Hold", CallingConvention = CallingConvention.Cdecl)]
            public static extern unsafe int Hold(ulong worldHandle, ulong itemId, ulong socketId, Transform* grip, out byte socketState);

            [DllImport(DllName, EntryPoint = "GE_BoneSocket_Release", CallingConvention = CallingConvention.Cdecl)]
            public static extern int Release(ulong worldHandle, ulong itemId, ulong newParentId);
        }
    }
}
