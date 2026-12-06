using System.Runtime.InteropServices;

namespace GameEngine.Scripting
{
    /// <summary>The engine's GE_AI_TaskEvent: an event that a task posts in its call, from the AI entity of row
    /// <see cref="Row"/>.</summary>
    [StructLayout(LayoutKind.Sequential)]
    internal struct AiTaskEventNative
    {
        public Entity Target;
        public uint Payload0;
        public uint Payload1;
        public uint Row;
        public ushort Type;
        public ushort Padding;
    }
}
