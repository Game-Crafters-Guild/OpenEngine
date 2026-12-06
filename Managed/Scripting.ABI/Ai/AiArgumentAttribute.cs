using System;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Makes a field of the arguments struct of a condition or a task class an argument that a program file sets in
    /// <c>"arguments"</c>. The field is a float, a uint, a Vector3, an AssetGuid or an Entity.
    /// </summary>
    [AttributeUsage(AttributeTargets.Field, Inherited = false)]
    public sealed class AiArgumentAttribute : Attribute
    {
        /// <summary>Gives the argument the name <paramref name="name"/>.</summary>
        public AiArgumentAttribute(string name) => Name = name;

        /// <summary>The key that a program file writes in the item's <c>"arguments"</c>.</summary>
        public string Name { get; }

        /// <summary>The words the editor shows for the argument, for example "Wait time". Empty: the editor shows the
        /// name.</summary>
        public string Caption { get; set; } = "";

        /// <summary>The unit of the value, for example "ticks" or "m". Empty: the value has no unit.</summary>
        public string Unit { get; set; } = "";

        /// <summary>
        /// The value when a program file gives none: a number for a <c>float</c>, a whole number of 0 or more for a
        /// <c>uint</c>, <c>new[] { x, y, z }</c> for a vector, the text of a GUID for an asset. Null: each program file
        /// that uses the class gives the argument. An <see cref="Entity"/> argument has no default.
        /// </summary>
        public object? Default { get; set; }
    }
}
