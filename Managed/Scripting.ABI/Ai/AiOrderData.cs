using System.Runtime.InteropServices;

namespace GameEngine.Scripting
{
    /// <summary>
    /// The data of an order of a C++ command: an entity and a number that the command gives their meaning. A C# task
    /// gives a C++ command with it, and a C# command whose <c>Apply</c> takes it can also be given by a C++ task.
    /// </summary>
    // The size is the size of GE_AI_OrderData, whose Target is 8-byte aligned in C.
    [StructLayout(LayoutKind.Sequential, Size = 16)]
    public struct AiOrderData
    {
        /// <summary>The entity of the order, for example the food to eat.</summary>
        public Entity Target;

        /// <summary>The number of the order, for example how much to eat.</summary>
        public int Argument;
    }
}
