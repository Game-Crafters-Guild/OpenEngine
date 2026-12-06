using System.Runtime.CompilerServices;
using GameEngine.Scripting;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// A C# input that registers through the generated code, as a game's does: it throws for an entity of odd index and
    /// reads the index times a quarter plus 1 for the others. It reads only the entity, so each loaded copy of this
    /// assembly gives the same column.
    /// </summary>
    [AiInput("BindingTest.Cs.Generated")]
    public static class AiGeneratedInput
    {
        /// <summary>The value of one entity; throws for an entity of odd index.</summary>
        public static float Read(Entity agent)
        {
            uint index = (uint)Unsafe.As<Entity, ulong>(ref Unsafe.AsRef(in agent));
            if (index % 2 == 1)
                throw new InvalidOperationException("the entity of odd index " + index);
            return index * 0.25f + 1f;
        }
    }
}
