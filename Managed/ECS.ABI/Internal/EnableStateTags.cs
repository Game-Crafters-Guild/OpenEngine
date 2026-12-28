namespace GameEngine.ECS.Internal
{
    /// <summary>
    /// The type ids of the two tags that the engine gives to an entity that is off. The engine registers both when it
    /// starts, so each id is looked up at its first use and then kept.
    /// </summary>
    internal static class EnableStateTags
    {
        private static ulong s_disabled;
        private static ulong s_disabledInHierarchy;

        /// <summary>The tag of an entity that is switched off itself.</summary>
        internal static ulong Disabled => Resolve(ref s_disabled, "GameEngine::ECS::Disabled");

        /// <summary>The tag of an entity that is off, or that is under one that is off.</summary>
        internal static ulong DisabledInHierarchy =>
            Resolve(ref s_disabledInHierarchy, "GameEngine::ECS::DisabledInHierarchy");

        private static ulong Resolve(ref ulong id, string name)
        {
            if (id == 0)
                id = Ecs.GetComponentTypeIdByName(name);
            return id;
        }
    }
}
