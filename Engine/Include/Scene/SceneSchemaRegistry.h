#pragma once

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "ECS/Entity.h"
#include "Scene/SceneIOContext.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{

// A component schema teaches the scene system how to:
// - serialize a component into "Component.property = value" lines
// - apply parsed properties to an entity during load
// - remove the component for a prefab instance's "-Component" override
class ISceneComponentSchema
{
  public:
    virtual ~ISceneComponentSchema() = default;

    // The canonical schema name used in files (e.g. "Transform", "Name").
    virtual std::string_view GetComponentName() const = 0;

    // The component type that this schema reads and writes. Each schema states it, because two components can share the
    // name in a file. For a component Health, write:
    //     ECS::ComponentTypeId GetOwnedComponentType() const override { return ECS::GetComponentTypeId<Health>(); }
    // The registry gives the type no second schema: no save writes it under its own name when the schema has another.
    virtual ECS::ComponentTypeId GetOwnedComponentType() const = 0;

    // The component types beside the schema's own that make Serialize write lines for an entity without the schema's
    // component, for example a loaded state that waits until the engine can use it. Empty by default.
    virtual std::span<const ECS::ComponentTypeId> GetOtherSourceTypes() const { return {}; }

    // Append 0+ lines (without trailing '\n') for this component if present on entity. A save calls it only for an
    // entity that holds the schema's component (GetOwnedComponentType) or a type of GetOtherSourceTypes: lines that the
    // schema gives for any other entity are in no file. The save context holds the asset resolver and asset root that
    // helpers like FormatAssetReferenceForSave need; a call that writes no scene file, such as a debug-port read,
    // passes SceneWriteContext::WithoutWorld().
    virtual void Serialize(const ECS::World& world,
                           ECS::EntityHandle entity,
                           const SceneWriteContext& ctx,
                           std::vector<std::string>& outLines) const = 0;

    // Whether the entity holds this schema's component (GetOwnedComponentType) in a state that a save writes
    // (IsSavedState). A component with every field at its default value is present.
    bool IsPresent(const ECS::World& world, ECS::EntityHandle entity) const;

    // Whether a save writes the component that the entity holds; true by default. A schema returns false for a state
    // that it leaves out of a file on purpose: an empty Name, a component that only a running game makes. For a schema
    // that names an asset, see EnumerateAssetReferences.
    virtual bool IsSavedState(const ECS::World& world, ECS::EntityHandle entity) const
    {
        (void)world;
        (void)entity;
        return true;
    }

    // True when Serialize reads only the component's bytes and the asset services of its context, so equal bytes
    // write equal lines and a prefab save skips a component whose bytes equal its prefab's. Return false when Serialize
    // writes an entity reference, or reads another component or a store that the engine keeps for each entity.
    virtual bool LinesFollowComponentBytes() const { return true; }

    // Whether a store beside the component holds some of the values that Serialize writes (the points of a spline, the
    // notes of a mark-up). A write to such a value leaves the component's bytes as they are, so a save compares the
    // text of the field to learn whether a write replaced a kept line (ECS::PreservedField). False by default.
    virtual bool KeepsValuesInStore() const { return false; }

    // Whether the settings that a user saves from `entity` hold the value of `property` (lower case). False for a value
    // that is no choice of the user, and a restore then leaves the field as it is: a file that the editor writes for
    // this entity alone (the sculpt of a planet, the samples of a zone, the baked tiles of a navigation surface), or a
    // file that the next save still has to make. True by default.
    virtual bool IsSavedInSettings(const ECS::World& world, ECS::EntityHandle entity, std::string_view property) const
    {
        (void)world;
        (void)entity;
        (void)property;
        return true;
    }

    // Apply a single property assignment to an entity.
    // Returns false if the value is invalid.
    // The load context exposes [resource]/[embed] tables and the asset
    // resolver needed by helpers like TryResolveAssetReference; pass an
    // empty SceneReadContext when calling outside ReadSceneInto (e.g.
    // tools that clear an asset slot via the integer-zero sentinel).
    virtual bool ApplyProperty(ECS::World& world,
                               ECS::EntityHandle entity,
                               const SceneReadContext& ctx,
                               std::string_view property,
                               std::string_view value,
                               std::string* outError) const = 0;

    // Apply a whole component's property assignments in one call. Lets a schema create the
    // component and capture/apply its bytes once for the group rather than per property.
    // Semantics match calling ApplyProperty for each pair in order: skips (transient, no
    // serializer) keep going and the call still succeeds. A field name the component does not have
    // is skipped and put in ctx.UnknownFields (ReportUnknownField; the reflected schema does the
    // same), the loader records it, and the call still succeeds; a malformed value
    // returns false with the same error string ApplyProperty would set. On failure,
    // `*outFailedIndex` (when non-null) receives the index of the offending pair, so the
    // caller can report its source line and apply the block again without that pair
    // (ApplyAcceptedLines). The default impl loops ApplyProperty, so schemas
    // that do not override this behave identically.
    //
    // Two sanctioned divergences, each seen only by the group. ApplyProperty may refuse each half of a value split
    // across properties (Animator's model/index pair): only the group applies it. The group refuses a block
    // that holds a line of FindLinesRefusedByKey before it reads a value, and names the first such line.
    virtual bool ApplyProperties(ECS::World& world,
                                 ECS::EntityHandle entity,
                                 const SceneReadContext& ctx,
                                 std::span<const std::pair<std::string_view, std::string_view>> props,
                                 std::string* outError,
                                 std::size_t* outFailedIndex) const
    {
        for (std::size_t i = 0; i < props.size(); ++i)
        {
            if (!ApplyProperty(world, entity, ctx, props[i].first, props[i].second, outError))
            {
                if (outFailedIndex)
                    *outFailedIndex = i;
                return false;
            }
        }
        return true;
    }

    // The indices in `props` of the lines that the group refuses beside the others, from the keys only, with the fix in
    // `outError`; none by default. Transform: the rotation and scale lines when the first rotation, scale or basis key
    // is basis, else the basis lines. A load drops each such line with a row and applies the other lines as a block.
    virtual std::vector<std::size_t> FindLinesRefusedByKey(
        std::span<const std::pair<std::string_view, std::string_view>> props, std::string* outError) const
    {
        (void)props;
        (void)outError;
        return {};
    }

    // The fields that hold one value in two or more forms, of which a block holds one form (Transform: rotation and
    // scale, or basis). A prefab apply or revert of such a field, between two sides that hold different forms, writes
    // the whole form. Empty by default.
    virtual std::span<const std::string_view> GetFormFields() const { return {}; }

    // Whether `left` and `right`, two texts that Serialize wrote for `property` (lower case), are the same value. A
    // schema that computes a field from state that it shares with another field takes two texts that differ only by the
    // rounding of that computation as the same value, so that an edit of the other field is no edit of this one.
    virtual bool IsSameFieldValue(std::string_view property, std::string_view left, std::string_view right) const
    {
        (void)property;
        return left == right;
    }

    // Ensure the component exists on the entity using default values.
    // Used for a component with no field lines, such as a prefab instance's "+Component" override, and to keep a line
    // that the load could not apply when no other line added its component.
    virtual bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* outError) const
    {
        (void)world;
        (void)entity;
        if (outError)
            *outError = "AddDefault not supported for this component";
        return false;
    }

    // Removes this schema's component for a "-Component" line or a revert. Returns whether it is gone; false stops a scene
    // load. The default removes the component of GetOwnedComponentType.
    // Override it to release what the component owns, such as a spline.
    virtual bool Remove(ECS::World& world, ECS::EntityHandle entity) const;

    // Visit each external AssetReference held by this component. Used by tools
    // (missing-asset detection, dependency graph builders) that need to walk a
    // scene's asset references without round-tripping through Serialize text.
    // Default impl is empty — schemas that hold no asset references can ignore
    // this. Schemas that do should call `visitor` once per asset slot, passing
    // the GUID, the asset type, the authored path (may be empty), and the
    // property name as ApplyProperty takes it (e.g. "material", "hdri"). SceneIO
    // lowers a name before ApplyProperty, so a schema that compares names exactly
    // gives the name in lower case. ApplyProperty with that name and the value
    // "0" clears the slot.
    // A tool keeps what this and IsSavedState gave until one of these changes: the component of GetOwnedComponentType,
    // a component of GetOtherSourceTypes, the asset that a GUID or a path names, an import setting
    // (AssetRegistry::GetMetaValueChangeCount), or the clip that ClipStore holds for a GUID. So a schema that names an
    // asset reads nothing else in the two: not the dependencies or the content of an asset, not another entity, not
    // data of its module. To read a second component, name it in GetOtherSourceTypes: a tool and a save then also ask
    // for an entity that has only that component.
    using AssetRefVisitor = std::function<void(const GUID& guid,
                                               AssetType type,
                                               std::string_view authoredPath,
                                               std::string_view propertyName)>;
    virtual void EnumerateAssetReferences(const ECS::World& world,
                                          ECS::EntityHandle entity,
                                          const AssetRefVisitor& visitor) const
    {
        (void)world;
        (void)entity;
        (void)visitor;
    }
};

// A line that a component did not take: its index in the block, and the reason.
struct RefusedLine
{
    std::size_t Index = 0;
    std::string Error;
};

// Applies `lines` as one block without the lines that `schema` refuses, and returns the refused ones in the order of the
// block. A value that several lines give (the model and the index of an embedded clip) stays whole, which a call of
// ApplyProperty for each line does not do. The reports in `ctx` (UnknownFields, UnknownEntityIds) are those of the block
// that applied.
std::vector<RefusedLine> ApplyAcceptedLines(const ISceneComponentSchema& schema, ECS::World& world,
                                            ECS::EntityHandle entity, const SceneReadContext& ctx,
                                            std::span<const std::pair<std::string_view, std::string_view>> lines);

// Splits a saved line "<Component>.<key> = <value>"; the views point into `line`. False for a line of
// another component, and for a line without a key or " = ".
bool SplitComponentLine(std::string_view line, std::string_view component, std::string_view& outKey,
                        std::string_view& outValue);

// The one message for an authored property name a component has no field for, with its fix:
// "<component> has no field named '<field>': delete the line or correct the spelling". The scene
// load report, the editor's property apply and every schema refusal give this text.
std::string UnknownFieldMessage(std::string_view component, std::string_view field);

// " (did you mean '<field>'?)" for the reflected field of `typeId` whose name is nearest to `name`, or
// "" when no field is near. The load report row and the editor's notice of a kept line append it.
std::string NearestFieldSuffix(ECS::ComponentTypeId typeId, std::string_view name);

// Copies every byte of the stored component into out, padding too; leaves out as it is when none is stored.
// A field-wise copy (an assignment, or a copy returned by value) can skip the tail padding, so a schema
// apply fills its component here, and an apply that changes no field writes back the same bytes.
template <typename T>
void CopyStoredComponent(T& out, const T* stored)
{
    static_assert(std::is_trivially_copyable_v<T>, "A stored component is copied as bytes.");
    if (stored != nullptr)
        std::memcpy(&out, stored, sizeof(T));
}

// What a hand-written schema's ApplyProperty does with a property name its component has no field
// for. In a scene load (ctx.UnknownFields set) it puts the name in ctx.UnknownFields and returns
// true, so the loader records the line in the load report and applies the rest of the block.
// Outside a load it sets *outError to UnknownFieldMessage and returns false.
bool ReportUnknownField(const SceneReadContext& ctx, std::string_view component, std::string_view field,
                        std::string* outError);

// Global registry of component schemas (module-extensible).
class SceneSchemaRegistry
{
  public:
    // Refuses, with an error in the log, a schema that states no component type (0), and a schema of a module with the
    // name of an engine schema that states another component.
    static void Register(std::unique_ptr<ISceneComponentSchema> schema);

    // The schema of the component that `componentName` names in a scene file, in any letter case: a hand-written
    // schema, else the synthesized reflection schema of a reflected component. A short name ("Health") names the
    // component of the engine, else the only one of the game; a full name ("Combat::Health") names only its own
    // component. Null when the name names no component that a scene saves, when it is not clear (DescribeUnclearName),
    // and for the reflected name of a type that a hand-written schema has under another name.
    static const ISceneComponentSchema* Find(std::string_view componentName);

    // Find for a line that changes or removes a component that `entity` has. A short name that several components of
    // the game have then names the one that the entity has, when it has only one of them. Null when the entity keeps
    // lines under that name: the line is for these.
    static const ISceneComponentSchema* FindOnEntity(const ECS::World& world, ECS::EntityHandle entity,
                                                     std::string_view componentName);

    // Whether `componentName` in a file can mean the component `typeId`: it is the only one with that name, or one of
    // several with that short name. Two names in files are of one component when both can mean it. An entity that has
    // the component itself means another one by a short name that is not clear.
    static bool CanMean(std::string_view componentName, ECS::ComponentTypeId typeId);

    // Why the short name `componentName` names no component, when two or more components of the game have it: "the game
    // has 'Combat::Health' and 'Vehicles::Health'". Empty for any other name. The caller adds the fix that fits: the
    // full name in the file or in the request, or another name for one component.
    static std::string DescribeUnclearName(std::string_view componentName);

    // The full name of a reflected component, "Combat::Health", which Find reads whatever other components have its
    // short name. Empty when `typeId` has no field table.
    static std::string FullComponentName(ECS::ComponentTypeId typeId);

    // Each name in a file that can mean only components that `isWanted` accepts, in lower case.
    static std::vector<std::string> NamesOfComponents(bool (*isWanted)(ECS::ComponentTypeId));

    // True when a hand-written schema is registered under `componentName`; never synthesizes a
    // reflection schema. Registration guards use this so a reflected type's fallback can never
    // stand in for the built-in schema about to be registered.
    static bool HasRegistered(std::string_view componentName);

    // The hand-written schema that states `typeId` as its component (GetOwnedComponentType), or null when none does.
    // When two schemas state it, this is the one that registered last.
    static const ISceneComponentSchema* FindForComponentType(ECS::ComponentTypeId typeId);

    // The schema of `typeId`: its hand-written schema, else its reflection schema. Null when nothing saves the type.
    // Use it in place of Find where the type is known: two types can share a short name.
    static const ISceneComponentSchema* SchemaForComponentType(ECS::ComponentTypeId typeId);

    // The token under which a registered component type appears in a file: its hand-written
    // schema's, else its reflection fallback's. Empty when nothing saves the type. The token of a component of a game
    // can change when another module loads: "Health" becomes "Combat::Health" when a second Health registers.
    static std::string_view SchemaTokenForComponentType(ECS::ComponentTypeId typeId);

    // The name of a component type in a message: its token, else its registered name, also while its module is not
    // loaded. Empty for a type that no module registered.
    static std::string_view ComponentNameForMessages(ECS::ComponentTypeId typeId);

    static std::vector<const ISceneComponentSchema*> GetAllSorted();

    // Another number after each registration or removal of a schema, as at a module load, and after each change that
    // ComponentFieldRegistry::GetNamesRevision counts. A reader that keeps what the schemas gave it compares it.
    // Main thread.
    static std::uint64_t GetVersion();

    // Every component type that a scene saves, each once: the types of the hand-written
    // schemas and every reflected type that saves through its reflection schema, C# components included.
    static std::vector<ECS::ComponentTypeId> GetSavedComponentTypes();

    // Save-side reflection fallback: the synthesized reflection schema of `typeId`. Null when the type is not
    // reflected or is marked DoNotSerialize, when a hand-written schema states it (FindForComponentType), and when
    // another component has its full name. The scene save calls this for each component, after the hand-written
    // schemas.
    static const ISceneComponentSchema* ReflectionSchemaForUnhandledType(ECS::ComponentTypeId typeId);

    // C12 module purge / unload quiesce ledger (see ECS/ModuleRegistration.h).
    // Hand-written schema objects live in the registering module's image: purge
    // drops every schema stamped with exactly {moduleId, generation} before that
    // image unmaps; a schema still stamped with an older generation blocks the
    // superseded image's unload.
    static std::size_t PurgeModuleSchemas(std::string_view moduleId, std::uint64_t generation);
    static std::size_t CountSupersededModuleSchemas(std::string_view moduleId,
                                                    std::uint64_t currentGeneration);
};

// Register the built-in scene component schemas (Transform, Camera, MeshRenderer, Physics, etc.).
// This is their only registration; EngineCore::Initialize calls it, so every lookup after engine
// initialization finds them. Safe to call multiple times (idempotent).
void RegisterBuiltInSceneSchemas();

// Register the built-in schemas and, once, the schemas of the engine plugins registered so far.
// Call before loading or saving a scene. Safe to call multiple times (idempotent).
void EnsureBuiltInSchemasRegistered();

// Convenience auto-registrar for static initialization in modules.
template <typename TSchema>
struct SceneSchemaAutoRegistrar
{
    SceneSchemaAutoRegistrar()
    {
        SceneSchemaRegistry::Register(std::make_unique<TSchema>());
    }
};

#define GE_REGISTER_SCENE_SCHEMA(SchemaType) \
    namespace { [[maybe_unused]] static ::GameEngine::Scene::SceneSchemaAutoRegistrar<SchemaType> SchemaType##_scene_schema_registrar; }

} // namespace GameEngine::Scene

