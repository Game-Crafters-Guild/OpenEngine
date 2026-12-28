using System;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Makes an <see cref="IEntitySystem"/> visit what is switched off too: each entity that is off or is under one that
    /// is off, and each component that is off, also a component that the system asks for as optional. Without it, a
    /// system skips all of them. <c>WorldHandle.IsEnabledInHierarchy</c> tells whether the visited entity is on.
    /// </summary>
    [AttributeUsage(AttributeTargets.Struct, AllowMultiple = false, Inherited = false)]
    public sealed class IncludeDisabledAttribute : Attribute
    {
    }
}
