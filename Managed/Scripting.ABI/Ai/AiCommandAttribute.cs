using System;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Gives the AI a command that a C# task gives by this name (<see cref="AiTaskContext.IssueCommand{TData}"/>). The
    /// static class declares <c>public static void Apply(Entity agent, in TData data)</c>, or
    /// <c>public static void Apply(Entity agent)</c> for a command with no data. <c>TData</c> is a struct of value fields
    /// of 64 bytes at most, or <see cref="AiOrderData"/>. The engine calls <c>Apply</c> on the thread that runs the AI, in
    /// the AI tick of the order, after the C++ commands of that AI tick, and never on a job thread. <c>Apply</c> may
    /// change the scene's world as a system does.
    /// </summary>
    [AttributeUsage(AttributeTargets.Class, Inherited = false)]
    public sealed class AiCommandAttribute : Attribute
    {
        /// <summary>Gives the command the name <paramref name="name"/>.</summary>
        public AiCommandAttribute(string name) => Name = name;

        /// <summary>The name that a task gives to <c>IssueCommand</c>.</summary>
        public string Name { get; }
    }
}
