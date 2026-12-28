using System;
using System.Collections.Generic;
using System.Reflection;
using System.Runtime.Loader;

namespace GameEngine.Scripting.Runtime
{
    /// <summary>The assemblies of the process that can hold scripts.</summary>
    internal static class ScriptAssemblies
    {
        /// <summary>
        /// Each loaded assembly that is not a system or engine assembly, in no useful order: the runtime puts a new
        /// assembly in the place of a collected one. An assembly whose context is unloaded is left out;
        /// AppDomain.GetAssemblies() gives it until the GC takes it.
        /// </summary>
        public static List<Assembly> GetLoaded()
        {
            var loadedContexts = new HashSet<AssemblyLoadContext>(AssemblyLoadContext.All);
            var assemblies = new List<Assembly>();
            foreach (var assembly in AppDomain.CurrentDomain.GetAssemblies())
            {
                if (!CanHoldScripts(assembly.GetName().Name ?? "")) continue;
                var context = AssemblyLoadContext.GetLoadContext(assembly);
                if (context == null || loadedContexts.Contains(context))
                    assemblies.Add(assembly);
            }
            return assemblies;
        }

        private static bool CanHoldScripts(string name)
            => !name.StartsWith("System.", StringComparison.Ordinal)
               && !name.StartsWith("Microsoft.", StringComparison.Ordinal)
               && !name.StartsWith("netstandard", StringComparison.Ordinal)
               && !name.StartsWith("mscorlib", StringComparison.Ordinal)
               && !name.StartsWith("GameEngine.CoreBridge", StringComparison.Ordinal)
               && !name.StartsWith("GameEngine.Editor.Managed", StringComparison.Ordinal)
               && !name.StartsWith("GameEngine.HotReload", StringComparison.Ordinal)
               && !name.StartsWith("GameEngine.Scripting.Runtime", StringComparison.Ordinal)
               && !name.EndsWith(".ABI", StringComparison.Ordinal);
    }
}
