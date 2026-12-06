using System;
using System.Collections.Generic;
using System.Linq;
using System.Reflection;
using GameEngine.ECS;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedInteropTests
{
    /// <summary>
    /// The script API of GameEngine.Scripting.ABI (the animator, the timeline, the entity commands, the UI) names an
    /// entity with <see cref="Entity"/>, never with a raw integer. The test reads the metadata of
    /// GameEngine.Scripting.ABI only, so no native library loads.
    /// </summary>
    public class ScriptApiEntityTypeTests
    {
        private const BindingFlags kDeclaredPublic = BindingFlags.Public | BindingFlags.Instance | BindingFlags.Static |
                                                     BindingFlags.DeclaredOnly;

        // Parameter names that hold an entity in this API.
        private static readonly HashSet<string> s_EntityParameterNames =
            new() { "entity", "entityId", "parent", "root", "document" };

        // The methods whose result is an entity.
        private static readonly HashSet<string> s_EntityResultMethods = new() { "CreateEntity", "Spawn" };

        // The entity positions of the API: 25 parameters, the results of CreateEntity and Spawn, the listener.
        private const int kEntityParameterCount = 25;
        private const int kEntityResultCount = 2;
        private const int kEntityDelegateCount = 1;

        /// <summary>
        /// A parameter named for an entity, the result of CreateEntity or Spawn, and a type in the signature of a delegate
        /// parameter are never a uint or a ulong. The API has no delegate that carries an integer other than an entity.
        /// </summary>
        [Test]
        public void NoPublicMethodCarriesAnEntityAsARawInteger()
        {
            List<string> rawUses = ScriptApiMethods().SelectMany(entry => RawEntityUses(entry.type, entry.method)).ToList();

            Assert.That(rawUses, Is.Empty,
                        "these script API members take or return an entity as a raw integer; use GameEngine.Entity: " +
                        string.Join("; ", rawUses));
        }

        /// <summary>
        /// The scan finds every entity position of the API as <see cref="Entity"/>, so a rename cannot empty it.
        /// </summary>
        [Test]
        public void TheScanFindsEveryEntityPositionOfTheApi()
        {
            List<(System.Type type, MethodInfo method)> methods = ScriptApiMethods().ToList();
            List<ParameterInfo> parameters = methods.SelectMany(entry => entry.method.GetParameters()).ToList();

            int entityParameters = parameters.Count(parameter => parameter.Name != null &&
                                                                 s_EntityParameterNames.Contains(parameter.Name) &&
                                                                 parameter.ParameterType == typeof(Entity));
            int entityResults = methods.Count(entry => s_EntityResultMethods.Contains(entry.method.Name) &&
                                                       entry.method.ReturnType == typeof(Entity));
            int entityDelegates = parameters.Count(parameter => DelegateSignatureTypes(parameter.ParameterType)
                                                       .Contains(typeof(Entity)));

            Assert.That(entityParameters, Is.EqualTo(kEntityParameterCount), "parameters of type Entity");
            Assert.That(entityResults, Is.EqualTo(kEntityResultCount), "results of type Entity");
            Assert.That(entityDelegates, Is.EqualTo(kEntityDelegateCount), "delegate parameters that carry an Entity");
        }

        /// <summary>
        /// A script binds the animator API to an <see cref="Entity"/> at compile time; no native code runs.
        /// </summary>
        [Test]
        public void TheAnimatorApiBindsToAnEntity()
        {
            Action<WorldHandle, Entity> pause = AnimatorApi.Pause;

            Assert.That(pause.Method.GetParameters()[1].ParameterType, Is.EqualTo(typeof(Entity)));
        }

        private static IEnumerable<(System.Type type, MethodInfo method)> ScriptApiMethods() =>
            typeof(AnimatorApi).Assembly.GetExportedTypes()
                .SelectMany(type => type.GetMethods(kDeclaredPublic).Select(method => (type, method)));

        private static IEnumerable<string> RawEntityUses(System.Type type, MethodInfo method)
        {
            foreach (ParameterInfo parameter in method.GetParameters())
            {
                if (parameter.Name != null && s_EntityParameterNames.Contains(parameter.Name) &&
                    IsRawInteger(parameter.ParameterType))
                    yield return $"{type.FullName}.{method.Name}({parameter.ParameterType.Name} {parameter.Name})";
                if (DelegateSignatureTypes(parameter.ParameterType).Any(IsRawInteger))
                    yield return $"{type.FullName}.{method.Name}({parameter.ParameterType} {parameter.Name})";
            }
            if (s_EntityResultMethods.Contains(method.Name) && IsRawInteger(method.ReturnType))
                yield return $"{type.FullName}.{method.Name} returns {method.ReturnType.Name}";
        }

        // The parameter and result types of a delegate's Invoke, generic (Action, Func) or named alike.
        private static IEnumerable<System.Type> DelegateSignatureTypes(System.Type type)
        {
            MethodInfo? invoke = typeof(Delegate).IsAssignableFrom(type) ? type.GetMethod("Invoke") : null;
            if (invoke == null)
                return Enumerable.Empty<System.Type>();
            return invoke.GetParameters().Select(parameter => parameter.ParameterType).Append(invoke.ReturnType);
        }

        private static bool IsRawInteger(System.Type type) => type == typeof(uint) || type == typeof(ulong);
    }
}
