using System.Runtime.InteropServices;

namespace GameEngine
{
    /// <summary>
    /// An entity of the scene. It names one entity of a world: when the world destroys that entity and gives its slot
    /// to a new one, the old <see cref="Entity"/> names no entity. A script compares an entity, uses it as a key,
    /// prints it and gives it back to the engine; it cannot build one from numbers. Each script API module adds its
    /// view of an entity as an extension property in namespace <c>GameEngine.Scripting</c> (<c>ball.Physics</c>).
    /// </summary>
    /// <remarks>
    /// <see cref="None"/> is the entity that names no entity. It equals <c>default(Entity)</c>. The type has the
    /// bytes of the engine's entity handle: the slot index, then the slot's version, two 32-bit words.
    /// </remarks>
    [StructLayout(LayoutKind.Sequential)]
    public readonly struct Entity : IEquatable<Entity>
    {
        // A new public member joins kEntityMembers in Tools/ComponentScanner/BindingRules.cpp.

        private readonly uint m_Index;
        private readonly uint m_Version;

        private Entity(uint index, uint version)
        {
            m_Index = index;
            m_Version = version;
        }

        /// <summary>The entity that names no entity. It equals <c>default(Entity)</c>.</summary>
        public static Entity None => default;

        /// <summary>
        /// False for <see cref="None"/>, which no world issues. True for every entity a world issued, also for an entity
        /// that the world destroyed: the world tells whether the entity is alive.
        /// </summary>
        public bool IsValid => m_Version != 0;

        // The engine's ECS::EntityHandle::Bits(): the index in the low 32 bits, the version in the high 32 bits. The
        // value crosses the engine's C interface as GE_ECS_Entity.
        internal ulong Bits => ((ulong)m_Version << 32) | m_Index;

        // The entity whose Bits is `bits`: a value that the engine's C interface returns.
        internal static Entity FromBits(ulong bits) => new Entity((uint)bits, (uint)(bits >> 32));

        /// <inheritdoc/>
        public bool Equals(Entity other) => Bits == other.Bits;

        /// <inheritdoc/>
        public override bool Equals(object? obj) => obj is Entity other && Equals(other);

        /// <inheritdoc/>
        public override int GetHashCode() => HashCode.Combine(m_Index, m_Version);

        /// <summary>The text <c>index:version</c>, for example <c>5123:1</c>: the text of the engine's logs and tools.
        /// <see cref="None"/> is <c>0:0</c>.</summary>
        public override string ToString() => $"{m_Index}:{m_Version}";

        /// <summary>True when both name the same entity.</summary>
        public static bool operator ==(Entity left, Entity right) => left.Equals(right);

        /// <summary>True when the two name different entities.</summary>
        public static bool operator !=(Entity left, Entity right) => !left.Equals(right);
    }
}
