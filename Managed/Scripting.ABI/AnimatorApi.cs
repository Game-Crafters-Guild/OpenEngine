using System;
using System.Runtime.InteropServices;
using System.Text;
using GameEngine.ECS;
using GameEngine.ECS.Internal;
using GameEngine.Interop;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Clip and pose-graph playback on an entity's Animator. Force-state names:
    /// <see cref="PlayState"/> (hard cut) and <see cref="CrossFadeSeconds"/>
    /// (wall-clock seconds, not normalized to the clip's length).
    /// Graph parameters are StringId-hashed names; getters never invent a 0 default.
    /// The events playback fires arrive through <see cref="PollEvents"/>, and the world pose of a bone that a bone socket
    /// watches through <see cref="GetBoneWorldTransform"/>.
    /// </summary>
    public static class AnimatorApi
    {
        public static void PlayState(WorldHandle world, Entity entity, string animationName)
        {
            byte[] utf8 = Encode(animationName);
            int rc = Native.PlayStateOnEntity(world.Handle, entity.Bits, utf8, (uint)utf8.Length);
            ThrowIfFailed(rc, "PlayState");
        }

        public static void PlayState(WorldHandle world, Entity entity, Guid clipGuid)
        {
            int rc = Native.PlayStateClipOnEntity(world.Handle, entity.Bits, clipGuid.ToByteArray());
            ThrowIfFailed(rc, "PlayState");
        }

        public static void CrossFadeSeconds(WorldHandle world, Entity entity, string animationName, float blendSeconds)
        {
            byte[] utf8 = Encode(animationName);
            int rc = Native.CrossFadeSecondsOnEntity(world.Handle, entity.Bits, utf8, (uint)utf8.Length, blendSeconds);
            ThrowIfFailed(rc, "CrossFadeSeconds");
        }

        public static void CrossFadeSeconds(WorldHandle world, Entity entity, Guid clipGuid, float blendSeconds)
        {
            int rc = Native.CrossFadeSecondsClipOnEntity(world.Handle, entity.Bits, clipGuid.ToByteArray(), blendSeconds);
            ThrowIfFailed(rc, "CrossFadeSeconds");
        }

        public static void Pause(WorldHandle world, Entity entity)
        {
            ThrowIfFailed(Native.PauseOnEntity(world.Handle, entity.Bits), "Pause");
        }

        public static void Stop(WorldHandle world, Entity entity)
        {
            ThrowIfFailed(Native.StopOnEntity(world.Handle, entity.Bits), "Stop");
        }

        public static void Seek(WorldHandle world, Entity entity, float timeSeconds)
        {
            ThrowIfFailed(Native.SeekOnEntity(world.Handle, entity.Bits, timeSeconds), "Seek");
        }

        /// <summary>
        /// The clip time in seconds that <paramref name="entity"/> plays now: of its own <c>AnimatorRef</c>, or of the
        /// first animated mesh under its Animator. The engine computes it from the playback clock at each call. To move
        /// the time, call <see cref="Seek"/>. Call it on the main thread, where a C# system runs.
        /// </summary>
        /// <exception cref="InvalidOperationException">
        /// The entity plays no clip, is not alive, or the call came from another thread than the main thread. The text
        /// names the fix.
        /// </exception>
        public static float GetTime(WorldHandle world, Entity entity)
        {
            int rc = Native.GetTimeOnEntity(world.Handle, entity.Bits, out float timeSeconds);
            if (rc != (int)NativeResult.Ok)
                throw new InvalidOperationException(ScriptLastError.Read());
            return timeSeconds;
        }

        public static void PlayGraph(WorldHandle world, Entity entity, Guid graphGuid)
        {
            int rc = Native.PlayGraphOnEntity(world.Handle, entity.Bits, graphGuid.ToByteArray());
            ThrowIfFailed(rc, "PlayGraph");
        }

        public static void SetFloat(WorldHandle world, Entity entity, string name, float value)
        {
            byte[] utf8 = Encode(name);
            int rc = Native.SetFloatOnEntity(world.Handle, entity.Bits, utf8, (uint)utf8.Length, value);
            ThrowIfFailed(rc, "SetFloat");
        }

        public static void SetBool(WorldHandle world, Entity entity, string name, bool value)
        {
            byte[] utf8 = Encode(name);
            int rc = Native.SetBoolOnEntity(world.Handle, entity.Bits, utf8, (uint)utf8.Length, value ? 1 : 0);
            ThrowIfFailed(rc, "SetBool");
        }

        public static void SetTrigger(WorldHandle world, Entity entity, string name)
        {
            byte[] utf8 = Encode(name);
            int rc = Native.SetTriggerOnEntity(world.Handle, entity.Bits, utf8, (uint)utf8.Length);
            ThrowIfFailed(rc, "SetTrigger");
        }

        /// <summary>
        /// Copies into <paramref name="buffer"/> the animation events the entity's Animator fired in the last
        /// animation wave that no earlier call returned, in the order they fired, and returns how many. A buffer that
        /// fills leaves the rest for the next call. Each event is returned once, and the next animation wave replaces
        /// them with its own, so poll every frame an event matters. Allocates nothing. Call from a system's update,
        /// on whichever thread the scheduler runs it: the animation wave that writes the events runs before it. A
        /// thread of your own (<c>Task.Run</c>, a timer) can run while the wave writes, so a call from one is
        /// refused; post the poll to the main thread with <see cref="MainThread.Post"/>.
        /// </summary>
        /// <exception cref="InvalidOperationException">
        /// The entity is not alive or has no Animator, or the call came from a thread the engine does not schedule.
        /// </exception>
        public static int PollEvents(WorldHandle world, Entity entity, Span<AnimationEventRecord> buffer)
        {
            int count;
            int rc;
            unsafe
            {
                fixed (AnimationEventRecord* records = buffer)
                    rc = Native.PollEventsOnEntity(world.Handle, entity.Bits, records, buffer.Length, out count);
            }
            if (rc == (int)NativeResult.Fail)
                throw new InvalidOperationException(
                    "Animator PollEvents failed: it reads an Animator's events only on the engine's threads (from a system's update; from a thread of your own, post the poll with MainThread.Post); the engine log names any other cause.");
            ThrowIfFailed(rc, "PollEvents");
            return count;
        }

        /// <summary>
        /// The id <see cref="AnimationEventRecord.NameId"/> holds for an event named <paramref name="name"/>: the
        /// engine's StringId of the name, 64-bit FNV-1a over its UTF-8 bytes. Compute it once and keep it.
        /// </summary>
        public static ulong EventNameId(string name) => StringIds.Hash(name);

        /// <summary>
        /// The world pose of the bone with the key <paramref name="boneKey"/> on <paramref name="character"/> (the entity
        /// with the skeleton, or the root of its model): the frame of the last animation update, or the bind pose before
        /// the first one, under the character's current pose, with no scale. A bone's key is the text that
        /// <see cref="BoneSocket.BoneName"/> holds. Only a bone that a <see cref="BoneSocket"/> of the character watches
        /// answers: give the character a socket for each bone that a script asks about, best in its prefab, and ask once
        /// the socket's <see cref="BoneSocketStatus"/> is <see cref="BoneSocketState.Attached"/>. Call it on the main
        /// thread, where a C# system runs.
        /// </summary>
        /// <exception cref="InvalidOperationException">
        /// No socket watches the bone, the character has no skeleton or no bone with the key (the text names the closest
        /// key or each key of a tie, never a bone whose name states the other side), its model is still loading, the
        /// character is not alive, or the call came from another thread than the main thread. The text names the fix.
        /// </exception>
        public static BonePose GetBoneWorldTransform(WorldHandle world, Entity character, string boneKey)
        {
            byte[] utf8 = Encode(boneKey);
            int rc = Native.GetBoneWorldTransformOnEntity(world.Handle, character.Bits, utf8, (uint)utf8.Length, out BonePose pose);
            if (rc != (int)NativeResult.Ok)
                throw new InvalidOperationException(ScriptLastError.Read());
            return pose;
        }

        private static byte[] Encode(string value) =>
            string.IsNullOrEmpty(value) ? Array.Empty<byte>() : Encoding.UTF8.GetBytes(value);

        private static void ThrowIfFailed(int rc, string op)
        {
            if (rc != (int)NativeResult.Ok)
                throw new InvalidOperationException($"Animator {op} failed: {(NativeResult)rc}");
        }

        private static class Native
        {
            private const string DllName = "GameEngine.Native";

            [DllImport(DllName, EntryPoint = "GE_Animator_PlayStateOnEntity", CallingConvention = CallingConvention.Cdecl)]
            public static extern int PlayStateOnEntity(ulong worldHandle, ulong entityId, byte[] animationNameUtf8, uint animationNameLength);

            [DllImport(DllName, EntryPoint = "GE_Animator_PlayStateClipOnEntity", CallingConvention = CallingConvention.Cdecl)]
            public static extern int PlayStateClipOnEntity(ulong worldHandle, ulong entityId, byte[] clipGuidBytes);

            [DllImport(DllName, EntryPoint = "GE_Animator_CrossFadeSecondsOnEntity", CallingConvention = CallingConvention.Cdecl)]
            public static extern int CrossFadeSecondsOnEntity(ulong worldHandle, ulong entityId, byte[] animationNameUtf8, uint animationNameLength, float blendSeconds);

            [DllImport(DllName, EntryPoint = "GE_Animator_CrossFadeSecondsClipOnEntity", CallingConvention = CallingConvention.Cdecl)]
            public static extern int CrossFadeSecondsClipOnEntity(ulong worldHandle, ulong entityId, byte[] clipGuidBytes, float blendSeconds);

            [DllImport(DllName, EntryPoint = "GE_Animator_PauseOnEntity", CallingConvention = CallingConvention.Cdecl)]
            public static extern int PauseOnEntity(ulong worldHandle, ulong entityId);

            [DllImport(DllName, EntryPoint = "GE_Animator_StopOnEntity", CallingConvention = CallingConvention.Cdecl)]
            public static extern int StopOnEntity(ulong worldHandle, ulong entityId);

            [DllImport(DllName, EntryPoint = "GE_Animator_SeekOnEntity", CallingConvention = CallingConvention.Cdecl)]
            public static extern int SeekOnEntity(ulong worldHandle, ulong entityId, float timeSeconds);

            [DllImport(DllName, EntryPoint = "GE_Animator_GetTimeOnEntity", CallingConvention = CallingConvention.Cdecl)]
            public static extern int GetTimeOnEntity(ulong worldHandle, ulong entityId, out float timeSeconds);

            [DllImport(DllName, EntryPoint = "GE_Animator_PlayGraphOnEntity", CallingConvention = CallingConvention.Cdecl)]
            public static extern int PlayGraphOnEntity(ulong worldHandle, ulong entityId, byte[] graphGuidBytes);

            [DllImport(DllName, EntryPoint = "GE_Animator_SetFloatOnEntity", CallingConvention = CallingConvention.Cdecl)]
            public static extern int SetFloatOnEntity(ulong worldHandle, ulong entityId, byte[] nameUtf8, uint nameLength, float value);

            [DllImport(DllName, EntryPoint = "GE_Animator_SetBoolOnEntity", CallingConvention = CallingConvention.Cdecl)]
            public static extern int SetBoolOnEntity(ulong worldHandle, ulong entityId, byte[] nameUtf8, uint nameLength, int value);

            [DllImport(DllName, EntryPoint = "GE_Animator_SetTriggerOnEntity", CallingConvention = CallingConvention.Cdecl)]
            public static extern int SetTriggerOnEntity(ulong worldHandle, ulong entityId, byte[] nameUtf8, uint nameLength);

            [DllImport(DllName, EntryPoint = "GE_Animator_PollEventsOnEntity", CallingConvention = CallingConvention.Cdecl)]
            public static extern unsafe int PollEventsOnEntity(ulong worldHandle, ulong entityId, AnimationEventRecord* records, int recordCapacity, out int count);

            [DllImport(DllName, EntryPoint = "GE_Animator_GetBoneWorldTransformOnEntity", CallingConvention = CallingConvention.Cdecl)]
            public static extern int GetBoneWorldTransformOnEntity(ulong worldHandle, ulong characterId, byte[] boneKeyUtf8, uint boneKeyLength, out BonePose pose);
        }
    }
}
