using System;
using System.Collections.Generic;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.Loader;

namespace GameEngine.ECS
{
    /// <summary>
    /// Field type of a reflected component field. Mirrors the native ECS FieldTypeId
    /// taxonomy (ECS/Reflection.h) — a stable, append-only value contract shared by the
    /// scene serializer, the inspector, and hot-reload layout migration. Never renumber.
    /// </summary>
    public enum ComponentFieldType : ushort
    {
        Unknown = 0,
        Bool = 1,
        Int8 = 2,
        Int16 = 3,
        Int32 = 4,
        Int64 = 5,
        UInt8 = 6,
        UInt16 = 7,
        UInt32 = 8,
        UInt64 = 9,
        Float = 10,
        Double = 11,
        Vec2 = 12,
        Vec3 = 13,
        Vec4 = 14,
        Quat = 15,
        Mat4 = 16,
        Color = 17,
        AssetGuid = 18,
        EntityHandle = 19,
        String = 20,
        Bytes = 21,
        RenderLayerMask = 22,
        WorldPosition = 23,
        /// <summary>A text of any length in a component of the engine. A C# component cannot have it.</summary>
        Text = 24,
    }

    /// <summary>
    /// One reflected field of a C# component, as emitted by the source generator.
    /// Offset/Size describe the field's byte span within the struct's MANAGED
    /// layout — the exact bytes chunk spans and Set/GetComponentBytes touch. The
    /// generated code reads the offset from the runtime, and the native side
    /// validates every span against the component size.
    /// </summary>
    public readonly struct ComponentFieldDesc
    {
        public readonly string Name;
        public readonly uint Offset;
        public readonly uint Size;
        public readonly ComponentFieldType Type;

        /// <summary>The engine's AssetType value that an AssetGuid field names, such as a PrefabRef's prefab; 0 for any
        /// asset and for every other field type.</summary>
        public readonly ushort AssetCategory;

        public ComponentFieldDesc(string name, uint offset, uint size, ComponentFieldType type, ushort assetCategory = 0)
        {
            Name = name;
            Offset = offset;
            Size = size;
            Type = type;
            AssetCategory = assetCategory;
        }
    }

    /// <summary>
    /// Name-keyed store of generator-emitted component schemas. Filled by each script
    /// assembly's [ModuleInitializer] registration hub; read by Ecs.RegisterBlobComponent
    /// so every blob registration path (generated systems, ComponentType&lt;T&gt;) carries
    /// its field table across the ABI. Keyed by the dotted registration name. An entry leaves
    /// when the context of the assembly that registered it unloads, so it never keeps that context.
    /// </summary>
    internal static class ComponentSchemaCatalog
    {
        internal readonly struct Entry
        {
            public readonly uint SizeBytes;
            public readonly ComponentFieldDesc[] Fields;

            /// <summary>The context that registered the component; null for one that never unloads.</summary>
            public readonly AssemblyLoadContext? Owner;

            public Entry(uint sizeBytes, ComponentFieldDesc[] fields, AssemblyLoadContext? owner)
            {
                SizeBytes = sizeBytes;
                Fields = fields;
                Owner = owner;
            }
        }

        private static readonly object s_lock = new object();
        private static readonly Dictionary<string, Entry> s_entries = new Dictionary<string, Entry>();
        private static readonly ConditionalWeakTable<AssemblyLoadContext, object> s_hookedContexts =
            new ConditionalWeakTable<AssemblyLoadContext, object>();

        /// <summary>Adds or replaces (hot-reload re-registers per assembly load) the schema that
        /// <paramref name="assembly"/> registers.</summary>
        public static void Put(string name, uint sizeBytes, ComponentFieldDesc[] fields, Assembly assembly)
        {
            AssemblyLoadContext? owner = AssemblyLoadContext.GetLoadContext(assembly);
            if (owner != null && !owner.IsCollectible)
                owner = null;
            lock (s_lock)
            {
                s_entries[name] = new Entry(sizeBytes, fields, owner);
                if (owner == null || s_hookedContexts.TryGetValue(owner, out _))
                    return;
                s_hookedContexts.Add(owner, string.Empty);
                owner.Unloading += RemoveEntriesOf;
            }
        }

        /// <summary>
        /// Registers each component that does not belong to <paramref name="scripts"/> again. The reload manager
        /// calls it by name after a script reload: the assembly of a package stays loaded and runs no initializer
        /// again, and the engine takes a component that a reload does not register for a removed one.
        /// </summary>
        internal static void RegisterKeptComponents(AssemblyLoadContext? scripts)
        {
            var kept = new List<KeyValuePair<string, Entry>>();
            lock (s_lock)
            {
                foreach (KeyValuePair<string, Entry> entry in s_entries)
                {
                    if (scripts == null || !ReferenceEquals(entry.Value.Owner, scripts))
                        kept.Add(entry);
                }
            }
            foreach (KeyValuePair<string, Entry> entry in kept)
                Ecs.RegisterInEngine(entry.Key, entry.Value.SizeBytes, entry.Value.Fields);
        }

        private static void RemoveEntriesOf(AssemblyLoadContext context)
        {
            lock (s_lock)
            {
                foreach (KeyValuePair<string, Entry> entry in s_entries)
                {
                    if (ReferenceEquals(entry.Value.Owner, context))
                        s_entries.Remove(entry.Key);
                }
            }
        }

        public static bool TryGet(string name, out Entry entry)
        {
            lock (s_lock)
            {
                return s_entries.TryGetValue(name, out entry);
            }
        }
    }
}
