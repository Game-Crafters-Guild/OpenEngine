using System;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Gives the AI an input that a program file names in a consideration's <c>"input"</c>. The class declares
    /// <c>public static float Read(Entity agent)</c>: the input's value for one AI entity. The engine calls it on the
    /// thread that runs the AI, for all due entities of a program in one call, and never on a job thread.
    /// </summary>
    [AttributeUsage(AttributeTargets.Class, Inherited = false)]
    public sealed class AiInputAttribute : Attribute
    {
        /// <summary>Gives the input the name <paramref name="name"/>.</summary>
        public AiInputAttribute(string name) => Name = name;

        /// <summary>The name that a program file gives in a consideration's <c>"input"</c>.</summary>
        public string Name { get; }

        /// <summary>The words the editor shows for the input, for example "Threat level". Empty: the editor shows the
        /// name.</summary>
        public string Caption { get; set; } = "";

        /// <summary>The unit of the input's value, for example "m". Empty: the value has no unit.</summary>
        public string Unit { get; set; } = "";
    }
}
