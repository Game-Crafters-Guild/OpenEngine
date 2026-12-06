using System;
using System.ComponentModel;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Sets <c>holds[i]</c> to true when a condition holds for <c>agents[i]</c>, whose arguments struct is at
    /// <c>i * argumentStride</c> of <paramref name="arguments"/> (one struct when the stride is 0). For generated code.
    /// </summary>
    [EditorBrowsable(EditorBrowsableState.Never)]
    public delegate void AiConditionBatch(ReadOnlySpan<Entity> agents, ReadOnlySpan<byte> arguments, int argumentStride,
        Span<bool> holds);
}
