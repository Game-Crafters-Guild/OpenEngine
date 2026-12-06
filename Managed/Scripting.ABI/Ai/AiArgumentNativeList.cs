using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

namespace GameEngine.Scripting
{
    /// <summary>
    /// The argument list of a registration as the engine's GE_AI_Argument, with the texts of all arguments in one
    /// UTF-8 buffer. Pin <see cref="Texts"/> and call <see cref="PointAt"/> before the call.
    /// </summary>
    internal sealed class AiArgumentNativeList
    {
        // The name, the caption and the unit of each argument.
        private const int kTextsPerArgument = 3;
        private const string kGeneratorFix =
            "Build the class with the engine's code generator, which writes its argument list.";

        private readonly int[] m_TextPlaces;

        private AiArgumentNativeList(byte[] texts, AiArgumentNative[] arguments, int[] textPlaces)
        {
            Texts = texts;
            Arguments = arguments;
            m_TextPlaces = textPlaces;
        }

        public byte[] Texts { get; }
        public AiArgumentNative[] Arguments { get; }

        // The list of `types` and `arguments` of a struct of `argumentBytes`, or null with the reason and its fix in
        // `refusal`.
        public static AiArgumentNativeList? Make(AiArgumentType[] types, AiArgumentAttribute[] arguments,
            int argumentBytes, out string refusal)
        {
            refusal = "";
            if (types.Length != arguments.Length)
            {
                refusal = $"it gives {types.Length} argument types for {arguments.Length} arguments. {kGeneratorFix}";
                return null;
            }
            if (argumentBytes > AiArgumentNative.MaxArgumentBytes)
            {
                refusal = $"its arguments struct is {argumentBytes} bytes, and the arguments of a task or a " +
                          $"condition take {AiArgumentNative.MaxArgumentBytes} bytes at most. Use fewer arguments.";
                return null;
            }
            var texts = new List<byte>();
            var natives = new AiArgumentNative[arguments.Length];
            var places = new int[arguments.Length * kTextsPerArgument];
            for (int index = 0; index < arguments.Length; index++)
            {
                AiArgumentAttribute argument = arguments[index];
                natives[index].Type = types[index];
                if (!WriteDefault(types[index], argument.Default, ref natives[index]))
                {
                    refusal = $"the default of its argument '{argument.Name}' is not of the argument's type. " +
                              kGeneratorFix;
                    return null;
                }
                int first = index * kTextsPerArgument;
                natives[index].NameLength = AddText(texts, argument.Name, out places[first]);
                natives[index].CaptionLength = AddText(texts, argument.Caption, out places[first + 1]);
                natives[index].UnitLength = AddText(texts, argument.Unit, out places[first + 2]);
            }
            return new AiArgumentNativeList(texts.ToArray(), natives, places);
        }

        // Points the texts of each argument into `texts`, the pinned Texts.
        public unsafe void PointAt(byte* texts)
        {
            for (int index = 0; index < Arguments.Length; index++)
            {
                int first = index * kTextsPerArgument;
                Arguments[index].Name = texts + m_TextPlaces[first];
                Arguments[index].Caption = texts + m_TextPlaces[first + 1];
                Arguments[index].Unit = texts + m_TextPlaces[first + 2];
            }
        }

        private static uint AddText(List<byte> texts, string text, out int place)
        {
            place = texts.Count;
            byte[] bytes = Encoding.UTF8.GetBytes(text);
            texts.AddRange(bytes);
            return (uint)bytes.Length;
        }

        // Writes `value` as the bytes of a field of `type` into the default of `native`; false when it is not of the
        // type. The generated code gives a float, a uint, three floats or the text of a GUID.
        private static unsafe bool WriteDefault(AiArgumentType type, object? value, ref AiArgumentNative native)
        {
            native.HasDefault = value != null ? 1u : 0u;
            if (value == null)
                return true;
            fixed (byte* bytes = native.Default)
            {
                var destination = new Span<byte>(bytes, AiArgumentNative.MaxDefaultBytes);
                switch (type, value)
                {
                    case (AiArgumentType.Number, float number):
                        MemoryMarshal.Write(destination, in number);
                        return true;
                    case (AiArgumentType.WholeNumber, uint whole):
                        MemoryMarshal.Write(destination, in whole);
                        return true;
                    case (AiArgumentType.Vector3, float[] { Length: 3 } vector):
                        MemoryMarshal.AsBytes(vector.AsSpan()).CopyTo(destination);
                        return true;
                    case (AiArgumentType.Asset, string text) when Guid.TryParse(text, out _):
                        AssetGuid asset = AssetGuid.Parse(text);
                        MemoryMarshal.Write(destination, in asset);
                        return true;
                    default:
                        return false;
                }
            }
        }
    }
}
