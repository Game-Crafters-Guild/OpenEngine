using System.ComponentModel;

namespace GameEngine.Scripting
{
    /// <summary>
    /// The type of an AI argument, as the engine's GE_AI_ArgumentType names it. The code that the engine generates for
    /// the arguments struct of a class registers the type of each field; game code does not use it.
    /// </summary>
    [EditorBrowsable(EditorBrowsableState.Never)]
    public enum AiArgumentType : uint
    {
        /// <summary>A <c>float</c>.</summary>
        Number = 0,

        /// <summary>A <c>uint</c>.</summary>
        WholeNumber = 1,

        /// <summary>A <c>System.Numerics.Vector3</c>.</summary>
        Vector3 = 2,

        /// <summary>An <see cref="AssetGuid"/>.</summary>
        Asset = 3,

        /// <summary>An <see cref="Entity"/>.</summary>
        Entity = 4,
    }
}
