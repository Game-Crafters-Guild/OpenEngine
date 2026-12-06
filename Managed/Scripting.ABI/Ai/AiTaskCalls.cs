using System;
using System.ComponentModel;
using System.Runtime.CompilerServices;

namespace GameEngine.Scripting
{
    /// <summary>
    /// The calls of one method of an AI task for the AI entities of one AI tick. The code that the engine generates for
    /// an <see cref="AiTaskAttribute"/> class loops over them; game code does not use it.
    /// </summary>
    [EditorBrowsable(EditorBrowsableState.Never)]
    public readonly unsafe ref struct AiTaskCalls
    {
        private readonly AiTaskCallNative* m_Call;

        internal AiTaskCalls(AiTaskCallNative* call) => m_Call = call;

        /// <summary>The number of calls.</summary>
        public int Count => (int)m_Call->Count;

        /// <summary>The memory struct of call <paramref name="index"/>; <typeparamref name="TMemory"/> is the struct
        /// of the registration.</summary>
        public ref TMemory Memory<TMemory>(int index) where TMemory : unmanaged =>
            ref Unsafe.AsRef<TMemory>(m_Call->Memory + (long)index * m_Call->MemoryCells);

        /// <summary>The arguments struct of call <paramref name="index"/>: the values of its use in the program file;
        /// <typeparamref name="TArguments"/> is the struct of the registration, else the read throws.</summary>
        public ref readonly TArguments Arguments<TArguments>(int index) where TArguments : unmanaged
        {
            if (Unsafe.SizeOf<TArguments>() != m_Call->ArgumentBytes)
                throw new InvalidOperationException(
                    $"AiTaskCalls.Arguments: the struct '{typeof(TArguments).Name}' is {Unsafe.SizeOf<TArguments>()} " +
                    $"bytes, and the arguments of the call are {m_Call->ArgumentBytes} bytes. Read the arguments " +
                    "struct that the task registered.");
            return ref Unsafe.AsRef<TArguments>(m_Call->Arguments + (long)index * m_Call->ArgumentBytes);
        }

        /// <summary>The context of call <paramref name="index"/>.</summary>
        public AiTaskContext Context(int index) => new(m_Call, index);

        /// <summary>The reason of call <paramref name="index"/> of an <c>Exit</c>.</summary>
        public AiTaskExitReason Reason(int index) => (AiTaskExitReason)m_Call->Reasons[index];

        /// <summary>Sets the result of call <paramref name="index"/>: the status of a <c>Tick</c>, or
        /// <see cref="AiTaskStatus.Failed"/> for an <c>Enter</c> that threw.</summary>
        public void SetResult(int index, AiTaskStatus status) => m_Call->Results[index] = (byte)status;
    }
}
