#include "Scene/PrefabAuthoring.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/SceneLostPrefab.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneSubsceneInstance.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ClonePlan.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/EntityRemap.h"
#include "ECS/Query.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Events/Event.h"
#include "Logger/Logger.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/EngineSceneLoadOptions.h"
#include "Scene/InstancePlaces.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/PrefabOverrideRecords.h"
#include "Scene/PrefabOverrideWriter.h"
#include "Scene/PrefabPlacement.h"
#include "Scene/ReplacedPrefabFile.h"
#include "Scene/SavedSections.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scripting/AbiMainThread.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"
#include "Types/StringHash.h"
#include "Types/Types.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::Scene
{

namespace
{

// One entity of the subtree that becomes the prefab.
struct SubtreeEntity
{
    ECS::EntityHandle Handle;
    // The scene identity the entity has in the prefab file: its id, or for a member of an
    // instance inside the subtree, its path under that instance's id.
    std::string FilePath;
    // The entity's address under the prefab's root; the root's is empty.
    std::string Address;
};

// The children of each entity of a world, disabled branches included.
using ChildrenByParent = FastHashMap<ECS::EntityHandle, std::vector<ECS::EntityHandle>, ECS::EntityHandleHash>;

// What ReidentifySubtrees does with the entities of a subtree.
enum class Reidentify
{
    Unpack,
    UnpackCompletely,
    Copy,
};

// A subscene that is copied with its root. The copy is one more subscene of the same file.
struct CopiedSubscene
{
    std::string Id;
    std::string CopyId;
};

constexpr std::size_t kNoSubscene = static_cast<std::size_t>(-1);

// An entity of the subtree that ReidentifySubtrees walks: the id of the instance it is a member of in
// the new state, and its place in that instance. Both are empty when it is a member of none.
struct ReidentifiedEntity
{
    std::string InstanceId;
    std::optional<InstancePlace> Place;
    std::size_t Subscene = kNoSubscene; // the copied subscene that it is in or under
};

} // namespace

// The display name of `entity` for a message: its Name, or its scene identity.
static std::string DisplayNameOf(const ECS::World& world, ECS::EntityHandle entity)
{
    if (const auto* name = world.GetComponent<Components::Name>(entity); name && !name->View().empty())
        return std::string(name->View());
    if (const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity))
        return std::string(tag->View());
    return "the entity";
}

// The prefab of the instance at `root`, or null when it is not loaded.
static const PrefabTemplate* FindLoadedPrefab(const ECS::World& world, ECS::EntityHandle root)
{
    const PrefabLibrary* library = EngineCore::GetInstance().TryGetPrefabLibrary();
    const auto* marker = world.GetComponent<Components::PrefabInstance>(root);
    return library && marker ? library->FindByGuid(marker->Source) : nullptr;
}

static ChildrenByParent CollectChildrenByParent(ECS::World& world)
{
    ChildrenByParent childrenOf;
    world.Query<ECS::Read<Components::Parent>>().IncludeDisabled().Each(
        [&childrenOf](ECS::EntityHandle child, const Components::Parent& parent)
        {
            if (parent.Entity.IsValid())
                childrenOf[parent.Entity].push_back(child);
        });
    return childrenOf;
}

// The subtree under `root`, parents before children, RuntimeOnlyEntity branches left out, with the
// file path and the address of each entity. A part of an instance inside the subtree keeps its address there, so the
// file places that instance and the entity stays its part. Any other entity gets an id that nothing in the file has.
static std::vector<SubtreeEntity> CollectSubtree(ECS::World& world, ECS::EntityHandle root)
{
    const ChildrenByParent childrenOf = CollectChildrenByParent(world);
    InstancePlaces instances(world);
    std::vector<SubtreeEntity> subtree;
    std::vector<std::optional<InstancePlace>> places; // in the instance inside the subtree that each one is a part of
    subtree.push_back({root, std::string(kPrefabRootId), {}});
    places.push_back(std::nullopt);
    FastHashSet<std::string, StringHash, std::equal_to<>> usedIds;
    usedIds.emplace(kPrefabRootId);
    for (std::size_t index = 0; index < subtree.size(); ++index)
    {
        const auto children = childrenOf.find(subtree[index].Handle);
        if (children == childrenOf.end())
            continue;
        if (!places[index] && index != 0 && world.GetComponent<Components::PrefabInstance>(subtree[index].Handle))
        {
            const PrefabTemplate* prefab = FindLoadedPrefab(world, subtree[index].Handle);
            places[index] = instances.StartAt(subtree[index].Handle, prefab);
            // With the id of a part, an object beside that part gets the same address.
            if (prefab)
            {
                for (const std::string& address : prefab->Addresses)
                    usedIds.emplace(LastIdOf(address));
            }
        }
        const std::optional<InstancePlace> parent = places[index];
        for (const ECS::EntityHandle child : children->second)
        {
            if (world.GetComponent<Components::RuntimeOnlyEntity>(child))
                continue;
            const auto* tag = world.GetComponent<Components::SceneEntityTag>(child);
            std::optional<InstancePlace> place;
            if (parent && tag)
                place = instances.PlaceUnder(*parent, tag->View());
            if (place && !place->IsPart)
                place.reset();
            SubtreeEntity entity{child, {}, {}};
            std::string segment;
            if (place)
            {
                // The address below the parent: more than one id for a part whose own parent is lost.
                segment = place->Address.substr(parent->Address.empty() ? 0 : parent->Address.size() + 1);
                entity.FilePath = JoinPath(subtree[index].FilePath, segment);
            }
            else
            {
                const auto* name = world.GetComponent<Components::Name>(child);
                std::string preferred = SlugifyDisplayNameForSceneEntityId(name ? name->View() : std::string_view{});
                if (preferred.empty() && tag)
                    preferred = SlugifyDisplayNameForSceneEntityId(LastIdOf(tag->View()));
                segment = AllocateUniqueSceneEntityId(preferred, usedIds);
                entity.FilePath = segment;
            }
            entity.Address = JoinPath(subtree[index].Address, segment);
            subtree.push_back(std::move(entity));
            places.push_back(std::move(place));
        }
    }
    return subtree;
}

// Drops each kept link of `entity` whose id named no object of the scene: another file can give the id to an object.
static void DropLinksToNoObject(ECS::World& world, ECS::EntityHandle entity)
{
    ECS::UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    const auto kept = store.FieldMap().find(entity);
    if (kept == store.FieldMap().end())
        return;
    std::erase_if(kept->second, NamesNoObject);
    if (kept->second.empty())
        store.FieldMap().erase(kept);
}

// Writes the prefab file of `subtree`: a copy in a scratch world with the file's identities, the
// root without a parent and at the identity transform. Entity fields that leave the subtree are
// copied as the invalid handle, and a kept link that names no object is left out. A file at the path keeps
// its text until the new text is complete on the disk, and gives nothing to the new text. An exception
// leaves the function only while the file has its old text.
static bool WritePrefabFile(ECS::World& world, std::span<const SubtreeEntity> subtree,
                            const std::filesystem::path& prefabFile, ISceneAssetResolver& resolver,
                            std::string& outError)
{
    std::vector<ECS::EntityHandle> handles;
    handles.reserve(subtree.size());
    for (const SubtreeEntity& entity : subtree)
        handles.push_back(entity.Handle);
    ECS::ClonePlan plan;
    ECS::World scratch;
    ECS::EntityRemap remap;
    const ECS::CloneResult cloned =
        world.PlanClone(handles, plan) ? scratch.CreateBatchFromWorld(world, plan, remap) : ECS::CloneResult::StalePlan;
    if (cloned == ECS::CloneResult::NoMemory)
    {
        // The scratch world is new and has room, so the sentence names memory.
        outError = "Cannot create the prefab: " + scratch.DescribeCreateRefusal();
        return false;
    }
    if (cloned != ECS::CloneResult::Created)
    {
        outError = "Cannot create the prefab: an entity of the selection is no longer alive. Select it again.";
        return false;
    }
    TakeMissingAssetPaths(scratch, world);
    const std::span<const ECS::EntityHandle> copies = remap.GetTargets();
    for (std::size_t i = 0; i < copies.size(); ++i)
    {
        scratch.AddComponentImmediate(copies[i], Components::MakeSceneEntityTag(subtree[i].FilePath));
        DropLinksToNoObject(scratch, copies[i]);
    }
    scratch.RemoveComponentImmediate<Components::Parent>(copies.front());
    scratch.AddComponentImmediate(copies.front(), Components::Transform{});

    SceneWriteOptions options;
    options.writePrefabHeader = true;
    options.assetResolver = &resolver;
    std::string text;
    if (const SceneIOResult made =
            MakeSceneFileText(scratch, prefabFile, KeptSceneLines{}, options, SceneTextUse::File, text);
        !made)
    {
        outError = "Cannot write the prefab " + PathToNativeUtf8(prefabFile) + ": " + made.Error->message;
        return false;
    }
    std::string reason;
    if (!WriteTextFileAtomic(prefabFile, text, &reason))
    {
        outError = std::format("Cannot write the prefab {}: {}. Make sure that the file and its folder are writable and "
                               "that the disk has free space.",
                               PathToNativeUtf8(prefabFile), reason);
        return false;
    }
    return true;
}

// The resident template of `prefab`, built from its file through `options.Read.AssetResolver` when it is
// not resident. Null, with the cause in `outError`, when the file cannot be placed; when the project
// has no such prefab, `missingFix` follows the cause.
static const PrefabTemplate* ResolveForPlacement(PrefabLibrary& library, const GUID& prefab, const SceneLoadOptions& options,
                                                 std::string_view missingFix, std::string& outError)
{
    if (const PrefabTemplate* resident = library.FindByGuid(prefab))
        return resident;
    ISceneAssetResolver& resolver = *options.Read.AssetResolver;
    std::filesystem::path path;
    AssetType type = AssetType::Unknown;
    if (!resolver.TryGetPathAndType(resolver.ResolveGuid(prefab), path, type) || type != AssetType::Prefab)
    {
        outError = std::format("the project has no prefab asset {}. {}", prefab.ToString(), missingFix);
        return nullptr;
    }
    return BuildTemplateFromFile(library, path.lexically_normal(), prefab, options, outError);
}

ECS::EntityHandle PlacePrefab(ECS::World& world, const GUID& prefab, const Components::Transform& at,
                              ECS::EntityHandle parent)
{
    EngineCore& engine = EngineCore::GetInstance();
    PrefabLibrary* library = engine.TryGetPrefabLibrary();
    if (!library)
    {
        Logger::Log::Error("Scene::PlacePrefab needs an initialized engine: call EngineCore::Initialize first.");
        return {};
    }
    assert(ScriptingAbi::IsMainThreadOutsideJobFor(engine) &&
           "Scene::PlacePrefab runs on the main thread only, outside any job");
    AssetManagerSceneResolver resolver(engine.GetAssetManager(), engine.GetResolvedAssetRoot(),
                                       AssetManagerSceneResolver::UnknownFile::Register);
    SceneLoadOptions options;
    options.Read.AssetResolver = &resolver;
    std::string error;
    const PrefabTemplate* prefabTemplate =
        ResolveForPlacement(*library, prefab, options, "Place a .prefab file from the project.", error);
    if (!prefabTemplate)
    {
        Logger::Log::Error("Scene::PlacePrefab: {}", error);
        return {};
    }
    library->Hold(world, *prefabTemplate);

    thread_local ECS::EntityRemap remap;
    const ECS::EntityHandle root = SpawnTemplate(world, *library, *prefabTemplate, prefab, at, parent, remap);
    if (!root.IsValid())
        return {};
    TakeMissingAssetPaths(world, library->GetWorld());
    AssetMetadata metadata;
    const std::string stem = engine.GetAssetManager().GetRegistry().TryGetAssetMetadata(prefab, metadata)
                                 ? metadata.Name
                                 : PathToNativeUtf8(prefabTemplate->Path.stem());
    if (prefabTemplate->RootTakesFallbackName)
        world.AddComponentImmediate(root, Components::MakeName(stem));

    const auto* name = world.GetComponent<Components::Name>(root);
    std::string preferred = SlugifyDisplayNameForSceneEntityId(name ? name->View() : std::string_view(stem));
    FastHashSet<std::string, StringHash, std::equal_to<>> used = CollectSceneIdentities(world);
    const std::string instanceId = AllocateUniqueSceneEntityId(preferred, used);
    const std::span<const ECS::EntityHandle> targets = remap.GetTargets();
    for (std::size_t i = 0; i < targets.size(); ++i)
    {
        const std::string identity = JoinPath(instanceId, prefabTemplate->Addresses[i]);
        world.AddComponentImmediate(targets[i], Components::MakeSceneEntityTag(identity));
    }
    HoldReferencedPrefabs(*library, world, options, targets);
    return root;
}

void RebuildPrefab(const GUID& prefab)
{
    PrefabLibrary* library = EngineCore::GetInstance().TryGetPrefabLibrary();
    if (!library)
    {
        Logger::Log::Error("Scene::RebuildPrefab needs an initialized engine: call EngineCore::Initialize first.");
        return;
    }
    library->RebuildChanged(std::span(&prefab, 1));
}

void LoadNamedPrefabs(ECS::World& world)
{
    EngineCore& engine = EngineCore::GetInstance();
    PrefabLibrary* library = engine.TryGetPrefabLibrary();
    if (!library)
    {
        Logger::Log::Error("Scene::LoadNamedPrefabs needs an initialized engine: call EngineCore::Initialize first.");
        return;
    }
    const EngineSceneLoadOptions load(engine.GetAssetManager(), engine.GetResolvedAssetRoot(),
                                      engine.GetWorkspaceRoot());
    HoldReferencedPrefabs(*library, world, load.Options, world.GetAliveEntitiesSnapshot());
}

void SetPrefabPropagationDeferred(ECS::World& world, bool deferred)
{
    PrefabLibrary* library = EngineCore::GetInstance().TryGetPrefabLibrary();
    if (!library)
    {
        Logger::Log::Error(
            "Scene::SetPrefabPropagationDeferred needs an initialized engine: call EngineCore::Initialize first.");
        return;
    }
    library->SetPropagationDeferred(world, deferred);
}

namespace
{
// The library for the call `name`, or null with an error that says what is missing.
PrefabLibrary* LibraryToSubscribe(std::string_view name)
{
    PrefabLibrary* library = EngineCore::GetInstance().TryGetPrefabLibrary();
    if (!library)
        Logger::Log::Error("Scene::{} needs an initialized engine: call EngineCore::Initialize first.", name);
    return library;
}
} // namespace

EventSubscription SubscribePrefabInstancesChanging(std::function<void(ECS::World&)> onChanging)
{
    PrefabLibrary* library = LibraryToSubscribe("SubscribePrefabInstancesChanging");
    return library ? library->InstancesChanging.Subscribe(std::move(onChanging)) : EventSubscription{};
}

EventSubscription SubscribePrefabInstancesChanged(std::function<void(ECS::World&)> onChanged)
{
    PrefabLibrary* library = LibraryToSubscribe("SubscribePrefabInstancesChanged");
    return library ? library->InstancesChanged.Subscribe(std::move(onChanged)) : EventSubscription{};
}

std::size_t CountPrefabEntities(ECS::World& world, ECS::EntityHandle root)
{
    return world.IsValid(root) ? CollectSubtree(world, root).size() : 0;
}

std::vector<OutgoingReference> CollectOutgoingReferences(ECS::World& world, ECS::EntityHandle root)
{
    if (!world.IsValid(root))
        return {};
    const std::vector<SubtreeEntity> subtree = CollectSubtree(world, root);
    FlatSet<ECS::EntityHandle> members;
    for (const SubtreeEntity& entity : subtree)
        members.Insert(entity.Handle);
    // The root's parent leaves the subtree by design: a prefab root has no parent.
    const ECS::ComponentTypeId parentType = ECS::GetComponentTypeId<Components::Parent>();
    std::vector<OutgoingReference> references;
    std::vector<ECS::EntityFieldRun> fields;
    std::vector<std::uint8_t> bytes;
    for (const ECS::ComponentTypeId typeId : SceneSchemaRegistry::GetSavedComponentTypes())
    {
        if (typeId == parentType)
            continue;
        fields.clear();
        ECS::ComponentFieldRegistry::AppendEntityFields(typeId, fields);
        for (const ECS::EntityFieldRun& field : fields)
        {
            for (const SubtreeEntity& entity : subtree)
            {
                if (!world.HasComponent(entity.Handle, typeId) ||
                    !world.CaptureComponentBytes(entity.Handle, typeId, bytes))
                    continue;
                const std::size_t end =
                    std::min<std::size_t>(field.Offset + field.Count * sizeof(ECS::EntityHandle), bytes.size());
                for (std::size_t offset = field.Offset; offset + sizeof(ECS::EntityHandle) <= end;
                     offset += sizeof(ECS::EntityHandle))
                {
                    ECS::EntityHandle target;
                    std::memcpy(&target, bytes.data() + offset, sizeof(target));
                    if (world.IsValid(target) && !members.Contains(target))
                        references.push_back({entity.Handle, typeId, std::string(field.Field), target});
                }
            }
        }
    }
    return references;
}

// The scene identity and the instance marker `entity` has now.
static PrefabIdentityBefore CaptureIdentity(const ECS::World& world, ECS::EntityHandle entity)
{
    PrefabIdentityBefore identity{entity, std::nullopt, std::nullopt};
    if (const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity))
        identity.Tag = *tag;
    if (const auto* marker = world.GetComponent<Components::PrefabInstance>(entity))
        identity.Marker = *marker;
    return identity;
}

// A new plain scene identity for `entity`, from its name, or from the last id of its tag.
static std::string AllocatePlainIdentity(const ECS::World& world, ECS::EntityHandle entity,
                                         FastHashSet<std::string, StringHash, std::equal_to<>>& used)
{
    std::string preferred;
    if (const auto* name = world.GetComponent<Components::Name>(entity))
        preferred = SlugifyDisplayNameForSceneEntityId(name->View());
    const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity);
    if (preferred.empty() && tag)
        preferred = SlugifyDisplayNameForSceneEntityId(LastIdOf(tag->View()));
    return AllocateUniqueSceneEntityId(preferred, used);
}

// A new identity for the copy of the entity with the identity `original`: "crate_3" for a copy of "crate" and for one of
// "crate_2". A copy takes the ids of copies that are gone, because the text of an id stays for the life of the process.
// So it does not come from the name: a game can give each copy a new one.
static std::string AllocateCopyIdentity(std::string_view original,
                                        FastHashSet<std::string, StringHash, std::equal_to<>>& used)
{
    std::string_view stem = LastIdOf(original);
    const std::size_t separator = stem.find_last_not_of("0123456789");
    if (separator != std::string_view::npos && separator > 0 && separator + 1 < stem.size() && stem[separator] == '_')
        stem = stem.substr(0, separator);
    return AllocateUniqueSceneEntityId(stem, used);
}

// Makes the prefab of each instance in `sources` resident and holds it for `world`, as Place does. A
// prefab that cannot be read is logged; its instance shows as missing.
static void HoldInstancePrefabs(ECS::World& world, std::span<const GUID> sources, std::string_view operation)
{
    EngineCore& engine = EngineCore::GetInstance();
    PrefabLibrary* library = engine.TryGetPrefabLibrary();
    if (!library || sources.empty())
        return;
    AssetManagerSceneResolver resolver(engine.GetAssetManager(), engine.GetResolvedAssetRoot(),
                                       AssetManagerSceneResolver::UnknownFile::Register);
    SceneLoadOptions options;
    options.Read.AssetResolver = &resolver;
    for (const GUID& source : sources)
    {
        std::string error;
        const PrefabTemplate* prefab = ResolveForPlacement(
            *library, source, options, "The instance keeps its marker; restore the .prefab file to show it.", error);
        if (prefab)
            library->Hold(world, *prefab);
        else
            Logger::Log::Error("Scene::{}: {}", operation, error);
    }
}

// Gives `subtrees` new scene identities as `mode` says. They hold each root with everything below it, a parent before its
// children. An entity that has a place in an instance gets the identity of its address there; a marker with no instance
// above it starts an instance with a new id and holds its prefab; a copied subscene gets a new id, and what came with it
// keeps its path in it; any other entity is plain. Returns what changed.
static std::vector<PrefabIdentityBefore> ReidentifySubtrees(ECS::World& world,
                                                             std::span<const ECS::EntityHandle> subtrees,
                                                             Reidentify mode)
{
    InstancePlaces instances(world);
    // Read for the first entity that needs a new id. No identity is new before that.
    std::optional<FastHashSet<std::string, StringHash, std::equal_to<>>> readIdentities;
    const auto usedIdentities = [&world, &readIdentities]() -> auto&
    {
        if (!readIdentities)
            readIdentities = CollectSceneIdentities(world);
        return *readIdentities;
    };
    std::vector<PrefabIdentityBefore> changed;
    std::vector<GUID> startedSources;
    std::vector<CopiedSubscene> subscenes;
    std::vector<ReidentifiedEntity> entities(subtrees.size());
    FastHashMap<ECS::EntityHandle, std::size_t, ECS::EntityHandleHash> indexOf;
    indexOf.reserve(subtrees.size());
    for (std::size_t index = 0; index < subtrees.size(); ++index)
    {
        const ECS::EntityHandle entity = subtrees[index];
        indexOf.emplace(entity, index);
        const PrefabIdentityBefore before = CaptureIdentity(world, entity);
        // An object that a game spawned has a marker and no identity, and so has its copy.
        if (mode == Reidentify::Copy && !before.Tag)
            continue;
        const auto* link = world.GetComponent<Components::Parent>(entity);
        const auto above = link ? indexOf.find(link->Entity) : indexOf.end();
        const bool isRoot = above == indexOf.end();
        const ReidentifiedEntity* parent = isRoot ? nullptr : &entities[above->second];
        std::optional<std::string> tag;
        if (before.Tag)
            tag = std::string(before.Tag->View());
        if (parent)
            entities[index].Subscene = parent->Subscene;
        const CopiedSubscene* subscene =
            entities[index].Subscene != kNoSubscene ? &subscenes[entities[index].Subscene] : nullptr;
        const bool cameWithSubscene = subscene && Components::IsTagOfSubscene(*tag, subscene->Id);
        if (parent && parent->Place && before.Tag)
            entities[index].Place = instances.PlaceUnder(*parent->Place, before.Tag->View());
        const bool member = entities[index].Place.has_value();
        const bool startsInstance = !cameWithSubscene && !member && before.Marker &&
                                    mode != Reidentify::UnpackCompletely && !(isRoot && mode == Reidentify::Unpack);
        if (cameWithSubscene)
            tag = subscene->CopyId + tag->substr(subscene->Id.size());
        else if (member)
        {
            entities[index].InstanceId = parent->InstanceId;
            tag = JoinPath(parent->InstanceId, entities[index].Place->Address);
        }
        else if (startsInstance)
        {
            entities[index].Place = instances.StartAt(entity, FindLoadedPrefab(world, entity));
            entities[index].InstanceId = mode == Reidentify::Copy
                                             ? AllocateCopyIdentity(*tag, usedIdentities())
                                             : AllocatePlainIdentity(world, entity, usedIdentities());
            tag = entities[index].InstanceId;
            startedSources.push_back(before.Marker->Source);
        }
        else if (mode == Reidentify::Copy && world.HasComponent<Components::SceneSubsceneInstance>(entity))
        {
            subscenes.push_back({*tag, AllocateCopyIdentity(*tag, usedIdentities())});
            entities[index].Subscene = subscenes.size() - 1;
            tag = subscenes.back().CopyId;
        }
        else if (mode == Reidentify::Copy)
            tag.reset();
        else if (tag && IsMemberTag(*tag))
            tag = AllocatePlainIdentity(world, entity, usedIdentities());

        const bool removesMarker = before.Marker && !cameWithSubscene && !member && !startsInstance;
        const bool tagChanged = tag ? !before.Tag || before.Tag->View() != *tag : before.Tag.has_value();
        if (removesMarker)
            world.RemoveComponentImmediate<Components::PrefabInstance>(entity);
        if (tagChanged && tag)
            world.AddComponentImmediate(entity, Components::MakeSceneEntityTag(*tag));
        else if (tagChanged)
            world.RemoveComponentImmediate<Components::SceneEntityTag>(entity);
        if (tagChanged || removesMarker)
            changed.push_back(before);
    }
    HoldInstancePrefabs(world, startedSources,
                        mode == Reidentify::Copy ? "CopyEntitySubtrees" : "UnpackPrefabInstance");
    return changed;
}

std::vector<PrefabIdentityBefore> UnpackPrefabInstance(ECS::World& world, ECS::EntityHandle root,
                                                       PrefabUnpackDepth depth, std::string& outError)
{
    assert(ScriptingAbi::IsMainThreadOutsideJobFor(EngineCore::GetInstance()) &&
           "Scene::UnpackPrefabInstance runs on the main thread only, outside any job");
    if (!world.IsValid(root) || !world.GetComponent<Components::PrefabInstance>(root))
    {
        outError = "Cannot unpack: the entity is not a prefab instance. Select the root of an instance.";
        return {};
    }
    if (const ECS::EntityHandle instance = FindEnclosingInstance(world, root); instance.IsValid())
    {
        const std::string outer = DisplayNameOf(world, instance);
        outError = "Cannot unpack \"" + DisplayNameOf(world, root) + "\": it is inside the prefab instance \"" + outer +
                   "\". Unpack \"" + outer + "\" first.";
        return {};
    }
    // The lines of the entities leave the prefab, and an instance that a script spawned has no path of a missing asset.
    if (const PrefabLibrary* library = EngineCore::GetInstance().TryGetPrefabLibrary())
        TakeMissingAssetPaths(world, library->GetWorld());
    std::vector<ECS::EntityHandle> subtree = Components::DescendantsOf(world, root);
    subtree.insert(subtree.begin(), root);
    return ReidentifySubtrees(world, subtree,
                              depth == PrefabUnpackDepth::Completely ? Reidentify::UnpackCompletely : Reidentify::Unpack);
}

void GiveCopySceneIdentities(ECS::World& world, std::span<const ECS::EntityHandle> copies)
{
    ReidentifySubtrees(world, copies, Reidentify::Copy);
}

// The prefab instance roots at and above `entity`, the outermost first.
static std::vector<ECS::EntityHandle> CollectInstanceRootsAbove(const ECS::World& world, ECS::EntityHandle entity)
{
    std::vector<ECS::EntityHandle> roots;
    const bool isRoot = world.GetComponent<Components::PrefabInstance>(entity) != nullptr;
    ECS::EntityHandle root = isRoot ? entity : FindEnclosingInstance(world, entity);
    // Parents can form a loop, which gives a root a second time.
    while (root.IsValid() && std::ranges::find(roots, root) == roots.end())
    {
        roots.push_back(root);
        root = FindEnclosingInstance(world, root);
    }
    std::ranges::reverse(roots);
    return roots;
}

std::vector<PrefabPartPlace> CapturePartPlaces(ECS::World& world, std::span<const ECS::EntityHandle> entities)
{
    Components::ParentRelationIndex parentIndex;
    std::vector<ECS::EntityHandle> descendants;
    std::vector<ECS::EntityHandle> captured; // the entities and all under them, each one time
    FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> seen;
    for (const ECS::EntityHandle entity : entities)
    {
        if (!world.IsValid(entity) || !seen.insert(entity).second)
            continue;
        captured.push_back(entity);
        Components::DescendantsOf(world, entity, parentIndex, descendants);
        for (const ECS::EntityHandle descendant : descendants)
        {
            if (seen.insert(descendant).second)
                captured.push_back(descendant);
        }
    }

    // The outermost root comes first: a root that is a part of an instance above it starts no instance of its own.
    FastHashMap<ECS::EntityHandle, PrefabPartPlace, ECS::EntityHandleHash> placeOf;
    std::vector<PrefabPartPlace> places;
    for (const ECS::EntityHandle entity : captured)
    {
        const std::vector<ECS::EntityHandle> roots =
            placeOf.contains(entity) ? std::vector<ECS::EntityHandle>() : CollectInstanceRootsAbove(world, entity);
        for (const ECS::EntityHandle root : roots)
        {
            const PrefabTemplate* prefab = placeOf.contains(root) ? nullptr : FindLoadedPrefab(world, root);
            if (!prefab)
                continue;
            PrefabInstanceMembers members = FindPrefabInstanceMembers(world, root, *prefab, parentIndex);
            for (std::size_t index = 0; index < members.Entities.size(); ++index)
            {
                const PrefabInstanceEntity& member = members.Entities[index];
                if (!member.AddedOnInstance)
                    placeOf.try_emplace(member.Entity,
                                        PrefabPartPlace{member.Entity, root, std::move(members.Addresses[index])});
            }
        }
        // The root of an instance has the empty address: its identity follows from no other one.
        if (const auto place = placeOf.find(entity); place != placeOf.end() && !place->second.Address.empty())
            places.push_back(place->second);
    }
    return places;
}

void RestorePartPlaces(ECS::World& world, std::span<const PrefabPartPlace> places)
{
    if (places.empty())
        return; // a step without a part needs no engine
    assert(ScriptingAbi::IsMainThreadOutsideJobFor(EngineCore::GetInstance()) &&
           "Scene::RestorePartPlaces runs on the main thread only, outside any job");

    std::vector<ECS::EntityHandle> entities;
    entities.reserve(places.size());
    for (const PrefabPartPlace& place : places)
        entities.push_back(place.Entity);
    FastHashMap<ECS::EntityHandle, ECS::EntityHandle, ECS::EntityHandleHash> instanceOf;
    for (const PrefabPartPlace& present : CapturePartPlaces(world, entities))
        instanceOf.emplace(present.Entity, present.Instance);
    for (const PrefabPartPlace& place : places)
    {
        // A part that is one again by its own identity can have another address since: a file change moved it.
        if (const auto present = instanceOf.find(place.Entity);
            present != instanceOf.end() && present->second == place.Instance)
            continue;
        const auto* instanceTag =
            world.IsValid(place.Instance) ? world.GetComponent<Components::SceneEntityTag>(place.Instance) : nullptr;
        if (!instanceTag || !world.IsValid(place.Entity))
            continue;
        const std::string identity = JoinPath(instanceTag->View(), place.Address);
        world.AddComponentImmediate(place.Entity, Components::MakeSceneEntityTag(identity));
    }
}

void HoldPrefabsOf(ECS::World& world, std::span<const PrefabPartPlace> places)
{
    std::vector<ECS::EntityHandle> nested;
    for (const PrefabPartPlace& place : places)
    {
        if (world.IsValid(place.Entity) && world.GetComponent<Components::PrefabInstance>(place.Entity))
            nested.push_back(place.Entity);
    }
    if (nested.empty())
        return; // a move of no nested instance needs no engine
    assert(ScriptingAbi::IsMainThreadOutsideJobFor(EngineCore::GetInstance()) &&
           "Scene::HoldPrefabsOf runs on the main thread only, outside any job");

    // An instance that is still a part of another one takes its changes from that one.
    FlatSet<ECS::EntityHandle> parts;
    for (const PrefabPartPlace& place : CapturePartPlaces(world, nested))
        parts.Insert(place.Entity);
    std::vector<GUID> sources;
    for (const ECS::EntityHandle root : nested)
    {
        const GUID source = world.GetComponent<Components::PrefabInstance>(root)->Source;
        if (!parts.Contains(root) && std::ranges::find(sources, source) == sources.end())
            sources.push_back(source);
    }
    HoldInstancePrefabs(world, sources, "HoldPrefabsOf");
}

void RestorePrefabIdentities(ECS::World& world, std::span<const PrefabIdentityBefore> before)
{
    assert(ScriptingAbi::IsMainThreadOutsideJobFor(EngineCore::GetInstance()) &&
           "Scene::RestorePrefabIdentities runs on the main thread only, outside any job");
    for (const PrefabIdentityBefore& identity : before)
    {
        if (!world.IsValid(identity.Entity))
            continue;
        if (identity.Tag)
            world.AddComponentImmediate(identity.Entity, *identity.Tag);
        else
            world.RemoveComponentImmediate<Components::SceneEntityTag>(identity.Entity);
        if (identity.Marker)
            world.AddComponentImmediate(identity.Entity, *identity.Marker);
        else
            world.RemoveComponentImmediate<Components::PrefabInstance>(identity.Entity);
    }
}

namespace
{

// What a Create Prefab changed so far, and what a refusal needs to take it back. No take-back needs new memory.
struct PrefabCreateChanges
{
    // What was at the path before the create.
    ReplacedPrefabFile File;
    // The file at the path is the one that the create wrote.
    bool IsFileWritten = false;
    // The entities that can have another identity than before the create.
    std::vector<PrefabIdentityBefore> Members;
    // The error for a create that gets no memory.
    std::string NoMemory;
};

} // namespace

// Gives each of `members` the scene identity that it had. An entity that had none and whose component cannot go for
// lack of memory keeps an empty tag, which is no identity too. A write in place needs no memory.
static void TakeBackSceneTags(ECS::World& world, std::span<const PrefabIdentityBefore> members)
{
    for (const PrefabIdentityBefore& member : members)
    {
        if (member.Tag)
        {
            world.AddComponentImmediate(member.Entity, *member.Tag);
            continue;
        }
        try
        {
            world.RemoveComponentImmediate<Components::SceneEntityTag>(member.Entity);
        }
        catch (const std::bad_alloc&)
        {
            world.AddComponentImmediate(member.Entity, Components::SceneEntityTag{});
        }
    }
}

// Takes back what a CreatePrefab without a result changed, the file first, so that no exception of a later step costs
// the user the old prefab. False when the system does not give the file back; `outError` then says after the cause
// where the old prefab is. No std::bad_alloc leaves it.
static bool TakeBackCreate(ECS::World& world, const std::filesystem::path& path, PrefabCreateChanges& changes,
                           std::string& outError)
{
    if (!changes.IsFileWritten)
        return true;
    const bool isFileBack = changes.File.PutBack(outError);
    TakeBackSceneTags(world, changes.Members);
    try
    {
        if (isFileBack && changes.File.HadFile())
            EngineCore::GetInstance().TryGetPrefabLibrary()->RebuildFiles(std::span(&path, 1));
    }
    catch (const std::bad_alloc&)
    {
        // The template then follows the next change of its file.
    }
    return isFileBack;
}

// The steps of CreatePrefab. After a refusal or an exception, `changes` has what the caller takes back.
static CreatedPrefab CreatePrefabInSteps(ECS::World& world, ECS::EntityHandle root,
                                         const std::filesystem::path& path, std::string& outError,
                                         ExistingPrefabFile existing, PrefabCreateChanges& changes)
{
    EngineCore& engine = EngineCore::GetInstance();
    PrefabLibrary* library = engine.TryGetPrefabLibrary();
    if (!library)
    {
        outError = "Scene::CreatePrefab needs an initialized engine: call EngineCore::Initialize first.";
        return {};
    }
    assert(ScriptingAbi::IsMainThreadOutsideJobFor(engine) &&
           "Scene::CreatePrefab runs on the main thread only, outside any job");
    if (!world.IsValid(root))
    {
        outError = "Cannot create a prefab: the entity no longer exists. Select an entity in the scene.";
        return {};
    }
    const std::string rootName = DisplayNameOf(world, root);
    if (world.GetComponent<Components::PrefabInstance>(root))
    {
        outError = "\"" + rootName + "\" is already a prefab instance. Select an entity that is not an instance.";
        return {};
    }
    if (const ECS::EntityHandle instance = FindEnclosingInstance(world, root); instance.IsValid())
    {
        outError = "\"" + rootName + "\" is inside the prefab instance \"" + DisplayNameOf(world, instance) +
                   "\". Select an entity outside an instance.";
        return {};
    }
    if (world.GetComponent<Components::RuntimeOnlyEntity>(root))
    {
        outError = "\"" + rootName + "\" is runtime state that is never saved. Select an entity of the scene.";
        return {};
    }
    if (path.extension() != ".prefab")
    {
        outError = "Cannot create the prefab " + PathToNativeUtf8(path) + ": the file name must end in .prefab.";
        return {};
    }
    if (std::string reason; !changes.File.Capture(path, reason))
    {
        outError = std::format("Cannot create the prefab {}: {}. Make sure that you can read and write the file and "
                               "its folder and that no other program holds the file, then try again.",
                               PathToNativeUtf8(path), reason);
        return {};
    }
    std::optional<std::string> replacedText;
    if (changes.File.HadFile())
    {
        if (existing == ExistingPrefabFile::Refuse)
        {
            outError =
                "A file already exists at " + PathToNativeUtf8(path) + ". Choose another name, or remove the file first.";
            return {};
        }
        if (!ReadTextFile(path, replacedText.emplace()))
        {
            outError = "Cannot replace " + PathToNativeUtf8(path) +
                       ": the file cannot be read. Close the program that holds it, then try again.";
            return {};
        }
    }

    const std::vector<SubtreeEntity> subtree = CollectSubtree(world, root);
    std::vector<ECS::EntityHandle> handles;
    handles.reserve(subtree.size());
    for (const SubtreeEntity& entity : subtree)
    {
        if (const auto* lost = world.GetComponent<Components::SceneLostPrefab>(entity.Handle))
        {
            outError = std::format("Cannot create the prefab: \"{}\" is an instance of a prefab that did not load. "
                                   "Repair that prefab and open the scene again, or delete the instance. {}",
                                   DisplayNameOf(world, entity.Handle), lost->Reason.View());
            return {};
        }
        handles.push_back(entity.Handle);
    }
    AssetManagerSceneResolver resolver(engine.GetAssetManager(), engine.GetResolvedAssetRoot(),
                                       AssetManagerSceneResolver::UnknownFile::Register);
    if (!WritePrefabFile(world, subtree, path, resolver, outError))
        return {};
    changes.IsFileWritten = true;

    const GUID guid = resolver.GetOrCreateAssetGuid(path);
    if (guid.IsNull())
    {
        outError = "Cannot create the prefab " + PathToNativeUtf8(path) +
                   ": the file is outside the project's assets. Save the prefab in a folder of the project.";
        return {};
    }
    SceneLoadOptions loadOptions;
    loadOptions.Read.AssetResolver = &resolver;
    std::string buildError;
    const PrefabTemplate* prefabTemplate = BuildTemplateFromFile(*library, path, guid, loadOptions, buildError);
    if (!prefabTemplate)
    {
        outError = "Cannot create the prefab: the file written does not load. " + buildError;
        return {};
    }
    FlatSet<std::string_view> addresses;
    for (const std::string& address : prefabTemplate->Addresses)
        addresses.Insert(address);
    for (const SubtreeEntity& entity : subtree)
    {
        if (!addresses.Contains(entity.Address))
        {
            outError = "Cannot create the prefab: \"" + DisplayNameOf(world, entity.Handle) +
                       "\" has no place in the file written. Report this with the scene.";
            return {};
        }
    }

    // The subtree becomes the instance in place: the marker on the root and every entity's scene
    // identity from its address, so a scene save writes the instance as a [prefab] section. The new instance
    // holds no record: the prefab has every value of the subtree.
    const auto* rootTag = world.GetComponent<Components::SceneEntityTag>(root);
    std::string instanceId;
    if (rootTag && !rootTag->View().empty())
        instanceId = std::string(rootTag->View());
    else
    {
        FastHashSet<std::string, StringHash, std::equal_to<>> used = CollectSceneIdentities(world);
        instanceId = AllocateUniqueSceneEntityId(SlugifyDisplayNameForSceneEntityId(rootName), used);
    }
    library->Hold(world, *prefabTemplate);
    HoldReferencedPrefabs(*library, world, loadOptions, handles);
    changes.Members.reserve(subtree.size());
    for (const SubtreeEntity& entity : subtree)
    {
        changes.Members.push_back(CaptureIdentity(world, entity.Handle));
        const std::string identity = JoinPath(instanceId, entity.Address);
        world.AddComponentImmediate(entity.Handle, Components::MakeSceneEntityTag(identity));
    }
    Components::PrefabInstance marker{};
    marker.Source = guid;
    world.AddComponentImmediate(root, marker);
    // Last, because a refusal does not give the records back. It allocates nothing.
    for (const SubtreeEntity& entity : subtree)
        PrefabOverrideRecords::Get().Forget(world, entity.Handle, {}, {});
    return {guid, std::move(changes.Members), std::move(replacedText)};
}

CreatedPrefab CreatePrefab(ECS::World& world, ECS::EntityHandle root, const std::filesystem::path& prefabFile,
                           std::string& outError, ExistingPrefabFile existing)
{
    std::filesystem::path path;
    PrefabCreateChanges changes;
    changes.NoMemory = "out of memory"; // short enough to need none, for the text with the path
    try
    {
        path = prefabFile.lexically_normal();
        changes.NoMemory = std::format("Cannot create the prefab {}: there is not enough memory. Close other programs, "
                                       "then try again.",
                                       PathToNativeUtf8(path));
        CreatedPrefab created = CreatePrefabInSteps(world, root, path, outError, existing, changes);
        if (!created.Prefab.IsNull())
            return created;
    }
    catch (const std::bad_alloc&)
    {
        outError = std::move(changes.NoMemory);
    }
    catch (...)
    {
        // The caller gets the exception and not `outError`, so the Log says where an old prefab is that is not back.
        outError.clear();
        if (!TakeBackCreate(world, path, changes, outError))
            Logger::Log::Error("Scene::CreatePrefab:{}", outError);
        throw;
    }
    // After the steps, because they gave their memory back.
    TakeBackCreate(world, path, changes, outError);
    return {};
}

} // namespace GameEngine::Scene
