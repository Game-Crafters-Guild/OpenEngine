using System;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Gives the AI an event type that a program file names in an <c>"event"</c> field. A script posts the event by
    /// this name (<c>entity.Ai.PostEvent</c>). The class needs no members.
    /// </summary>
    [AttributeUsage(AttributeTargets.Class, Inherited = false)]
    public sealed class AiEventAttribute : Attribute
    {
        /// <summary>Gives the event type the name <paramref name="name"/>.</summary>
        public AiEventAttribute(string name) => Name = name;

        /// <summary>The name that a program file gives in an <c>"event"</c> field.</summary>
        public string Name { get; }
    }
}
