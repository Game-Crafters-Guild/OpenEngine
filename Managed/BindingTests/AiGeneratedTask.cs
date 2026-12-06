using GameEngine.Scripting;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// A C# task that registers through the generated code, as a game's does: it rests for 3 AI ticks from its Enter
    /// and then succeeds. It keeps its state in its memory only, so each loaded copy of this assembly behaves the same.
    /// Its native twin is BindingTest.Count of BindingTestScene (Tests/ScriptBindings).
    /// </summary>
    [AiTask("BindingTest.Cs.Rest")]
    public static class AiGeneratedTask
    {
        /// <summary>The AI ticks that the task rests.</summary>
        public const uint RestTicks = 3;

        /// <summary>The memory of one instance.</summary>
        public struct Memory
        {
            /// <summary>The AI tick at which the task succeeds.</summary>
            public uint EndTick;
        }

        /// <summary>Sets the end of the rest.</summary>
        public static void Enter(ref Memory memory, in AiTaskContext context) => memory.EndTick = context.Tick + RestTicks;

        /// <summary>Succeeds at the end of the rest.</summary>
        public static AiTaskStatus Tick(ref Memory memory, in AiTaskContext context) =>
            context.Tick >= memory.EndTick ? AiTaskStatus.Succeeded : AiTaskStatus.Running;
    }
}
