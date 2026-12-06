using System.Runtime.InteropServices;

namespace GameEngine.Scripting
{
    /// <summary>
    /// The engine's GE_AI_Argument: one argument of a registration, with UTF-8 texts that the engine copies, and its
    /// default as the bytes of its field when <see cref="HasDefault"/> is 1.
    /// </summary>
    [StructLayout(LayoutKind.Sequential)]
    internal unsafe struct AiArgumentNative
    {
        /// <summary>The bytes of the largest default: an <see cref="AssetGuid"/>.</summary>
        public const int MaxDefaultBytes = 16;

        /// <summary>The most bytes of an arguments struct: kMaxScriptArgumentBytes of the engine's registry.</summary>
        public const int MaxArgumentBytes = 64;

        public byte* Name;
        public uint NameLength;
        public AiArgumentType Type;
        public byte* Caption;
        public uint CaptionLength;
        public uint HasDefault;
        public byte* Unit;
        public uint UnitLength;
        public uint Padding;
        public fixed byte Default[MaxDefaultBytes];
    }
}
