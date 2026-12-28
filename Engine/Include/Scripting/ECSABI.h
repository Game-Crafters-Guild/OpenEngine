#pragma once
// ECSABI.h - Subsystem-scoped C ABI for ECS-related interop
//
// This header defines a small, versioned interface table for ECS operations.
// It intentionally lives outside ScriptingABI.h so subsystem bindings can stay
// modular (e.g. ECS, Rendering, etc.) without growing the general ABI surface.
//
// Base ABI types/macros (GE_API, GE_CDECL, GE_Result, GE_Handle, GE_ECS_Entity, etc.) are
// shared with ScriptingABI.h.

#include "Scripting/ScriptingABI.h"

#ifdef __cplusplus
extern "C" {
#endif

// -------- ECS ABI Versioning --------
#define GE_ECS_ABI_VERSION_ENCODE(major, minor) ((((major) & 0xFFFFu) << 16) | ((minor) & 0xFFFFu))
#define GE_ECS_ABI_VERSION_MAJOR(v)             (((v) >> 16) & 0xFFFFu)
#define GE_ECS_ABI_VERSION_MINOR(v)             ((v) & 0xFFFFu)

// Current ECS ABI version exposed via GE_ECS_GetInterface.
// v2.0: legacy per-entity query family (QueryCreate/QueryDestroy/QueryNext)
// deleted — CachedQuery chunk iteration is the sole query surface — and
// component type ids widened to the full 64-bit ComponentTypeId (consteval
// FNV-1a identity; the former uint32 fields truncated it and could not
// round-trip).
// v2.1 (minor, appended): RegisterBlobComponentWithSchema — a blob (C#)
// component registers a reflected field table alongside its name+size, making
// it first-class for scene save/load, the inspector, and hot-reload layout
// migration through the same ComponentFieldRegistry machinery native
// components use.
// v2.2 (minor, appended): GetComponentDisabledTypeId — the type id of the tag
// that switches a component off, so managed code enables and disables
// components through the deferred add/remove commands. The cached query
// follows the native enable model: it excludes disabled entities and every
// required component that is switched off, and ArchetypeHasComponent reports
// a switched-off optional component as absent.
// v2.3 (minor, appended): SetEntityEnabled — switches an entity on or off
// through World::SetEntityEnabledImmediate, so both activity tags move together
// and an entity switched back on under a parent that is on returns to queries
// at once; queued while structural changes are deferred.
// v2.4 (minor, appended): SetComponentBytesFromScript — a script's write of an
// engine component, which keeps the engine's bytes of the fields a script may
// not write and refuses a component the engine owns; GetComponentDefaults — the
// engine's default bytes of every component, which the C# mirrors' constructors copy.
// v2.5 (minor, appended): SpawnPrefab — an instance of a resident prefab through
// Scene::SpawnPrefab (EntityCommands.Spawn); DespawnPrefab — the root of an instance and its tree
// through Scene::DespawnPrefab (EntityCommands.Despawn); GE_ECS_FieldDesc.assetCategory, the asset
// category of an AssetGuid field (a C# PrefabRef names a prefab).
// v4.0: GE_ECS_Entity is 64 bits, the value of ECS::EntityHandle::Bits(), in every entity parameter, out
// parameter and entity id array. GE_ECS_Transform is the Transform component's own 64-byte layout, with the
// position in double, and SpawnPrefab takes it; GetTransform and SetTransform are deleted: a script reads and
// writes the transform as a component (ComponentType<Transform>.Get and Set). A managed assembly built for an
// earlier major (2.x or 3.x) is refused and must be built again.
// v4.2 (minor, appended): CachedQueryIncludeDisabled — the query visits what is switched off too
// ([IncludeDisabled] on an IEntitySystem). The managed side refuses two tables of one size with different versions.
static const uint32_t GE_ECS_ABI_VERSION_CURRENT = GE_ECS_ABI_VERSION_ENCODE(4u, 2u);

// Component type identity: the engine's 64-bit ComponentTypeId (the FNV-1a hash
// of the normalized type name). 0 is reserved to mean "none/invalid".
typedef uint64_t GE_ECS_ComponentTypeId;

typedef enum GE_ECS_PrimitiveType
{
    GE_ECS_Primitive_Cube = 0,
    GE_ECS_Primitive_Sphere = 1,
    GE_ECS_Primitive_Capsule = 2,
    GE_ECS_Primitive_Plane = 3
} GE_ECS_PrimitiveType;

// The bytes of Components::Transform: the local position in meters as doubles, the basis (rotation
// times scale, column-major) and zero padding. 64 bytes, the same offsets as the component.
typedef struct GE_ECS_Transform
{
    double positionX;
    double positionY;
    double positionZ;
    float basis[9];
    uint32_t padding;
} GE_ECS_Transform;

// Function pointer types for the ECS interface table.
typedef GE_Result (GE_CDECL *GE_ECSABI_GetPrimaryWorld_Fn)(GE_Handle* outWorld);
typedef GE_Result (GE_CDECL *GE_ECSABI_GetEntityCount_Fn)(GE_Handle world, int32_t* outCount);
typedef GE_Result (GE_CDECL *GE_ECSABI_CreateEmptyEntity_Fn)(GE_Handle world,
                                                             const char* nameUtf8,
                                                             uint32_t nameLen,
                                                             GE_ECS_Entity parentEntity,
                                                             GE_ECS_Entity* outEntity);
typedef GE_Result (GE_CDECL *GE_ECSABI_CreatePrimitive_Fn)(GE_Handle world,
                                                           GE_ECS_PrimitiveType primitive,
                                                           const char* nameUtf8,
                                                           uint32_t nameLen,
                                                           GE_ECS_Entity parentEntity,
                                                           GE_ECS_Entity* outEntity);
typedef GE_Result (GE_CDECL *GE_ECSABI_IsEntityValid_Fn)(GE_Handle world, GE_ECS_Entity entity, int32_t* outValid);
typedef GE_Result (GE_CDECL *GE_ECSABI_DestroyEntity_Fn)(GE_Handle world, GE_ECS_Entity entity);
typedef GE_Result (GE_CDECL *GE_ECSABI_SetName_Fn)(GE_Handle world, GE_ECS_Entity entity, const char* nameUtf8, uint32_t nameLen);
typedef GE_Result (GE_CDECL *GE_ECSABI_GetName_Fn)(GE_Handle world, GE_ECS_Entity entity, char* outNameUtf8, uint32_t outCap, uint32_t* outLen);

typedef GE_Result (GE_CDECL *GE_ECSABI_RegisterBlobComponent_Fn)(const char* nameUtf8, uint32_t nameLen, uint32_t sizeBytes, GE_ECS_ComponentTypeId* outTypeId);
typedef GE_Result (GE_CDECL *GE_ECSABI_GetComponentTypeIdByName_Fn)(const char* nameUtf8, uint32_t nameLen, GE_ECS_ComponentTypeId* outTypeId);
// The raw byte write. A component the engine owns is refused as SetComponentBytesFromScript refuses
// it (GE_Result_InvalidArg, the same last error); every GE_Result_InvalidArg sets the last error.
typedef GE_Result (GE_CDECL *GE_ECSABI_SetComponentBytes_Fn)(GE_Handle world, GE_ECS_Entity entity, GE_ECS_ComponentTypeId componentTypeId, const uint8_t* data, uint32_t dataLen);
typedef GE_Result (GE_CDECL *GE_ECSABI_GetComponentBytes_Fn)(GE_Handle world, GE_ECS_Entity entity, GE_ECS_ComponentTypeId componentTypeId, uint8_t* outData, uint32_t outCap, uint32_t* outLen);
typedef GE_Result (GE_CDECL *GE_ECSABI_RemoveComponent_Fn)(GE_Handle world, GE_ECS_Entity entity, GE_ECS_ComponentTypeId componentTypeId);

// v1.3: Cached query for chunk-based iteration (source-generated ECS systems)
typedef GE_Result (GE_CDECL *GE_ECSABI_CachedQueryCreate_Fn)(GE_Handle world,
                                                              const GE_ECS_ComponentTypeId* requiredTypeIds,
                                                              uint32_t requiredCount,
                                                              const GE_ECS_ComponentTypeId* excludedTypeIds,
                                                              uint32_t excludedCount,
                                                              GE_Handle* outQuery);
typedef GE_Result (GE_CDECL *GE_ECSABI_CachedQueryDestroy_Fn)(GE_Handle query);
typedef GE_Result (GE_CDECL *GE_ECSABI_CachedQueryReset_Fn)(GE_Handle query,
                                                             uint32_t* outArchetypeCount);
typedef GE_Result (GE_CDECL *GE_ECSABI_CachedQueryGetArchetypeInfo_Fn)(GE_Handle query,
                                                                        uint32_t archetypeIndex,
                                                                        uint32_t* outEntityCount,
                                                                        uint32_t* outChunkCount);
typedef GE_Result (GE_CDECL *GE_ECSABI_CachedQueryGetChunkData_Fn)(GE_Handle query,
                                                                    uint32_t archetypeIndex,
                                                                    uint32_t chunkIndex,
                                                                    GE_ECS_ComponentTypeId componentTypeId,
                                                                    void** outData,
                                                                    uint32_t* outCount,
                                                                    uint32_t* outStride);
typedef GE_Result (GE_CDECL *GE_ECSABI_CachedQueryGetChunkEntityIds_Fn)(GE_Handle query,
                                                                         uint32_t archetypeIndex,
                                                                         uint32_t chunkIndex,
                                                                         GE_ECS_Entity** outEntityIds,
                                                                         uint32_t* outCount);

// v1.3: Component presence check
typedef GE_Result (GE_CDECL *GE_ECSABI_HasComponent_Fn)(GE_Handle world,
                                                         GE_ECS_Entity entity,
                                                         GE_ECS_ComponentTypeId componentTypeId,
                                                         int32_t* outHas);

// v1.3: Structural change fencing for managed system ticks
typedef GE_Result (GE_CDECL *GE_ECSABI_SetDeferStructuralChanges_Fn)(GE_Handle world, int32_t defer);
typedef GE_Result (GE_CDECL *GE_ECSABI_FlushDeferredCommands_Fn)(GE_Handle world);

// v1.4: Per-archetype component presence check for optional component support
typedef GE_Result (GE_CDECL *GE_ECSABI_CachedQueryArchetypeHasComponent_Fn)(
    GE_Handle query,
    uint32_t archetypeIndex,
    GE_ECS_ComponentTypeId componentTypeId,
    int32_t* outHas);

// v1.5: Entity command buffer — raw entity creation and explicit deferred commands. commandType: 1 destroy
// the entity, 2 add a component, 3 remove a component, 4 set a component, and (v2.4) 5 a script's add or set
// of an engine component, applied at the flush as SetComponentBytesFromScript is (the engine keeps its fields).
// Commands 2, 4 and 5 are refused at once, with the last error, for a component the engine owns.
typedef GE_Result (GE_CDECL *GE_ECSABI_CreateEntityRaw_Fn)(
    GE_Handle world, GE_ECS_Entity* outEntity);
typedef GE_Result (GE_CDECL *GE_ECSABI_DeferCommand_Fn)(
    GE_Handle world, uint32_t commandType, GE_ECS_Entity entity,
    GE_ECS_ComponentTypeId componentTypeId, const void* data, uint32_t dataLen);

// v2.1: One reflected field of a blob component, marshaled from the managed
// source generator. fieldType carries the ECS FieldTypeId underlying value
// (a stable append-only taxonomy — see ECS/Reflection.h); offset/size describe
// the field's byte span within the component and MUST match the blittable
// layout the managed side reads/writes through Set/GetComponentBytes and chunk
// spans (LayoutKind.Sequential managed layout — the same bytes both sides touch).
typedef struct GE_ECS_FieldDesc
{
    const char* nameUtf8;  // field name; not required to be null-terminated
    uint32_t    nameLen;
    uint32_t    offset;    // byte offset within the component
    uint32_t    size;      // total byte span (elementSize * count for arrays)
    uint16_t    fieldType; // ECS::FieldTypeId underlying value; 0 (Unknown) is invalid
    uint16_t    assetCategory; // (v2.5) the AssetType an AssetGuid field names; 0 for any, and for other types
} GE_ECS_FieldDesc;

// The AssetType value of a prefab, the category a C# PrefabRef field names.
#define GE_ECS_ASSET_CATEGORY_PREFAB 42u

// v2.1: Register a blob component together with its reflected field table.
// Subsumes RegisterBlobComponent for schema-carrying components:
//   * unknown name          -> registers the blob and its field table
//   * known name, same size -> replaces the field table (idempotent re-load)
//   * known name, new size or moved/renamed fields -> hot-reload relayout:
//     migrates placed instances in the primary world (same-named fields are
//     preserved, new fields default to zero) and updates the recorded size —
//     the case plain RegisterBlobComponent must keep rejecting.
// The field array and all name buffers may be temporaries; the engine copies.
typedef GE_Result (GE_CDECL *GE_ECSABI_RegisterBlobComponentWithSchema_Fn)(
    const char* nameUtf8, uint32_t nameLen, uint32_t sizeBytes,
    const GE_ECS_FieldDesc* fields, uint32_t fieldCount,
    GE_ECS_ComponentTypeId* outTypeId);

// v2.2: The ComponentDisabled tag of a registered component (the id the native
// Entity::SetEnabled<T> writes), registering the tag on first use. Adding the
// tag to an entity switches the component off; removing it switches it back on.
// A component declared NotToggleable (Transform, Name, the hierarchy links) has
// no on/off state: the call succeeds and writes 0, and such a component is
// always on. An unknown id and an enable-state tag itself give NotFound.
typedef GE_Result (GE_CDECL *GE_ECSABI_GetComponentDisabledTypeId_Fn)(
    GE_ECS_ComponentTypeId componentTypeId, GE_ECS_ComponentTypeId* outDisabledTypeId);

// v2.3: Switch an entity on or off — ECS::Disabled and the derived
// DisabledInHierarchy together, except that switching on keeps the derived tag
// while the entity's parent is still off (World::SetEntityEnabledImmediate).
// Queued while structural changes are deferred and applied at the flush;
// immediate otherwise.
typedef GE_Result (GE_CDECL *GE_ECSABI_SetEntityEnabled_Fn)(GE_Handle world, GE_ECS_Entity entity, int32_t enabled);

// v2.4: A script's write of an engine component (ComponentType<T>.Set of a C# mirror). The
// script's bytes replace the fields a script may write; every Hidden, ReadOnly and Transient field
// and the padding keep the engine's bytes (World::SetComponentBytesFromScriptImmediate). A
// component the engine owns (a struct-level @ge-readonly) or engine runtime state
// (@ge-engine-internal) is refused with GE_Result_InvalidArg, and the last error
// (GE_GetLastScriptError) names the component and the system that writes it. An absent component
// is added with its required components. Queued while structural changes are deferred; the merge
// then runs at the flush, against the value at that point.
typedef GE_Result (GE_CDECL *GE_ECSABI_SetComponentBytesFromScript_Fn)(GE_Handle world, GE_ECS_Entity entity,
                                                                       GE_ECS_ComponentTypeId componentTypeId,
                                                                       const uint8_t* data, uint32_t dataLen);

// v2.4: The engine's default value of every component that has one: the bytes of the
// default-constructed C++ struct (ComponentFactory::GetDefaultBytes). Writes one record per
// component back to back, {uint64_t typeId, uint32_t size, size bytes}, unaligned, and the total
// in outLen. With outData null or outCap below the total it writes no record, sets outLen, and
// returns GE_Result_BufferFull for a non-null outData. Main thread only: a user-script reload
// rewrites the defaults.
typedef GE_Result (GE_CDECL *GE_ECSABI_GetComponentDefaults_Fn)(uint8_t* outData, uint32_t outCap, uint32_t* outLen);

// v2.5: Spawns the prefab `prefabGuid` (16 bytes, the engine's GUID byte order) through Scene::SpawnPrefab: the root
// at `at` under `parent` (0 for none), written to outRoot. It runs at once, also while changes are deferred.
// A prefab that is not resident gives GE_Result_NotFound and root 0. Main thread only, outside a job.
typedef GE_Result (GE_CDECL *GE_ECSABI_SpawnPrefab_Fn)(GE_Handle world, const uint8_t* prefabGuid,
                                                       const GE_ECS_Transform* at, GE_ECS_Entity parent,
                                                       GE_ECS_Entity* outRoot);

// v2.5: Destroys `root` and every entity under it through Scene::DespawnPrefab, queued as DestroyEntity queues; it
// checks no instance marker. A root that is not alive gives GE_Result_NotFound. Main thread only, outside a job: a call
// from another thread gives GE_Result_Fail and the last error.
typedef GE_Result (GE_CDECL *GE_ECSABI_DespawnPrefab_Fn)(GE_Handle world, GE_ECS_Entity root);

// v4.2: The query visits the entities and the components that are switched off too, from its next reset
// (CachedQuery::IncludeDisabled).
typedef GE_Result (GE_CDECL *GE_ECSABI_CachedQueryIncludeDisabled_Fn)(GE_Handle query);

// v1.7: Change-signaling chunk enumeration (design M11/Q7).
// outChunkVersion (nullable) receives the requested component column's
// write-grant version for the chunk — a uint64 monotonic stamp to compare
// against a consumer gate sampled from World::GetGlobalSystemVersion().
// The V2 entry returns a MUTABLE span and records a write grant (stamps);
// the ReadOnly entry returns the const column and never stamps — managed
// READS must use it so they stop over-stamping.
typedef GE_Result (GE_CDECL *GE_ECSABI_CachedQueryGetChunkDataV2_Fn)(GE_Handle query,
                                                                      uint32_t archetypeIndex,
                                                                      uint32_t chunkIndex,
                                                                      GE_ECS_ComponentTypeId componentTypeId,
                                                                      void** outData,
                                                                      uint32_t* outCount,
                                                                      uint32_t* outStride,
                                                                      uint64_t* outChunkVersion);
typedef GE_Result (GE_CDECL *GE_ECSABI_CachedQueryGetChunkDataReadOnly_Fn)(GE_Handle query,
                                                                            uint32_t archetypeIndex,
                                                                            uint32_t chunkIndex,
                                                                            GE_ECS_ComponentTypeId componentTypeId,
                                                                            const void** outData,
                                                                            uint32_t* outCount,
                                                                            uint32_t* outStride,
                                                                            uint64_t* outChunkVersion);

// v1.6: Slice-based component data access (heterogeneous chunk support).
// Unlike GetChunkData which indexes by chunk, these index by entity offset
// within an archetype, returning the maximum contiguous slice from that offset.
// With colocated storage, all components share the same chunk boundaries,
// so the slice always covers a contiguous range within one chunk.
typedef GE_Result (GE_CDECL *GE_ECSABI_CachedQueryGetComponentSlice_Fn)(
    GE_Handle query,
    uint32_t archetypeIndex,
    GE_ECS_ComponentTypeId componentTypeId,
    uint32_t entityOffset,
    void** outData,
    uint32_t* outCount,
    uint32_t* outStride);

typedef GE_Result (GE_CDECL *GE_ECSABI_CachedQueryGetEntityIdSlice_Fn)(
    GE_Handle query,
    uint32_t archetypeIndex,
    uint32_t entityOffset,
    uint32_t maxCount,
    GE_ECS_Entity** outEntityIds,
    uint32_t* outCount);

typedef struct GE_ECS_Interface_v4
{
    uint32_t sizeBytes;  // sizeof(GE_ECS_Interface_v4)
    uint32_t abiVersion; // GE_ECS_ABI_VERSION_CURRENT

    GE_ECSABI_GetPrimaryWorld_Fn   GetPrimaryWorld;
    GE_ECSABI_GetEntityCount_Fn    GetEntityCount;
    GE_ECSABI_CreateEmptyEntity_Fn CreateEmptyEntity;
    GE_ECSABI_CreatePrimitive_Fn   CreatePrimitive;

    // Entity ops
    GE_ECSABI_IsEntityValid_Fn     IsEntityValid;
    GE_ECSABI_DestroyEntity_Fn     DestroyEntity;

    // Common engine components
    GE_ECSABI_SetName_Fn           SetName;
    GE_ECSABI_GetName_Fn           GetName;

    // Runtime-defined components (blob) and type-erased component access
    GE_ECSABI_RegisterBlobComponent_Fn    RegisterBlobComponent;
    GE_ECSABI_GetComponentTypeIdByName_Fn GetComponentTypeIdByName;
    GE_ECSABI_SetComponentBytes_Fn        SetComponentBytes;
    GE_ECSABI_GetComponentBytes_Fn        GetComponentBytes;
    GE_ECSABI_RemoveComponent_Fn          RemoveComponent;

    // v1.3: Cached chunk queries for high-performance iteration
    GE_ECSABI_CachedQueryCreate_Fn              CachedQueryCreate;
    GE_ECSABI_CachedQueryDestroy_Fn             CachedQueryDestroy;
    GE_ECSABI_CachedQueryReset_Fn               CachedQueryReset;
    GE_ECSABI_CachedQueryGetArchetypeInfo_Fn    CachedQueryGetArchetypeInfo;
    GE_ECSABI_CachedQueryGetChunkData_Fn        CachedQueryGetChunkData;
    GE_ECSABI_CachedQueryGetChunkEntityIds_Fn   CachedQueryGetChunkEntityIds;
    GE_ECSABI_HasComponent_Fn                   HasComponent;
    GE_ECSABI_SetDeferStructuralChanges_Fn      SetDeferStructuralChanges;
    GE_ECSABI_FlushDeferredCommands_Fn          FlushDeferredCommands;

    // v1.4: Per-archetype component presence check for optional component support
    GE_ECSABI_CachedQueryArchetypeHasComponent_Fn CachedQueryArchetypeHasComponent;

    // v1.5: Entity command buffer
    GE_ECSABI_CreateEntityRaw_Fn   CreateEntityRaw;
    GE_ECSABI_DeferCommand_Fn      DeferCommand;

    // v1.6: Slice-based iteration for heterogeneous chunk support
    GE_ECSABI_CachedQueryGetComponentSlice_Fn CachedQueryGetComponentSlice;
    GE_ECSABI_CachedQueryGetEntityIdSlice_Fn  CachedQueryGetEntityIdSlice;

    // v1.7: Change-signaling chunk enumeration (chunkVersion out param) and
    // the read-only span entry (managed reads stop over-stamping — Q7/M11)
    GE_ECSABI_CachedQueryGetChunkDataV2_Fn       CachedQueryGetChunkDataV2;
    GE_ECSABI_CachedQueryGetChunkDataReadOnly_Fn CachedQueryGetChunkDataReadOnly;

    // v2.1: blob component registration with a reflected field table
    GE_ECSABI_RegisterBlobComponentWithSchema_Fn RegisterBlobComponentWithSchema;

    // v2.2: the tag that switches a component off
    GE_ECSABI_GetComponentDisabledTypeId_Fn GetComponentDisabledTypeId;

    // v2.3: the entity switch (World::SetEntityEnabledImmediate)
    GE_ECSABI_SetEntityEnabled_Fn SetEntityEnabled;

    // v2.4: a script's component write, and the component defaults
    GE_ECSABI_SetComponentBytesFromScript_Fn SetComponentBytesFromScript;
    GE_ECSABI_GetComponentDefaults_Fn        GetComponentDefaults;

    // v2.5: an instance of a resident prefab (Scene::SpawnPrefab), and its removal (Scene::DespawnPrefab)
    GE_ECSABI_SpawnPrefab_Fn   SpawnPrefab;
    GE_ECSABI_DespawnPrefab_Fn DespawnPrefab;

    // v4.2: a query that visits what is switched off too
    GE_ECSABI_CachedQueryIncludeDisabled_Fn CachedQueryIncludeDisabled;
} GE_ECS_Interface_v4;

// Bootstrap entry: returns a pointer to the requested ECS interface version.
GE_API GE_Result GE_CDECL GE_ECS_GetInterface(uint32_t abiVersion, const void** outTable, uint32_t* outSizeBytes);

// -------- Host ECS state sharing --------
// When the host (EXE) and GameEngine.Native.dll both statically link Engine.lib,
// each gets its own copy of the ComponentRegistry maps. Call this once at
// startup to redirect the DLL's registry to the host's, ensuring shared
// handlers and shared name/blob component metadata.
//
// Note: ComponentTypeId is a consteval FNV-1a hash of the type name,
// so there is no allocator to share — type IDs are compile-time constants
// identical across DLLs by construction. The redirect covers only
// ComponentRegistry. Pass the results of ComponentRegistry::Get*Ptr() from the
// host module. Pass all NULL to revert to DLL-local state.
//
// Required initialization order (single-threaded, before any managed code runs):
//   1. GE_SetHostEcsState(...)           — share ComponentRegistry
//   2. GE_ScriptingInitialize(...)       — start managed runtime
GE_API GE_Result GE_CDECL GE_SetHostEcsState(void* registryComponents,
                                               void* registryNames,
                                               void* registryHandlers);

// Direct exports (optional convenience; still routed through GE_ECS_GetInterface for multi-binding).
// Use the ECSABI_ prefix to avoid colliding with the legacy ECS example exports
// already present in ScriptingABI.
GE_API GE_Result GE_CDECL GE_ECSABI_GetPrimaryWorld(GE_Handle* outWorld);
GE_API GE_Result GE_CDECL GE_ECSABI_GetEntityCount(GE_Handle world, int32_t* outCount);
GE_API GE_Result GE_CDECL GE_ECSABI_CreateEmptyEntity(GE_Handle world,
                                                      const char* nameUtf8,
                                                      uint32_t nameLen,
                                                      GE_ECS_Entity parentEntity,
                                                      GE_ECS_Entity* outEntity);
GE_API GE_Result GE_CDECL GE_ECSABI_CreatePrimitive(GE_Handle world,
                                                   GE_ECS_PrimitiveType primitive,
                                                   const char* nameUtf8,
                                                   uint32_t nameLen,
                                                   GE_ECS_Entity parentEntity,
                                                   GE_ECS_Entity* outEntity);

GE_API GE_Result GE_CDECL GE_ECSABI_IsEntityValid(GE_Handle world, GE_ECS_Entity entity, int32_t* outValid);
GE_API GE_Result GE_CDECL GE_ECSABI_DestroyEntity(GE_Handle world, GE_ECS_Entity entity);
GE_API GE_Result GE_CDECL GE_ECSABI_SetName(GE_Handle world, GE_ECS_Entity entity, const char* nameUtf8, uint32_t nameLen);
GE_API GE_Result GE_CDECL GE_ECSABI_GetName(GE_Handle world, GE_ECS_Entity entity, char* outNameUtf8, uint32_t outCap, uint32_t* outLen);

GE_API GE_Result GE_CDECL GE_ECSABI_RegisterBlobComponent(const char* nameUtf8, uint32_t nameLen, uint32_t sizeBytes, GE_ECS_ComponentTypeId* outTypeId);
GE_API GE_Result GE_CDECL GE_ECSABI_RegisterBlobComponentWithSchema(
    const char* nameUtf8, uint32_t nameLen, uint32_t sizeBytes,
    const GE_ECS_FieldDesc* fields, uint32_t fieldCount,
    GE_ECS_ComponentTypeId* outTypeId);
GE_API GE_Result GE_CDECL GE_ECSABI_GetComponentTypeIdByName(const char* nameUtf8, uint32_t nameLen, GE_ECS_ComponentTypeId* outTypeId);
GE_API GE_Result GE_CDECL GE_ECSABI_GetComponentDisabledTypeId(GE_ECS_ComponentTypeId componentTypeId, GE_ECS_ComponentTypeId* outDisabledTypeId);
GE_API GE_Result GE_CDECL GE_ECSABI_SetEntityEnabled(GE_Handle world, GE_ECS_Entity entity, int32_t enabled);
GE_API GE_Result GE_CDECL GE_ECSABI_SetComponentBytesFromScript(GE_Handle world, GE_ECS_Entity entity,
                                                                GE_ECS_ComponentTypeId componentTypeId,
                                                                const uint8_t* data, uint32_t dataLen);
GE_API GE_Result GE_CDECL GE_ECSABI_GetComponentDefaults(uint8_t* outData, uint32_t outCap, uint32_t* outLen);
GE_API GE_Result GE_CDECL GE_ECSABI_SpawnPrefab(GE_Handle world, const uint8_t* prefabGuid, const GE_ECS_Transform* at,
                                                GE_ECS_Entity parent, GE_ECS_Entity* outRoot);
GE_API GE_Result GE_CDECL GE_ECSABI_DespawnPrefab(GE_Handle world, GE_ECS_Entity root);
GE_API GE_Result GE_CDECL GE_ECSABI_SetComponentBytes(GE_Handle world, GE_ECS_Entity entity, GE_ECS_ComponentTypeId componentTypeId, const uint8_t* data, uint32_t dataLen);
GE_API GE_Result GE_CDECL GE_ECSABI_GetComponentBytes(GE_Handle world, GE_ECS_Entity entity, GE_ECS_ComponentTypeId componentTypeId, uint8_t* outData, uint32_t outCap, uint32_t* outLen);
GE_API GE_Result GE_CDECL GE_ECSABI_RemoveComponent(GE_Handle world, GE_ECS_Entity entity, GE_ECS_ComponentTypeId componentTypeId);

// v1.3: Cached chunk queries
GE_API GE_Result GE_CDECL GE_ECSABI_CachedQueryCreate(GE_Handle world,
                                                       const GE_ECS_ComponentTypeId* requiredTypeIds,
                                                       uint32_t requiredCount,
                                                       const GE_ECS_ComponentTypeId* excludedTypeIds,
                                                       uint32_t excludedCount,
                                                       GE_Handle* outQuery);
GE_API GE_Result GE_CDECL GE_ECSABI_CachedQueryDestroy(GE_Handle query);
GE_API GE_Result GE_CDECL GE_ECSABI_CachedQueryIncludeDisabled(GE_Handle query);
GE_API GE_Result GE_CDECL GE_ECSABI_CachedQueryReset(GE_Handle query,
                                                      uint32_t* outArchetypeCount);
GE_API GE_Result GE_CDECL GE_ECSABI_CachedQueryGetArchetypeInfo(GE_Handle query,
                                                                  uint32_t archetypeIndex,
                                                                  uint32_t* outEntityCount,
                                                                  uint32_t* outChunkCount);
GE_API GE_Result GE_CDECL GE_ECSABI_CachedQueryGetChunkData(GE_Handle query,
                                                              uint32_t archetypeIndex,
                                                              uint32_t chunkIndex,
                                                              GE_ECS_ComponentTypeId componentTypeId,
                                                              void** outData,
                                                              uint32_t* outCount,
                                                              uint32_t* outStride);
GE_API GE_Result GE_CDECL GE_ECSABI_CachedQueryGetChunkEntityIds(GE_Handle query,
                                                                   uint32_t archetypeIndex,
                                                                   uint32_t chunkIndex,
                                                                   GE_ECS_Entity** outEntityIds,
                                                                   uint32_t* outCount);
GE_API GE_Result GE_CDECL GE_ECSABI_HasComponent(GE_Handle world,
                                                   GE_ECS_Entity entity,
                                                   GE_ECS_ComponentTypeId componentTypeId,
                                                   int32_t* outHas);
GE_API GE_Result GE_CDECL GE_ECSABI_SetDeferStructuralChanges(GE_Handle world, int32_t defer);
GE_API GE_Result GE_CDECL GE_ECSABI_FlushDeferredCommands(GE_Handle world);

// v1.4: Per-archetype component presence check
GE_API GE_Result GE_CDECL GE_ECSABI_CachedQueryArchetypeHasComponent(GE_Handle query,
                                                                       uint32_t archetypeIndex,
                                                                       GE_ECS_ComponentTypeId componentTypeId,
                                                                       int32_t* outHas);

// v1.5: Entity command buffer
GE_API GE_Result GE_CDECL GE_ECSABI_CreateEntityRaw(GE_Handle world, GE_ECS_Entity* outEntity);
GE_API GE_Result GE_CDECL GE_ECSABI_DeferCommand(GE_Handle world, uint32_t commandType,
                                                   GE_ECS_Entity entity, GE_ECS_ComponentTypeId componentTypeId,
                                                   const void* data, uint32_t dataLen);

// v1.6: Slice-based iteration
GE_API GE_Result GE_CDECL GE_ECSABI_CachedQueryGetComponentSlice(
    GE_Handle query, uint32_t archetypeIndex, GE_ECS_ComponentTypeId componentTypeId,
    uint32_t entityOffset, void** outData, uint32_t* outCount, uint32_t* outStride);
GE_API GE_Result GE_CDECL GE_ECSABI_CachedQueryGetEntityIdSlice(
    GE_Handle query, uint32_t archetypeIndex, uint32_t entityOffset,
    uint32_t maxCount, GE_ECS_Entity** outEntityIds, uint32_t* outCount);

// v1.7: Change-signaling chunk enumeration + read-only span (see typedefs)
GE_API GE_Result GE_CDECL GE_ECSABI_CachedQueryGetChunkDataV2(
    GE_Handle query, uint32_t archetypeIndex, uint32_t chunkIndex,
    GE_ECS_ComponentTypeId componentTypeId, void** outData, uint32_t* outCount,
    uint32_t* outStride, uint64_t* outChunkVersion);
GE_API GE_Result GE_CDECL GE_ECSABI_CachedQueryGetChunkDataReadOnly(
    GE_Handle query, uint32_t archetypeIndex, uint32_t chunkIndex,
    GE_ECS_ComponentTypeId componentTypeId, const void** outData, uint32_t* outCount,
    uint32_t* outStride, uint64_t* outChunkVersion);

#ifdef __cplusplus
} // extern "C"
#endif


