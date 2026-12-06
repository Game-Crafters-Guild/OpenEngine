using System.ComponentModel;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Calls one method of an AI task for each of <paramref name="calls"/>. The code that the engine generates for an
    /// <see cref="AiTaskAttribute"/> class makes one from each of its <c>Enter</c>, <c>Tick</c> and <c>Exit</c>.
    /// </summary>
    [EditorBrowsable(EditorBrowsableState.Never)]
    public delegate void AiTaskBatch(AiTaskCalls calls);
}
