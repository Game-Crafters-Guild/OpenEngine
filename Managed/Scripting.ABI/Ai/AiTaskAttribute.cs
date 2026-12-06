using System;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Gives a state-tree program a task that a program file names in a state's <c>"tasks"</c>. The static class
    /// declares <c>public static AiTaskStatus Tick(ref TMemory memory, in AiTaskContext context)</c>, and may declare
    /// <c>public static void Enter(ref TMemory memory, in AiTaskContext context)</c> and
    /// <c>public static void Exit(ref TMemory memory, in AiTaskContext context, AiTaskExitReason reason)</c>; with no
    /// memory, the methods leave out the memory parameter. A method that reads the task's arguments takes
    /// <c>in TArguments arguments</c> as its last parameter, where the fields of <c>TArguments</c> have
    /// <see cref="AiArgumentAttribute"/>. The engine calls the methods on the thread that runs the AI,
    /// in one batch after the AI's decisions of each AI tick, and never on a job thread. The program reads the result of
    /// a tick at the AI entity's next decision.
    /// </summary>
    [AttributeUsage(AttributeTargets.Class, Inherited = false)]
    public sealed class AiTaskAttribute : Attribute
    {
        /// <summary>Gives the task the name <paramref name="name"/>.</summary>
        public AiTaskAttribute(string name) => Name = name;

        /// <summary>The name that a program file gives in a state's <c>"tasks"</c>.</summary>
        public string Name { get; }
    }
}
