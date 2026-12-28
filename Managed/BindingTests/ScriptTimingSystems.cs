using System.Runtime.InteropServices;
using GameEngine.Scripting;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>The component that a script of <see cref="ScriptTimingTests"/> sets.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct ScriptTimingValue : IComponent
    {
        /// <summary>The value that the test sets and reads.</summary>
        public int Value;
    }

    /// <summary>The component that <see cref="ScriptTimingCounterSystem"/> writes in place.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct ScriptTimingCounter : IComponent
    {
        /// <summary>The steps that the system ran on the entity.</summary>
        public int Steps;
    }

    /// <summary>Runs a test's code in the places of a game's script. It registers through the generated code.</summary>
    public sealed partial class ScriptTimingSystem : GameSystem
    {
        /// <summary>What the test runs in each OnFixedUpdate.</summary>
        public static Action? FixedUpdate;

        /// <summary>What the test runs in each OnUpdate.</summary>
        public static Action? Update;

        /// <summary>The rate of OnFixedUpdate.</summary>
        public static SystemRate FixedRate;

        /// <inheritdoc/>
        public override SystemRate FixedUpdateRate => FixedRate;

        /// <inheritdoc/>
        public override void OnFixedUpdate(float fixedDeltaTime) => FixedUpdate?.Invoke();

        /// <inheritdoc/>
        public override void OnUpdate(float deltaTime) => Update?.Invoke();
    }

    /// <summary>Runs a test's code in a frame after <see cref="ScriptTimingSystem"/>.</summary>
    public sealed partial class ScriptTimingLaterSystem : GameSystem
    {
        /// <summary>What the test runs in each OnUpdate.</summary>
        public static Action? Update;

        /// <inheritdoc/>
        public override int Order => 10;

        /// <inheritdoc/>
        public override void OnUpdate(float deltaTime) => Update?.Invoke();
    }

    /// <summary>Counts its steps through a ref parameter.</summary>
    [SimulationSystem]
    public partial struct ScriptTimingCounterSystem : IEntitySystem
    {
        /// <summary>Adds one step.</summary>
        public void Execute(ref ScriptTimingCounter counter, float fixedDeltaTime) => counter.Steps++;
    }
}
