using System;
using System.ComponentModel;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Fills <c>values[i]</c> with an input's value for <c>agents[i]</c>. The code that the engine generates for an
    /// <see cref="AiInputAttribute"/> class makes one from its <c>Read</c> method.
    /// </summary>
    [EditorBrowsable(EditorBrowsableState.Never)]
    public delegate void AiInputBatch(ReadOnlySpan<Entity> agents, Span<float> values);
}
