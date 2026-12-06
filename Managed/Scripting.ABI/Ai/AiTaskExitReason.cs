namespace GameEngine.Scripting
{
    /// <summary>Why an AI task (<see cref="AiTaskAttribute"/>) stops: the argument of its <c>Exit</c>.</summary>
    public enum AiTaskExitReason : byte
    {
        /// <summary>Its tick returned <see cref="AiTaskStatus.Succeeded"/> and the program read it.</summary>
        Completed,
        /// <summary>Its tick returned <see cref="AiTaskStatus.Failed"/>, or its <c>Enter</c> or <c>Tick</c>
        /// threw.</summary>
        Failed,
        /// <summary>The program left the task's state, or a script or a command gave the AI entity another
        /// program.</summary>
        Preempted,
        /// <summary>The program file changed and the task's state or task list did not stay, or the memory struct
        /// changed its size.</summary>
        Reloaded,
    }
}
