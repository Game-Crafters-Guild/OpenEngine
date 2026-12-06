using GameEngine.Scripting;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The command of the hot reload test. Each order adds the label of the copy that applied it to the list that all
    /// copies share (<see cref="AppliedKey"/>).
    /// </summary>
    public static class AiReloadCommand
    {
        /// <summary>The key of the shared list of applies in the process's data.</summary>
        public const string AppliedKey = "BindingTest.Reload.Command.Applied";

        private static string s_Label = "";

        /// <summary>Registers BindingTest.Reload.Command, whose Apply adds <paramref name="label"/>, when
        /// <paramref name="include"/>.</summary>
        public static void Register(bool include, string label)
        {
            s_Label = label;
            if (include)
                AiScriptNames.RegisterCommand(typeof(AiReloadCommand), "BindingTest.Reload.Command", null, 0,
                    ApplyBatch);
        }

        private static void ApplyBatch(AiCommandCalls calls)
        {
            if (AppDomain.CurrentDomain.GetData(AppliedKey) is not List<string> applied)
                return;
            for (int index = 0; index < calls.Count; index++)
                applied.Add(s_Label);
        }
    }
}
