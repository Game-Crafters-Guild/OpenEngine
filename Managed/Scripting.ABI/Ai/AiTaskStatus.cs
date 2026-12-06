namespace GameEngine.Scripting
{
    /// <summary>The result of one tick of an AI task (<see cref="AiTaskAttribute"/>).</summary>
    public enum AiTaskStatus : byte
    {
        /// <summary>The task goes on; the program ticks it at the next decision.</summary>
        Running,
        /// <summary>The task is done; the program exits it with <see cref="AiTaskExitReason.Completed"/>.</summary>
        Succeeded,
        /// <summary>The task cannot go on; the program exits it with <see cref="AiTaskExitReason.Failed"/>.</summary>
        Failed,
    }
}
