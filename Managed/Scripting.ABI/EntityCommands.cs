using System.ComponentModel;
using System.Runtime.CompilerServices;
using GameEngine.ECS;
using GameEngine.ECS.Internal;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Buffers structural ECS operations for deferred execution.
    /// Pass as a parameter to IEntitySystem.Execute.
    /// A queued command applies after all C# systems of the frame. From GameSystem.OnFixedUpdate or a
    /// [SimulationSystem], it applies at the end of the step, after the character controller and the physics step.
    /// Zero managed heap allocations — all data passed via stack pinning.
    /// </summary>
    public unsafe struct EntityCommands
    {
        internal ulong WorldHandle;

        /// <summary>
        /// Commands on the world <paramref name="worldHandle"/>. The generated code of a C# system passes them to
        /// Execute, and <see cref="GameSystem"/> gives them as its Commands property; a system does not make its own.
        /// </summary>
        [EditorBrowsable(EditorBrowsableState.Never)]
        public EntityCommands(ulong worldHandle)
        {
            WorldHandle = worldHandle;
        }

        /// <summary>Creates a new empty entity (no components). Returns a valid entity immediately.</summary>
        public Entity CreateEntity()
        {
            return ChunkQueryNative.CreateEntityRaw(WorldHandle);
        }

        /// <summary>
        /// Spawns an instance of <paramref name="prefab"/> at once and returns its root: the entities of the prefab in
        /// the order of the prefab file, the root at <paramref name="at"/>, relative to <paramref name="parent"/>, or to
        /// the world when <paramref name="parent"/> is <see cref="Entity.None"/>. The root's children are its children
        /// in the prefab. Returns <see cref="Entity.None"/> when the prefab is not loaded; the log then shows the fix
        /// once for that prefab. Call it from the main thread, where a C# system runs; a call from a job or a thread of
        /// your own is refused.
        /// </summary>
        /// <exception cref="ArgumentException"><paramref name="prefab"/> is <see cref="PrefabRef.None"/>.</exception>
        /// <exception cref="InvalidOperationException">The call is refused, for example because <paramref name="at"/>
        /// holds a NaN, or a position past the float range that becomes an infinity. The message states the fix.</exception>
        public Entity Spawn(PrefabRef prefab, in Transform at, Entity parent = default)
        {
            if (prefab.IsNone)
                throw new ArgumentException("The PrefabRef names no prefab. Assign a prefab to the field in the Inspector.",
                    nameof(prefab));
            AssetGuid guid = prefab.Guid;
            Transform pose = at;
            return ChunkQueryNative.SpawnPrefab(WorldHandle, (byte*)&guid, &pose, parent);
        }

        /// <summary>
        /// Queues the destruction of <paramref name="root"/> and every entity under it in the hierarchy.
        /// Any live entity can be the root. The entities go after the C# systems of the frame or the step, as with
        /// <see cref="DestroyEntity"/>. A root that is not alive destroys nothing. Call it from the main
        /// thread, where a C# system runs; a call from a job or a thread of your own is refused.
        /// </summary>
        public void Despawn(Entity root)
        {
            ChunkQueryNative.DespawnPrefab(WorldHandle, root);
        }

        /// <summary>Queues entity destruction. Applies after the C# systems of the frame or the step.</summary>
        public void DestroyEntity(Entity entity)
        {
            ChunkQueryNative.DeferCommand(WorldHandle, kDeferDestroyEntity, entity, 0, null, 0);
        }

        /// <summary>
        /// Queues adding a component. Applies after the C# systems of the frame or the step. For an engine component,
        /// the engine keeps its own value of every field the mirror does not let a script write, and a component the
        /// engine owns throws <see cref="InvalidOperationException"/> here, as <c>ComponentType&lt;T&gt;.Set</c> does.
        /// </summary>
        public void AddComponent<T>(Entity entity, in T component) where T : unmanaged, IComponent
        {
            QueueWrite(kDeferAddComponent, entity, in component);
        }

        /// <summary>Queues removing a component. Applies after the C# systems of the frame or the step.</summary>
        public void RemoveComponent<T>(Entity entity) where T : unmanaged, IComponent
        {
            ChunkQueryNative.DeferCommand(WorldHandle, kDeferRemoveComponent, entity,
                ComponentType<T>.CachedId, null, 0);
        }

        /// <summary>
        /// Queues switching the entity on or off. Applies after the C# systems of the frame or the step. A disabled
        /// entity — and every entity under it in the hierarchy — is skipped by every system; an
        /// entity switched back on is visited again at once, unless an entity above it in the
        /// hierarchy is still off.
        /// </summary>
        public void SetEnabled(Entity entity, bool enabled)
        {
            ChunkQueryNative.SetEntityEnabled(WorldHandle, entity, enabled);
        }

        /// <summary>
        /// Queues switching component T on or off on the entity without removing its data.
        /// Applies after the C# systems of the frame or the step. Systems skip a disabled T as if it were absent.
        /// Throws <see cref="InvalidOperationException"/> for a component with no on/off state
        /// (a built-in such as Transform); switch the entity off instead.
        /// </summary>
        public void SetEnabled<T>(Entity entity, bool enabled) where T : unmanaged, IComponent
        {
            ulong disabledTypeId = ComponentType<T>.DisabledTypeId;
            if (disabledTypeId == 0)
                throw new InvalidOperationException(
                    $"Component '{typeof(T).Name}' is not toggleable: it has no on/off state and is always on. " +
                    "Switch the entity off with SetEnabled(entity, false) instead.");
            QueueTag(entity, disabledTypeId, !enabled);
        }

        private void QueueTag(Entity entity, ulong tagTypeId, bool present)
        {
            if (present)
            {
                byte tag = 0;
                ChunkQueryNative.DeferCommand(WorldHandle, kDeferAddComponent, entity, tagTypeId, &tag, 1);
            }
            else
            {
                ChunkQueryNative.DeferCommand(WorldHandle, kDeferRemoveComponent, entity, tagTypeId, null, 0);
            }
        }

        /// <summary>
        /// Queues setting/overwriting a component value. Applies after the C# systems of the frame or the step. For an
        /// engine component, the engine keeps its own value of every field the mirror does not let a script write,
        /// merged against the value at the flush, and a component the engine owns throws
        /// <see cref="InvalidOperationException"/> here.
        /// </summary>
        public void SetComponent<T>(Entity entity, in T component) where T : unmanaged, IComponent
        {
            QueueWrite(kDeferSetComponent, entity, in component);
        }

        private const uint kDeferDestroyEntity = 1;
        private const uint kDeferAddComponent = 2;
        private const uint kDeferRemoveComponent = 3;
        private const uint kDeferSetComponent = 4;

        // A C# component queues its bytes as they are (kind 2 or 4); a mirror of an engine component queues a script
        // write, which adds or sets it, keeps the engine's fields and is refused at once for an engine-owned component.
        private void QueueWrite<T>(uint commandType, Entity entity, in T component) where T : unmanaged, IComponent
        {
            uint kind = ComponentType<T>.IsEngineComponent ? ChunkQueryNative.kDeferScriptWrite : commandType;
            fixed (T* componentBytes = &component)
            {
                ChunkQueryNative.DeferCommand(WorldHandle, kind, entity, ComponentType<T>.CachedId, componentBytes, (uint)Unsafe.SizeOf<T>());
            }
        }
    }
}
