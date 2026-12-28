using System;
using System.Runtime.InteropServices;
using GameEngine.Interop;

namespace GameEngine.ECS.Internal
{
    /// <summary>
    /// Mirror of the native GE_ECS_Interface_v4 struct layout (ECSABI.h). Field offsets, not
    /// names, are the contract: the order must match ECSABI.h exactly, and new native fields
    /// are appended at the end.
    /// </summary>
    [StructLayout(LayoutKind.Sequential)]
    internal struct GE_ECS_Interface_v4
    {
        public uint sizeBytes;
        public uint abiVersion;

        // v1.0-1.2 fields (13 function pointers; CachedQuery is the only query surface)
        public nint GetPrimaryWorld;
        public nint GetEntityCount;
        public nint CreateEmptyEntity;
        public nint CreatePrimitive;
        public nint IsEntityValid;
        public nint DestroyEntity;
        public nint SetName;
        public nint GetName;
        public nint RegisterBlobComponent;
        public nint GetComponentTypeIdByName;
        public nint SetComponentBytes;
        public nint GetComponentBytes;
        public nint RemoveComponent;

        // v1.3 fields (9 function pointers)
        public nint CachedQueryCreate;
        public nint CachedQueryDestroy;
        public nint CachedQueryReset;
        public nint CachedQueryGetArchetypeInfo;
        public nint CachedQueryGetChunkData;
        public nint CachedQueryGetChunkEntityIds;
        public nint HasComponent;
        public nint SetDeferStructuralChanges;
        public nint FlushDeferredCommands;

        // v1.4 fields (1 function pointer)
        public nint CachedQueryArchetypeHasComponent;

        // v1.5 fields (2 function pointers)
        public nint CreateEntityRaw;
        public nint DeferCommand;

        // v1.6 fields (2 function pointers)
        public nint CachedQueryGetComponentSlice;
        public nint CachedQueryGetEntityIdSlice;

        // v1.7 fields (2 function pointers): change-signaling chunk
        // enumeration (chunkVersion out param) + read-only span entry
        public nint CachedQueryGetChunkDataV2;
        public nint CachedQueryGetChunkDataReadOnly;

        // v2.1 fields (1 function pointer): blob component registration with a
        // reflected field table
        public nint RegisterBlobComponentWithSchema;

        // v2.2 fields (1 function pointer): the tag that switches a component off
        public nint GetComponentDisabledTypeId;

        // v2.3 fields (1 function pointer): the entity switch (World::SetEntityEnabledImmediate)
        public nint SetEntityEnabled;

        // v2.4 fields (2 function pointers): a script's write of an engine component, and the
        // engine's component defaults
        public nint SetComponentBytesFromScript;
        public nint GetComponentDefaults;

        // v2.5 fields (2 function pointers): an instance of a resident prefab (Scene::SpawnPrefab), and its
        // removal (Scene::DespawnPrefab)
        public nint SpawnPrefab;
        public nint DespawnPrefab;

        // v4.2 fields (1 function pointer): a query that visits what is switched off too
        public nint CachedQueryIncludeDisabled;
    }

    /// <summary>
    /// Loads GameEngine.Native and fetches the ECS ABI interface table through
    /// GE_ECS_GetInterface. The one place this assembly states the ABI version it binds.
    /// </summary>
    internal static class EcsInterfaceTable
    {
        private const uint kAbiMajor = 4;
        private const uint kAbiMinor = 2;
        private static readonly uint kAbi = (kAbiMajor << 16) | kAbiMinor;

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate int GE_ECS_GetInterface_Delegate(uint abiVersion, out nint table, out uint sizeBytes);

        /// <summary>
        /// Returns a copy of the native interface table. Throws when the native engine cannot
        /// be loaded, lacks the export, rejects the ABI version, or is older than this mirror.
        /// </summary>
        internal static GE_ECS_Interface_v4 Acquire()
        {
            nint nativeHandle = NativeEngineLibrary.Load(null, out _);

            if (!NativeLibrary.TryGetExport(nativeHandle, "GE_ECS_GetInterface", out nint getIfacePtr) || getIfacePtr == 0)
                throw new MissingMethodException("GE_ECS_GetInterface export not found in GameEngine.Native");

            var getIface = Marshal.GetDelegateForFunctionPointer<GE_ECS_GetInterface_Delegate>(getIfacePtr);
            int rc = getIface(kAbi, out nint tablePtr, out uint sizeBytes);
            if (rc == (int)NativeResult.NotFound)
                throw new InvalidOperationException(
                    $"The engine library refused ECS interface {kAbiMajor}.{kAbiMinor} that GameEngine.ECS.ABI was built for. " +
                    "Build the engine and the managed assemblies from the same source tree.");
            if (rc != 0 || tablePtr == 0 || sizeBytes == 0)
                throw new InvalidOperationException($"GE_ECS_GetInterface failed rc={rc}");

            var iface = Marshal.PtrToStructure<GE_ECS_Interface_v4>(tablePtr);
            RequireThisTable(iface.sizeBytes, iface.abiVersion);
            return iface;
        }

        /// <summary>
        /// Throws when an engine table of `sizeBytes` and `abiVersion` does not start with the functions of this mirror.
        /// A larger table does: functions are only ever appended. Two tables of one size with different versions have
        /// another function in the same place.
        /// </summary>
        internal static void RequireThisTable(uint sizeBytes, uint abiVersion)
        {
            int csSize = Marshal.SizeOf<GE_ECS_Interface_v4>();
            if (sizeBytes < (uint)csSize)
                throw new InvalidOperationException(
                    $"ECS ABI struct size mismatch (native={sizeBytes}, managed={csSize}). " +
                    "Native engine is older than the managed ECS.ABI assembly.");
            if (sizeBytes == (uint)csSize && abiVersion != kAbi)
                throw new InvalidOperationException(
                    $"The engine library has ECS interface {abiVersion >> 16}.{abiVersion & 0xFFFF}, and GameEngine.ECS.ABI " +
                    $"was built for {kAbiMajor}.{kAbiMinor}. Build the engine and the managed assemblies from the same " +
                    "source tree, and then compile the scripts again.");
        }
    }
}
