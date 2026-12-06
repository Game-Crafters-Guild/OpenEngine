using System.Runtime.InteropServices;

namespace GameEngine.Scripting
{
    /// <summary>
    /// The engine's GE_AI_CommandCall: the orders of one command in one AI tick. Order i is of <c>Agents[i]</c>, and its
    /// data is the <c>DataSize</c> bytes at <c>Data + i * DataSize</c>. <c>World</c> is the handle of the world of the
    /// AI that gave the orders.
    /// </summary>
    [StructLayout(LayoutKind.Sequential)]
    internal unsafe struct AiCommandCallNative
    {
        public ulong World;
        public Entity* Agents;
        public byte* Data;
        public uint DataSize;
        public uint Count;
    }
}
