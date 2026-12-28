namespace GameEngine.Scripting
{
    /// <summary>
    /// Base class for global systems (spawners, managers, state machines), with a hook for each frame and a hook for
    /// each fixed step. Not source-generated. Commands spawns prefabs and queues structural changes; World reads
    /// components and creates entities at once.
    /// </summary>
    public abstract class GameSystem
    {
        /// <summary>The primary ECS world.</summary>
        protected internal GameEngine.ECS.WorldHandle World { get; internal set; }

        /// <summary>
        /// Commands on this system's world. Spawn and CreateEntity act at once. The other commands apply after the C#
        /// systems of the frame, or at the end of the step when <see cref="OnFixedUpdate"/> gives them.
        /// </summary>
        /// <exception cref="InvalidOperationException">The system has no world.</exception>
        protected EntityCommands Commands
        {
            get
            {
                if (World.Handle == 0)
                    throw new InvalidOperationException("This GameSystem has no world. The runner creates each GameSystem " +
                        "and gives it its world before OnCreate; do not create a GameSystem with new.");
                return new EntityCommands(World.Handle);
            }
        }

        /// <summary>Enable/disable this system at runtime.</summary>
        public bool Enabled { get; set; } = true;

        /// <summary>Execution order. Lower runs first. Default 0.</summary>
        public virtual int Order => 0;

        /// <summary>
        /// Optional rate of <see cref="OnUpdate"/>. Default <see cref="SystemRate.EveryRun"/>.
        /// Read in each frame, so it can change. The time that waits for a run stays when the rate changes, and starts
        /// at 0 when the clock of the rate changes.
        /// </summary>
        public virtual SystemRate UpdateRate => SystemRate.EveryRun;

        /// <summary>
        /// Optional rate of <see cref="OnFixedUpdate"/>. Default <see cref="SystemRate.EveryRun"/>.
        /// Read in each step. Return a constant, or a value of the simulated state, so that a second run of the same
        /// tick gives the same result.
        /// </summary>
        public virtual SystemRate FixedUpdateRate => SystemRate.EveryRun;

        /// <summary>Called once when the system is created (play mode enter).</summary>
        public virtual void OnCreate() { }

        /// <summary>Called when the system is enabled.</summary>
        public virtual void OnEnable() { }

        /// <summary>
        /// Called once every frame while enabled, after the fixed steps and the engine's systems of the frame. deltaTime
        /// is the gameplay frame time: the frame delta, at most 0.25 s, times the time scale and drift dilation, 0 while
        /// the game is paused, in the editor's Play as in a built game. With an <see cref="UpdateRate"/>, the calls and
        /// deltaTime follow <see cref="SystemRate"/>.
        /// </summary>
        public virtual void OnUpdate(float deltaTime) { }

        /// <summary>
        /// Called for each fixed step while enabled, before the character controller and the physics step. A frame has
        /// 0, 1 or more steps, so read a key press in <see cref="OnUpdate"/>, keep it in a field, and use it and clear
        /// it here. With a <see cref="FixedUpdateRate"/>, the calls and fixedDeltaTime follow <see cref="SystemRate"/>.
        /// The changes that it asks for through <see cref="Commands"/>, World.DestroyEntity and ComponentType&lt;T&gt;.Set
        /// apply at the end of the step, after the physics step. For the same step, give the place to Commands.Spawn or
        /// call SetCharacterPosition.
        /// </summary>
        public virtual void OnFixedUpdate(float fixedDeltaTime) { }

        /// <summary>Called when the system is disabled.</summary>
        public virtual void OnDisable() { }

        /// <summary>Called once when the system is destroyed (play mode exit).</summary>
        public virtual void OnDestroy() { }
    }
}
