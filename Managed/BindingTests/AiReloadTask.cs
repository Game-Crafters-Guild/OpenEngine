using GameEngine.Scripting;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The task of the hot reload test, registered by each copy of this assembly that the test loads. Each call adds a
    /// line to a list that all copies share through the process (<see cref="CallsKey"/>): "enter", or "tick" and the
    /// count of ticks that the memory keeps.
    /// </summary>
    public static class AiReloadTask
    {
        /// <summary>The key of the shared list of calls in the process's data.</summary>
        public const string CallsKey = "BindingTest.Reload.Task.Calls";

        /// <summary>The memory of one instance.</summary>
        public struct Memory
        {
            /// <summary>The ticks of the instance.</summary>
            public uint Ticks;
        }

        /// <summary>Registers BindingTest.Reload.Task when <paramref name="include"/>.</summary>
        public static void Register(bool include)
        {
            if (include)
                AiScriptNames.RegisterTask(typeof(AiReloadTask), "BindingTest.Reload.Task", sizeof(uint),
                    Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0, EnterBatch,
                    TickBatch, null);
        }

        /// <summary>Registers the event BindingTest.Reload.Event; the code of the copy owns it.</summary>
        public static void RegisterEvent() =>
            AiScriptNames.RegisterEvent(typeof(AiReloadTask), "BindingTest.Reload.Event");

        private static List<string> Calls()
        {
            if (AppDomain.CurrentDomain.GetData(CallsKey) is not List<string> calls)
            {
                calls = new List<string>();
                AppDomain.CurrentDomain.SetData(CallsKey, calls);
            }
            return calls;
        }

        private static void EnterBatch(AiTaskCalls calls)
        {
            for (int index = 0; index < calls.Count; index++)
                Calls().Add("enter");
        }

        private static void TickBatch(AiTaskCalls calls)
        {
            for (int index = 0; index < calls.Count; index++)
            {
                ref Memory memory = ref calls.Memory<Memory>(index);
                memory.Ticks++;
                Calls().Add("tick " + memory.Ticks);
                calls.SetResult(index, AiTaskStatus.Running);
            }
        }
    }
}
