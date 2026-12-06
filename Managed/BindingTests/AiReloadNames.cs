using GameEngine.Scripting;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>The names of the hot reload test, registered by each copy of this assembly that the test loads.</summary>
    public static class AiReloadNames
    {
        /// <summary>1 for every entity.</summary>
        public static float Read(Entity agent) => 1f;

        /// <summary>Registers BindingTest.Reload.Kept, and BindingTest.Reload.Dropped when
        /// <paramref name="includeDropped"/>.</summary>
        public static void Register(bool includeDropped)
        {
            AiScriptNames.RegisterInput(typeof(AiReloadNames), "BindingTest.Reload.Kept", "", "", ReadBatch);
            if (includeDropped)
                AiScriptNames.RegisterInput(typeof(AiReloadNames), "BindingTest.Reload.Dropped", "", "", ReadBatch);
        }

        // The batch of both names: Read for each entity.
        private static void ReadBatch(ReadOnlySpan<Entity> agents, Span<float> values)
        {
            for (int index = 0; index < agents.Length; index++)
                values[index] = Read(agents[index]);
        }
    }
}
