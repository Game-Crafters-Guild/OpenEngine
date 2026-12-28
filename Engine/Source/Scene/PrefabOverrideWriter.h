#pragma once

// Writes a prefab instance as the scene saver saves it: its [prefab] section and its override lines
// (the lines that differ from its prefab, found against the prefab placed once per save, and the
// recorded fields). Private to the scene IO sources.

#include "Components/HierarchyQueries.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/PrefabPlacement.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/StringHash.h"
#include "Types/Types.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::Scene
{

class ISceneComponentSchema;
class SavedComponentSchemas;

// The prefabs a save compares its instances with, each placed once into a world of its own the save
// owns, with its entities by address.
struct PrefabTemplates
{
    struct Template
    {
        PlacedPrefab placed;
        FlatMap<std::string, ECS::EntityHandle> byAddress;
        std::vector<PrefabTemplate::DisplacedPart> displacedParts;
    };

    explicit PrefabTemplates(const SceneWriteOptions& saveOptions)
    {
        loadOptions.Read.AssetResolver = saveOptions.assetResolver;
        loadOptions.Read.AssetRootOverride = saveOptions.assetRootOverride;
    }

    SceneLoadOptions loadOptions;
    std::unique_ptr<ECS::World> world;
    std::unique_ptr<PrefabPlacement> placement;
    FlatMap<std::string, std::unique_ptr<Template>> byPath;
    // The lines of the template components whose lines follow their bytes, written once in a save.
    FastHashMap<ECS::EntityHandle, FlatMap<ECS::ComponentTypeId, std::vector<std::string>>, ECS::EntityHandleHash>
        linesByEntity;
    // The bytes of the two components that a member compares, reused across the save.
    std::vector<std::uint8_t> instanceBytes;
    std::vector<std::uint8_t> templateBytes;
};

// A prefab instance the scene places, as the saver writes it: its root, its members by address in
// save order, and the template they are compared with. An instance whose prefab did not load has no template and the
// root alone (LostPrefab.h).
struct SavedPrefabInstance
{
    ECS::EntityHandle h{};
    std::string id;         // the root's scene identity: the instance id
    std::string sourcePath; // the prefab's path, from the asset database, or of the file for a prefab that did not load
    std::string sourceGuid;
    std::string parentId;   // the parent's scene identity, if any
    const PrefabTemplates::Template* templ = nullptr;
    std::vector<std::pair<std::string, ECS::EntityHandle>> members; // the root first, at ""
    FlatSet<std::string> addresses;
};

// The ids that a save gives to no other object.
struct TakenIds
{
    explicit TakenIds(const FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash>& tagByEntity);

    FastHashSet<std::string, StringHash, std::equal_to<>> OfObjects;
    // Those of ReserveKeptIds, from the first new id on. They stand apart because OfObjects answers whether an object has
    // an id.
    std::optional<FastHashSet<std::string, StringHash, std::equal_to<>>> OfKeptLines;
};

// Gives `h` a scene-level id in `tagByEntity`, from its name, when its tag there cannot be one.
void AssignSceneLevelIdIfNeeded(const ECS::World& world, ECS::EntityHandle h,
                                FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash>& tagByEntity,
                                TakenIds& taken);

// Sorts the scene's entities into prefab instances and the rest. The tag of a member in `tagByEntity` becomes the one
// that its path gives. False, with `error` set, when an instance cannot be saved.
bool CollectPrefabInstances(const ECS::World& world, const std::vector<ECS::EntityHandle>& entities,
                            const SceneWriteOptions& options, const SceneWriteContext& saveCtx,
                            const std::filesystem::path& sceneFilePath,
                            FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash>& tagByEntity,
                            FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash>& excluded, PrefabTemplates& templates,
                            std::vector<SavedPrefabInstance>& instances, SceneIOError& error);

// One component of an entity as the scene saver writes it: its file token and its lines.
struct ComponentText
{
    std::string token;
    std::string key; // the token lowercased
    std::vector<std::string> lines;
    const ISceneComponentSchema* schema = nullptr; // null for a component that no loaded module registers
    ECS::ComponentTypeId type = 0;
    // The entities that the lines name, by id, for a component that the entity only keeps the lines of
    // (ECS::PreservedComponent::NamedEntities). The lines of other components follow the tags of the context.
    std::vector<std::pair<std::string, ECS::EntityHandle>> namedEntities;
};

// The line that a load reads the switch of the component `token` from: "Token.enabled = true" or "= false".
std::string SwitchLine(std::string_view token, bool isOn);

// Whether the component of `text` is switched by its ComponentDisabled tag. No file has a line for one that is on,
// except the one of an instance whose prefab switches it off.
bool IsSwitchedByTag(const ComponentText& text);

// The lines the scene saver writes for `entity`, grouped by component. With WriteEveryField, a component that is on has
// its switch line too, so a comparison finds the switch on both sides.
void CollectComponentText(ECS::World& world, ECS::EntityHandle entity, const SceneWriteContext& context,
                          SavedComponentSchemas& schemas, std::vector<ComponentText>& out);

// An entity whose lines a comparison of an instance with its prefab collects.
struct ComparedEntity
{
    ECS::World& World;
    ECS::EntityHandle Entity;
    const SceneWriteContext& Context;
};

// Each component of `candidates` that a kept component with the lowercase name `name` can mean, without the ones that
// `texts`, the entity that keeps it, has too.
std::vector<const ComponentText*> FindMeant(std::string_view name, std::span<const ComponentText> candidates,
                                            std::span<const ComponentText> texts);

// The lines of an instance entity and of its prefab entity, for a comparison by component. Each file has its own name
// for a component: a file from before a second Health came says "Health" where the instance says "Combat::Health", and
// the prefab then keeps the lines. Both texts have one name for one component. `known` is as in NameKeptComponents.
void CollectComparedText(const ComparedEntity& instance, const ComparedEntity& prefab,
                         std::span<const ComponentText> known, SavedComponentSchemas& schemas,
                         std::vector<ComponentText>& instanceText, std::vector<ComponentText>& templateText);

// Gives each kept component of `texts`, the text of the prefab entity `entity`, the name and the lines of the component
// that it means: the only one of `known`, the entity in another generation of the prefab, that its name can mean, else
// the only one of `instance`. A name that can mean several of `instance` is none of them, and its text goes. Lines that
// `known` keeps under the name too are the same lines, so no component that `known` has beside them is theirs.
void NameKeptComponents(ECS::World& world, ECS::EntityHandle entity, const SceneWriteContext& context,
                        SavedComponentSchemas& schemas, std::span<const ComponentText> known,
                        std::span<const ComponentText> instance, std::vector<ComponentText>& texts);

// The override lines of the entity at `address` ("" for the root): each line that differs from the template's
// or whose key `recorded` holds, "+address/Component" with `added`'s lines, and "-address/Component". Both texts
// hold every field (WriteEveryField), so a cleared field differs; a member's HierarchyOrder is never written. The
// switch of a component that is on is written only where the template switches it off.
void WriteEntityOverrides(std::string_view address, const std::vector<ComponentText>& instance,
                          const std::vector<ComponentText>& added, const std::vector<ComponentText>& templateText,
                          std::span<const std::string> recorded, std::string& out);

// True for a component of an instance's root that places it in the scene: never an override.
bool IsPlacementComponent(std::string_view key);

// The outermost prefab instance root at or above `entity`, or the invalid handle. Defined in PrefabOverrideEdits.cpp.
ECS::EntityHandle FindOutermostRoot(const ECS::World& world, ECS::EntityHandle entity);

// The nearest prefab instance root above `entity`, or the invalid handle. Defined in PrefabOverrideEdits.cpp.
ECS::EntityHandle FindEnclosingInstance(const ECS::World& world, ECS::EntityHandle entity);

// The entities of a prefab instance, each with its entity in one generation of the prefab.
struct PrefabInstanceMembers
{
    std::vector<PrefabInstanceEntity> Entities; // the root first, a parent before its children, with no override yet
    // For each of Entities: its address under the root, and its entity in the generation. Empty and invalid for an
    // entity that the instance added; the root's address is empty.
    std::vector<std::string> Addresses;
    std::vector<ECS::EntityHandle> TemplateEntities;
    // The scene ids that a text of the instance and a text of the generation name their entities by. A member that the
    // instance does not have has an empty one.
    FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> InstanceTags;
    FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> TemplateTags;
};

// Pairs the entities of the instance at `root` with those of the generation `prefab`. Reads the hierarchy and the scene
// ids only. Empty when the root has no scene id.
PrefabInstanceMembers FindPrefabInstanceMembers(ECS::World& world, ECS::EntityHandle root, const PrefabTemplate& prefab,
                                                Components::ParentRelationIndex& parentIndex);

// DescribePrefabInstance against the generation `prefab` of the instance's prefab. `outAddresses[i]` is the
// address of `out[i]` under the root: empty for the root and for an entity that the instance added.
void DescribePrefabInstanceAgainst(ECS::World& world, ECS::EntityHandle root, PrefabLibrary& library,
                                   const PrefabTemplate& prefab, Components::ParentRelationIndex& parentIndex,
                                   std::vector<PrefabInstanceEntity>& out, std::vector<std::string>& outAddresses);

// The roots of the instances in `world` that show an old generation of their prefab and are no part of another instance.
// Defined in PrefabOverrideEdits.cpp.
std::vector<ECS::EntityHandle> FindInstancesToChange(ECS::World& world, const PrefabLibrary& library,
                                                    Components::ParentRelationIndex& parentIndex);

// Gives each of `instances` that is an instance of `after` the change from `before` to `after`: fields, components,
// gained children and lost children. Returns true when an instance changed. Defined in PrefabOverrideEdits.cpp.
bool PropagatePrefabGeneration(ECS::World& world, PrefabLibrary& library, std::span<const ECS::EntityHandle> instances,
                               const PrefabTemplate& before, const PrefabTemplate& after,
                               Components::ParentRelationIndex& parentIndex);

// Writes the body of one instance's [prefab] section.
void WritePrefabInstanceBody(ECS::World& world, const SavedPrefabInstance& instance,
                             PrefabTemplates& templates, const SceneWriteContext& saveCtx,
                             SavedComponentSchemas& schemas, std::string& out);

} // namespace GameEngine::Scene
