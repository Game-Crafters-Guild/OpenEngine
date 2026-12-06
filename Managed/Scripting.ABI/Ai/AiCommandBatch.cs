using System.ComponentModel;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Calls the <c>Apply</c> of an AI command for each of <paramref name="calls"/>. The code that the engine generates
    /// for an <see cref="AiCommandAttribute"/> class makes one from its <c>Apply</c>.
    /// </summary>
    [EditorBrowsable(EditorBrowsableState.Never)]
    public delegate void AiCommandBatch(AiCommandCalls calls);
}
