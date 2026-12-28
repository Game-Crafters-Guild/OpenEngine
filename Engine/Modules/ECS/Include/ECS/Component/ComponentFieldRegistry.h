#pragma once

// ComponentFieldRegistry — runtime ComponentTypeId -> reflected field table.
//
// GE_REFLECT produces a per-type Reflection<T>::Fields table at compile time, but
// the editor (and other runtime consumers) only know a component by its runtime
// ComponentTypeId. This registry bridges the two: reflected components register
// their field span here once at startup, and consumers look it up by type id.
//
// The registry holds a NON-OWNING span over each component's constexpr Reflection<T>::Fields by
// default (zero per-component heap). The first per-field mutation (SetFieldFlags / SetFieldEnum)
// copies the table into an owned vector (copy-on-write) and re-points the span at it, so the
// constexpr source is never modified and unflagged components stay copy-free.
//
// Kept deliberately standalone (NOT folded into the widely-included
// ComponentRegistry.h) so adding it doesn't recompile the whole engine.

#include "ECS/Reflection.h"  // FieldInfo

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace GameEngine {
namespace ECS {

// Mirror of ECS.h's alias (consteval FNV-1a hash of the type name). Declared here to
// avoid pulling the heavy ECS.h into this small header; identical re-declaration
// is well-formed when both are visible.
using ComponentTypeId = std::uint64_t;

// Whether a script may write a component (ComponentType<T>.Set from C#).
enum class ScriptWrite : std::uint8_t
{
    Allowed,
    EngineOwned,    // "// @ge-readonly" on the struct: the engine writes it; a script reads it
    EngineInternal, // "// @ge-engine-internal": engine runtime state, no game API
};

// One run of bytes [Begin, End) of a component that a script's write takes from the script.
struct ScriptWritableRange
{
    std::uint32_t Begin = 0;
    std::uint32_t End = 0;
};

// What a script's write of a component may do, resolved when the type registers and kept with its
// field table: whether a script may write it, who writes it when it may not, and the byte runs a
// write takes from the script (every field with no Hidden, ReadOnly or Transient flag, in offset
// order, adjacent fields joined; every other byte, the padding included, keeps the engine's value).
// The views are the registry's; they follow a re-registration and every flag change.
struct ScriptWriteRule
{
    ScriptWrite Access = ScriptWrite::Allowed;
    std::string_view Writer;
    std::span<const ScriptWritableRange> Ranges;
};

/// The module that registers the field table of a type, and the number of each of its loads that did, oldest first
/// (ModuleRegistrationStamp). The engine has an empty ModuleId.
struct FieldTableLoads
{
    std::string_view ModuleId;
    std::span<const std::uint64_t> Loads;
};

/// Maximum nesting depth when resolving reflected arrays of structures.
inline constexpr std::uint32_t kMaxStructArrayDepth = 8;

/// Layout of a reflected C array of a registered struct (FieldInfo::ElementStruct).
struct StructArrayLayout
{
    std::span<const FieldInfo> ElementFields;
    std::uint32_t Stride = 0;
    std::uint32_t Count = 0;
};

/// EntityHandle values side by side in the bytes of a component.
struct EntityFieldRun
{
    std::uint32_t Offset = 0;
    std::uint32_t Count = 0;
    /// The field of the component that holds them: a handle, an array of handles or an array of structs. The view is the
    /// registry's.
    std::string_view Field;
};

// Thread rule: FindByName runs on any thread, also while the main thread registers. Every other call
// runs on the main thread and takes no lock. A span or view that a call returns stays valid until its
// type registers again or its module is purged.
class ComponentFieldRegistry
{
public:
    // Register a reflected component's field table and its canonical (normalized,
    // cross-compiler-stable) type name. Idempotent (last write wins): the marks of the
    // component and of its fields go too, so set them after each registration. The table is
    // a view over storage that must outlive its entry; the registry copies the name.
    // Editor code derives a human title from this name instead of a hardcoded map.
    static void Register(ComponentTypeId typeId, std::span<const FieldInfo> fields,
                         std::string_view canonicalName = {});

    // Register a field table the registry must deep-copy: the FieldInfo array, every
    // field's Name, and the canonical name are copied into registry-owned storage, so
    // the caller's buffers may be temporaries (the scripting ABI marshals them from
    // managed memory that dies when the call returns). Only Name is deep-copied —
    // Tooltip/Label/EnumNames views must be empty or point at static storage. Idempotent
    // (last write wins): re-registration on a hot-reload replaces the owned table.
    static void RegisterOwned(ComponentTypeId typeId, std::span<const FieldInfo> fields,
                              std::string_view canonicalName);

    // Field table for a component type, or an empty span if it has none registered.
    static std::span<const FieldInfo> Get(ComponentTypeId typeId);

    // Apply policy flags (Hidden / ReadOnly) to a single reflected field, found by
    // name. No-op if the type or field isn't registered. Must run AFTER the type's
    // Register (GE_REFLECT_FIELD_FLAGS is emitted/written after GE_REGISTER_COMPONENT).
    static void SetFieldFlags(ComponentTypeId typeId, std::string_view fieldName, FieldFlags flags);

    // Bind inspector slider bounds [minValue, maxValue] to a single reflected
    // field, found by name. No-op if the type or field isn't registered. Must run
    // AFTER the type's Register. The inspector renders a clamped slider when set.
    static void SetFieldRange(ComponentTypeId typeId, std::string_view fieldName, float minValue,
                              float maxValue);

    // Bind editor tooltip text to a single reflected field, found by name. The
    // string is non-owning and must outlive the registry entry, so use string
    // literals or static storage. No-op if the type or field isn't registered.
    static void SetFieldTooltip(ComponentTypeId typeId, std::string_view fieldName,
                                std::string_view tooltip);

    // Bind the editor's row label to a single reflected field, found by name. Non-owning,
    // like the tooltip. No-op if the type or field isn't registered.
    static void SetFieldLabel(ComponentTypeId typeId, std::string_view fieldName,
                              std::string_view label);

    // Bind a reflected enum field's value<->name table (found by name). The table is a non-owning
    // view over scanner-emitted constexpr storage that must outlive the registry. No-op if the type
    // or field isn't registered. Must run AFTER Register (GE_REFLECT_ENUM_FIELD is emitted after the
    // component block). Lets the scene serializer write/read the enumerator name and the inspector
    // show a dropdown, without C++ enum-name reflection.
    static void SetFieldEnum(ComponentTypeId typeId, std::string_view fieldName,
                             std::span<const EnumNameValue> enumNames);

    // Logs that a field gets no value<->name table, because its type is not the enum `enumName` that the build-time
    // scanner found for it. The scene serializer and the inspector then use its number. Must run AFTER Register.
    static void ReportFieldEnumMismatch(ComponentTypeId typeId, std::string_view fieldName, std::string_view enumName);

    // Canonical type name (e.g. "GameEngine::Components::MeshRenderer"), or empty if
    // unregistered / registered without a name. The text lives until the program ends, also
    // when the image of the module that registered it is gone.
    static std::string_view GetCanonicalName(ComponentTypeId typeId);

    // Resolve a reflected component by name: matches a registered canonical name
    // exactly, or by its simple (unqualified) suffix (e.g. "Camera" matches
    // "GameEngine::Components::Camera"). Returns 0 if no match. Lets type-erased
    // callers (editor/scripting/MCP) find a component type from a plain name.
    static ComponentTypeId FindByName(std::string_view name);

    // Every type that is registered with a canonical name, in no order. A caller that keeps an index of the names
    // makes it again when GetNamesRevision returns another number.
    static std::vector<ComponentTypeId> GetNamedTypes();

    // A type that a module no longer has stays registered until the program ends: a later load of the module is in the
    // Loads of its other types only.
    static FieldTableLoads GetLoads(ComponentTypeId typeId);

    // Another number after each registration, purge, SetComponentDoNotSerialize and SetComponentHeldByOthers.
    static std::uint64_t GetNamesRevision();

    // The reflected field of `typeId` named `fieldName`, matched case-insensitively (the
    // scene loader lowercases keys; editor and MCP callers type them). Null when the
    // component has no field table or no such field.
    static const FieldInfo* FindField(ComponentTypeId typeId, std::string_view fieldName);

    // True if the component type has a registered field table.
    static bool Has(ComponentTypeId typeId);

    // Test seam: drop the type's field table (pairs with
    // ComponentRegistry::UnregisterComponentForTests to simulate a removed
    // package's types being absent in a fresh session).
    static void UnregisterForTests(ComponentTypeId typeId);

    // C12 module purge / unload quiesce ledger (see ECS/ModuleRegistration.h).
    // The default Register path keeps NON-OWNING views into the registrant's
    // constexpr field tables (module rdata), so a module's entries must be
    // purged before its image unmaps, and an entry still stamped with an older
    // generation blocks that image's unload.
    static std::size_t PurgeModuleFieldTables(std::string_view moduleId, std::uint64_t generation);
    static std::size_t CountSupersededModuleFieldTables(std::string_view moduleId,
                                                        std::uint64_t currentGeneration);

    // Mark a reflected component as non-serializable: scene save/load skips it entirely (it is
    // runtime/derived state — a live GPU handle, a computed world matrix — rebuilt at runtime, not
    // authored). Emitted by the build-time scanner for components carrying a "// [DoNotSerialize]"
    // marker. Must run AFTER the type's Register. No-op if the type isn't registered.
    static void SetComponentDoNotSerialize(ComponentTypeId typeId);

    // True if the component was marked non-serializable (default false).
    static bool IsComponentDoNotSerialize(ComponentTypeId typeId);

    // Mark a reflected component as editor-only: it saves and loads in the editor like any
    // component, and a game export strips its lines from every staged scene (the entity stays;
    // SceneExportStrip.h). Emitted by the build-time scanner for components carrying a
    // "// @ge-editor-only" marker. Must run AFTER the type's Register. No-op if the type isn't
    // registered.
    static void SetComponentEditorOnly(ComponentTypeId typeId);

    // True if the component was marked editor-only (default false).
    static bool IsComponentEditorOnly(ComponentTypeId typeId);

    // Mark a reflected structure as a part of other components: a field of a component holds it, and no entity adds it
    // on its own. Emitted by the build-time scanner. Must run AFTER the type's Register. No-op if the type isn't
    // registered.
    static void SetComponentHeldByOthers(ComponentTypeId typeId);

    // True if the structure was marked as a part of other components (default false).
    static bool IsComponentHeldByOthers(ComponentTypeId typeId);

    // Mark a reflected component as one a script may not write: engine-owned (a struct-level
    // "// @ge-readonly") or engine-internal ("// @ge-engine-internal"). `writer` names the system that
    // writes it, for the refusal; it must outlive the registry (the scanner passes a string literal).
    // Must run AFTER the type's Register. No-op if the type isn't registered.
    static void SetComponentScriptWrite(ComponentTypeId typeId, ScriptWrite access, std::string_view writer);

    // The script-write rule of a component in one lookup (World::SetComponentBytesFromScriptImmediate,
    // the scripting ABI). An unregistered type is Allowed with no ranges; a tag has no ranges.
    static ScriptWriteRule GetScriptWriteRule(ComponentTypeId typeId);

    /// Resolve a C array of a registered struct (FieldInfo::ElementStruct) into its element
    /// field table, stride and element count. False when the field names no struct, the struct
    /// has no field table or default bytes, or the field size is not a positive multiple of the stride.
    static bool ResolveStructArray(const FieldInfo& field, StructArrayLayout& out);

    /// Appends each EntityHandle that a component of `typeId` holds in its fields, also in the elements of an array of
    /// structs. A clone, a copy and a clear of entity references follow these fields and no other bytes.
    static void AppendEntityFields(ComponentTypeId typeId, std::vector<EntityFieldRun>& out);
};

/// Main thread only; true when two captures of `typeId` carry the same values: compares each reflected
/// field for native reflected components, and every byte for unreflected components and blob (script)
/// components whose field tables cover only public plain fields.
bool ComponentFieldBytesEqual(ComponentTypeId typeId, std::span<const std::uint8_t> before,
                              std::span<const std::uint8_t> after);

} // namespace ECS
} // namespace GameEngine
