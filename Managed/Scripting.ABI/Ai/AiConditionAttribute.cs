using System;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Gives the AI a condition that a program file names in a <c>"condition"</c> field (a transition or an
    /// <c>"enterIf"</c>). The class declares <c>public static bool Test(Entity agent)</c>: true when the condition
    /// holds for one AI entity. A condition with arguments declares <c>Test(Entity agent, in TArguments arguments)</c>,
    /// where the fields of <c>TArguments</c> have <see cref="AiArgumentAttribute"/>. The engine calls it like an input.
    /// </summary>
    [AttributeUsage(AttributeTargets.Class, Inherited = false)]
    public sealed class AiConditionAttribute : Attribute
    {
        /// <summary>Gives the condition the name <paramref name="name"/>.</summary>
        public AiConditionAttribute(string name) => Name = name;

        /// <summary>The name that a program file gives in a <c>"condition"</c> field.</summary>
        public string Name { get; }
    }
}
