using System.Runtime.InteropServices;

namespace GameEngine.Scripting
{
    /// <summary>The engine's GE_AI_TaskCommand: an order that a task gives in its call, from the AI entity of row
    /// <see cref="Row"/>, with <see cref="Size"/> bytes of data.</summary>
    [StructLayout(LayoutKind.Sequential)]
    internal unsafe struct AiTaskCommandNative
    {
        /// <summary>The most bytes of the data of one order.</summary>
        public const int MaxDataBytes = 64;

        public uint Row;
        public ushort Command;
        public ushort Size;
        public fixed byte Data[MaxDataBytes];
    }
}
