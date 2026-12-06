using System.Numerics;
using GameEngine.Scripting;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The C# condition and tasks with arguments of the argument binding tests. They register through the generated code,
    /// as a game's do, and each keeps what its methods read in a list of its class.
    /// </summary>
    public static class AiGeneratedArguments
    {
        /// <summary>A condition with one argument of each type; it holds for every AI entity.</summary>
        [AiCondition("BindingTest.Cs.EachArgument")]
        public static class EachArgument
        {
            /// <summary>One argument of each type.</summary>
            public struct Arguments
            {
                /// <summary>A number with a default.</summary>
                [AiArgument("fraction", Default = 0.25f)]
                public float Fraction;

                /// <summary>A whole number.</summary>
                [AiArgument("ticks")]
                public uint Ticks;

                /// <summary>A vector with a default.</summary>
                [AiArgument("offset", Unit = "m", Default = new[] { 0f, 0f, 1.5f })]
                public Vector3 Offset;

                /// <summary>An asset with a default: the engine checks the asset that a program file gives against the
                /// project, and a default is never checked.</summary>
                [AiArgument("sound", Default = "00112233-4455-6677-8899-aabbccddeeff")]
                public AssetGuid Sound;

                /// <summary>The entity of a parameter of the program.</summary>
                [AiArgument("post")]
                public Entity Post;
            }

            /// <summary>The structs that Test read, in call order.</summary>
            public static readonly List<Arguments> Seen = new();

            /// <summary>Keeps the struct and holds.</summary>
            public static bool Test(Entity agent, in Arguments arguments)
            {
                Seen.Add(arguments);
                return true;
            }
        }

        /// <summary>The arguments of the two tasks.</summary>
        public struct WaitArguments
        {
            /// <summary>The AI ticks that the task waits.</summary>
            [AiArgument("ticks", Caption = "Zeit für die Wache", Unit = "секунды", Default = 3u)]
            public uint Ticks;
        }

        /// <summary>The memory of the two tasks.</summary>
        public struct WaitMemory
        {
            /// <summary>The AI tick at which the task succeeds.</summary>
            public uint EndTick;
        }

        /// <summary>A task whose three methods read the arguments.</summary>
        [AiTask("BindingTest.Cs.ArgumentWait")]
        public static class Wait
        {
            /// <summary>Each method and the "ticks" that it read, in call order.</summary>
            public static readonly List<string> Calls = new();

            /// <summary>Sets the end of the wait.</summary>
            public static void Enter(ref WaitMemory memory, in AiTaskContext context, in WaitArguments arguments)
            {
                Calls.Add("enter " + arguments.Ticks);
                memory.EndTick = context.Tick + arguments.Ticks;
            }

            /// <summary>Succeeds at the end of the wait.</summary>
            public static AiTaskStatus Tick(ref WaitMemory memory, in AiTaskContext context, in WaitArguments arguments)
            {
                Calls.Add("tick " + arguments.Ticks);
                return context.Tick >= memory.EndTick ? AiTaskStatus.Succeeded : AiTaskStatus.Running;
            }

            /// <summary>Keeps the call.</summary>
            public static void Exit(ref WaitMemory memory, in AiTaskContext context, AiTaskExitReason reason,
                in WaitArguments arguments) => Calls.Add("exit " + arguments.Ticks);
        }

        /// <summary>A task whose Tick does not take the arguments.</summary>
        [AiTask("BindingTest.Cs.ArgumentEnter")]
        public static class EnterOnly
        {
            /// <summary>The calls of Tick.</summary>
            public static int Ticks;

            /// <summary>Sets the end of the wait.</summary>
            public static void Enter(ref WaitMemory memory, in AiTaskContext context, in WaitArguments arguments) =>
                memory.EndTick = context.Tick + arguments.Ticks;

            /// <summary>Succeeds at the end of the wait.</summary>
            public static AiTaskStatus Tick(ref WaitMemory memory, in AiTaskContext context)
            {
                Ticks++;
                return context.Tick >= memory.EndTick ? AiTaskStatus.Succeeded : AiTaskStatus.Running;
            }
        }
    }
}
