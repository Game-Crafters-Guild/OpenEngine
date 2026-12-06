using System.Globalization;
using System.Runtime.CompilerServices;
using GameEngine.Scripting;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The task of the argument reload test, registered by each copy of this assembly that the test loads, with the
    /// arguments of one version of its class: version 1 takes "ticks", version 2 adds "pace" with a default, version 3
    /// adds "speed" with no default. Each Tick adds a line with the values that it read to a list that all copies share
    /// through the process (<see cref="CallsKey"/>).
    /// </summary>
    public static class AiReloadArguments
    {
        /// <summary>The key of the shared list of calls in the process's data.</summary>
        public const string CallsKey = "BindingTest.Reload.Arguments.Calls";

        /// <summary>The arguments of version 1.</summary>
        public struct First
        {
            /// <summary>"ticks".</summary>
            public uint Ticks;
        }

        /// <summary>The arguments of version 2.</summary>
        public struct Second
        {
            /// <summary>"ticks".</summary>
            public uint Ticks;
            /// <summary>"pace".</summary>
            public float Pace;
        }

        /// <summary>The arguments of version 3.</summary>
        public struct Third
        {
            /// <summary>"ticks".</summary>
            public uint Ticks;
            /// <summary>"pace".</summary>
            public float Pace;
            /// <summary>"speed".</summary>
            public float Speed;
        }

        /// <summary>Registers BindingTest.Reload.Arguments with the arguments of <paramref name="version"/>.</summary>
        public static void Register(int version)
        {
            var ticks = new AiArgumentAttribute("ticks") { Default = 20u };
            var pace = new AiArgumentAttribute("pace") { Default = 1.5f };
            var speed = new AiArgumentAttribute("speed");
            const string name = "BindingTest.Reload.Arguments";
            switch (version)
            {
                case 1:
                    AiScriptNames.RegisterTask(typeof(AiReloadArguments), name, 0,
                        new[] { AiArgumentType.WholeNumber }, new[] { ticks }, Unsafe.SizeOf<First>(), null,
                        TickFirst, null);
                    break;
                case 2:
                    AiScriptNames.RegisterTask(typeof(AiReloadArguments), name, 0,
                        new[] { AiArgumentType.WholeNumber, AiArgumentType.Number }, new[] { ticks, pace },
                        Unsafe.SizeOf<Second>(), null, TickSecond, null);
                    break;
                default:
                    AiScriptNames.RegisterTask(typeof(AiReloadArguments), name, 0,
                        new[] { AiArgumentType.WholeNumber, AiArgumentType.Number, AiArgumentType.Number },
                        new[] { ticks, pace, speed }, Unsafe.SizeOf<Third>(), null, TickThird, null);
                    break;
            }
        }

        private static List<string> Calls()
        {
            if (AppDomain.CurrentDomain.GetData(CallsKey) is not List<string> calls)
            {
                calls = new List<string>();
                AppDomain.CurrentDomain.SetData(CallsKey, calls);
            }
            return calls;
        }

        private static void TickFirst(AiTaskCalls calls)
        {
            for (int index = 0; index < calls.Count; index++)
            {
                Calls().Add("tick " + calls.Arguments<First>(index).Ticks);
                calls.SetResult(index, AiTaskStatus.Running);
            }
        }

        private static void TickSecond(AiTaskCalls calls)
        {
            for (int index = 0; index < calls.Count; index++)
            {
                ref readonly Second arguments = ref calls.Arguments<Second>(index);
                Calls().Add("tick " + arguments.Ticks + " " + arguments.Pace.ToString(CultureInfo.InvariantCulture));
                calls.SetResult(index, AiTaskStatus.Running);
            }
        }

        private static void TickThird(AiTaskCalls calls)
        {
            for (int index = 0; index < calls.Count; index++)
            {
                ref readonly Third arguments = ref calls.Arguments<Third>(index);
                Calls().Add("tick " + arguments.Ticks + " " + arguments.Pace.ToString(CultureInfo.InvariantCulture) +
                            " " + arguments.Speed.ToString(CultureInfo.InvariantCulture));
                calls.SetResult(index, AiTaskStatus.Running);
            }
        }
    }
}
