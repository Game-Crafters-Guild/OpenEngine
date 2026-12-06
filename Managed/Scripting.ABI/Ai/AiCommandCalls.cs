using System.ComponentModel;
using System.Runtime.CompilerServices;
using GameEngine.ECS;

namespace GameEngine.Scripting
{
    /// <summary>
    /// The orders of one AI command in one AI tick, in entity order. The code that the engine generates for an
    /// <see cref="AiCommandAttribute"/> class loops over them; game code does not use it.
    /// </summary>
    [EditorBrowsable(EditorBrowsableState.Never)]
    public readonly unsafe ref struct AiCommandCalls
    {
        private readonly AiCommandCallNative* m_Call;

        internal AiCommandCalls(AiCommandCallNative* call) => m_Call = call;

        /// <summary>The number of orders.</summary>
        public int Count => (int)m_Call->Count;

        /// <summary>The AI entity of order <paramref name="index"/>.</summary>
        public Entity Agent(int index) => m_Call->Agents[index];

        /// <summary>True while the AI entity of order <paramref name="index"/> is alive in the world of the call: an
        /// order of an entity that is gone gets no <c>Apply</c>.</summary>
        public bool IsAgentAlive(int index) => new WorldHandle(m_Call->World).IsEntityValid(m_Call->Agents[index]);

        /// <summary>The data of order <paramref name="index"/>; <typeparamref name="TData"/> is the struct of the
        /// registration.</summary>
        public ref readonly TData Data<TData>(int index) where TData : unmanaged =>
            ref Unsafe.AsRef<TData>(m_Call->Data + (long)index * m_Call->DataSize);
    }
}
