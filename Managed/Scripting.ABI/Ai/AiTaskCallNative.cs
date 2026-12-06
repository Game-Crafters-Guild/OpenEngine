using System.Runtime.InteropServices;

namespace GameEngine.Scripting
{
    /// <summary>
    /// The engine's GE_AI_TaskCall: the rows of one kind of one task in one AI tick. Row i is the instance of the task
    /// of <c>Agents[i]</c>; its memory struct is at <c>Memory + i * MemoryCells</c> cells of 4 bytes, and its arguments
    /// struct at <c>Arguments + i * ArgumentBytes</c> bytes.
    /// </summary>
    [StructLayout(LayoutKind.Sequential)]
    internal unsafe struct AiTaskCallNative
    {
        public Entity* Agents;
        public uint* Memory;
        public byte* Reasons;
        public byte* Results;
        public byte* EventRooms;
        public uint* RoomOf;
        public AiTaskEventNative* Events;
        public byte* OrderRooms;
        public AiTaskCommandNative* Orders;
        public byte* Arguments;
        public uint EventCapacity;
        public uint EventCount;
        public uint OrderCapacity;
        public uint OrderCount;
        public uint Count;
        public uint MemoryCells;
        public uint Tick;
        public uint ArgumentBytes;
    }
}
