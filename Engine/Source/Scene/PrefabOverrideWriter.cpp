#include "Scene/PrefabOverrideWriter.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneLostPrefab.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "FileSystem/Content/ContentSources.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/HierarchyPlaces.h"
#include "Scene/InstancePlaces.h"
#include "Scene/LostPartParent.h"
#include "Scene/LostPrefab.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/PrefabOverrideRecords.h"
#include "Scene/SavedAssetPathTexts.h"
#include "Scene/SavedComponentSchemas.h"
#include "Scene/SavedSections.h"
#include "Scene/SceneSchemaRegistry.h"
#include "SplineECS/SplineService.h"
#include "Types/FlatMap.h"
#include "Types/PathUtils.h"
#include "Types/StringHash.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <algorithm>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace GameEngine::Scene
{

// A text with no lines for the component `token` names.
static ComponentText& AddComponentText(std::vector<ComponentText>& out, std::string_view token,
                                       const ISceneComponentSchema* schema, ECS::ComponentTypeId type)
{
    ComponentText& text = out.emplace_back();
    text.token = std::string(token);
    text.key = ToLowerAscii(text.token);
    text.schema = schema;
    text.type = type;
    return text;
}

// The components of `entity` that a save writes through a schema, in the order of the saved text and with no lines:
// the hand-written schemas' in token order, then the reflected components in the order of the entity's archetype.
// `placesToWrite` is that of the SceneWriteContext: it can have an entity that holds no HierarchyOrder.
static void ListSchemaComponents(const ECS::World& world, ECS::EntityHandle entity, const SavedPlaces* placesToWrite,
                                 SavedComponentSchemas& schemas, std::vector<ComponentText>& out)
{
    out.clear();
    const ECS::Archetype* arch = world.GetEntityArchetype(entity);
    if (!arch)
        return;
    const ECS::ComponentSignature& signature = arch->GetSignature();
    const bool getsAPlace = placesToWrite && placesToWrite->contains(entity);
    for (const SavedComponentSchemas::HandWritten& handWritten : schemas.GetHandWritten())
    {
        const bool isWritten =
            signature.Contains(handWritten.Type) ||
            (getsAPlace && handWritten.Type == ECS::GetComponentTypeId<Components::HierarchyOrder>());
        if (isWritten && handWritten.Schema->IsSavedState(world, entity))
            AddComponentText(out, handWritten.Schema->GetComponentName(), handWritten.Schema, handWritten.Type);
    }
    for (ECS::ComponentTypeId typeId : signature.GetComponents())
    {
        const SavedComponentSchemas::TypeEntry entry = schemas.Find(typeId);
        if (entry.Reflected)
            AddComponentText(out, entry.Schema->GetComponentName(), entry.Schema, typeId);
    }
}

std::string SwitchLine(std::string_view token, bool isOn)
{
    return std::string(token) + (isOn ? ".enabled = true" : ".enabled = false");
}

// Whether `text` says with a line that its component is on, or with `isOn` false that it is off.
static bool HasSwitchLine(const ComponentText& text, bool isOn)
{
    return std::ranges::find(text.lines, SwitchLine(text.token, isOn)) != text.lines.end();
}

bool IsSwitchedByTag(const ComponentText& text)
{
    return text.type != 0 && ECS::ComponentRegistry::SwitchesThroughDisabledTag(text.type);
}

// Puts the switch line first in the text of each component of `entity` that is switched off, and with `everyField` also
// of each one that is on. Adds a text for a component that is off and has none.
static void AddSwitchLines(const ECS::World& world, ECS::EntityHandle entity, SavedComponentSchemas& schemas,
                           bool everyField, std::vector<ComponentText>& out)
{
    const ECS::Archetype* arch = world.GetEntityArchetype(entity);
    if (!arch)
        return;
    const ECS::ComponentSignature& signature = arch->GetSignature();
    for (ECS::ComponentTypeId typeId : signature.GetComponents())
    {
        const SavedComponentSchemas::TypeEntry entry = schemas.Find(typeId);
        if (entry.SwitchTag == 0 || !entry.Schema)
            continue;
        const bool isOn = !signature.Contains(entry.SwitchTag);
        if (isOn && !everyField)
            continue;
        const std::string_view token = entry.Schema->GetComponentName();
        const std::string key = ToLowerAscii(token);
        auto it = std::find_if(out.begin(), out.end(), [&key](const ComponentText& t) { return t.key == key; });
        if (isOn && it == out.end())
            continue;
        ComponentText& text = it != out.end() ? *it : AddComponentText(out, token, entry.Schema, typeId);
        text.lines.insert(text.lines.begin(), SwitchLine(token, isOn));
    }
}

// True when a text of `texts` has the lowercase token `key`.
static bool HoldsComponentKey(std::span<const ComponentText> texts, std::string_view key)
{
    return std::any_of(texts.begin(), texts.end(), [key](const ComponentText& text) { return text.key == key; });
}

// The components of `entity` that no build registers, one for each name. The store can hold two of one name, whose ids
// name different entities: a line of the later one stands in the place of the earlier line of its property.
static std::vector<ECS::PreservedComponent> KeptComponentsByName(const ECS::World& world, ECS::EntityHandle entity)
{
    std::vector<ECS::PreservedComponent> byName;
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    if (!store)
        return byName;
    const auto kept = store->Map().find(entity);
    if (kept == store->Map().end())
        return byName;
    for (const ECS::PreservedComponent& component : kept->second)
    {
        const auto held = std::ranges::find_if(byName, [&component](const ECS::PreservedComponent& other)
                                               { return EqualsIgnoreCase(other.Name, component.Name); });
        if (held == byName.end())
            byName.push_back(component);
        else
            held->TakeLines(component);
    }
    return byName;
}

// CollectComponentText without the schema components whose token a text of `except` holds.
static void CollectComponentTextExcept(ECS::World& world, ECS::EntityHandle entity, const SceneWriteContext& context,
                                       SavedComponentSchemas& schemas, std::span<const ComponentText> except,
                                       std::vector<ComponentText>& out)
{
    ListSchemaComponents(world, entity, context.PlacesToWrite, schemas, out);
    std::erase_if(out, [except](const ComponentText& text) { return HoldsComponentKey(except, text.key); });
    for (ComponentText& text : out)
        text.schema->Serialize(world, entity, context, text.lines);
    AddSwitchLines(world, entity, schemas, context.WriteEveryField, out);
    for (const ECS::PreservedComponent& kept : KeptComponentsByName(world, entity))
    {
        ComponentText& text = AddComponentText(out, kept.Name, nullptr, 0);
        for (const auto& [property, value] : kept.Props)
            text.lines.push_back(kept.Name + "." + property + " = " + value);
        text.namedEntities = kept.NamedEntities;
    }
    for (ComponentText& text : out)
    {
        ApplyPreservedFieldOverrides(world, context, entity, text.lines);
        RemoveDrivenLines(context, world, entity, text.lines);
    }
}

// The lines the scene saver writes for `entity`, grouped by component: the hand-written schemas', the reflected
// components', the switch lines of components switched off, the components no build registers, and the authored
// text of fields the load could not read. A field that another component drives in the world of `context` has none.
void CollectComponentText(ECS::World& world, ECS::EntityHandle entity, const SceneWriteContext& context,
                          SavedComponentSchemas& schemas, std::vector<ComponentText>& out)
{
    CollectComponentTextExcept(world, entity, context, schemas, {}, out);
}

std::vector<const ComponentText*> FindMeant(std::string_view name, std::span<const ComponentText> candidates,
                                            std::span<const ComponentText> texts)
{
    std::vector<const ComponentText*> meant;
    for (const ComponentText& candidate : candidates)
    {
        // The lines under `name` itself are not the component, also when the component has that name now.
        const auto hasCandidate = [name, &candidate](const ComponentText& text)
        { return text.key == candidate.key && (text.type != 0 || text.key != name); };
        if (candidate.type != 0 && SceneSchemaRegistry::CanMean(name, candidate.type) &&
            std::ranges::none_of(texts, hasCandidate))
            meant.push_back(&candidate);
    }
    return meant;
}

// The lines that a load of the kept components of `entity` as the component `as` gives. Empty when no line applies.
static std::optional<ComponentText> ReadKeptAs(ECS::World& world, ECS::EntityHandle entity, const ComponentText& as,
                                               const SceneWriteContext& context, SavedComponentSchemas& schemas)
{
    SceneLoadOptions options;
    options.Read.AssetResolver = context.Resolver;
    options.Read.AssetRootOverride = context.AssetRoot;
    const std::filesystem::path noSceneFile;
    const SceneReadContext loadContext = MakeDocumentLoadContext(world, noSceneFile, SceneDoc{}, options);
    const ECS::EntityHandle reader = world.CreateEntity();
    std::vector<ComponentText> texts;
    if (ReadKeptComponentsAs(world, entity, reader, *as.schema, loadContext))
        CollectComponentText(world, reader, context, schemas, texts);
    world.DestroyEntityImmediate(reader);
    const auto text = std::ranges::find(texts, as.key, &ComponentText::key);
    return text == texts.end() ? std::nullopt : std::optional(std::move(*text));
}

// True when `texts`, the text of an entity, has lines that the entity only keeps under the lowercase name `name`.
static bool KeepsLinesOf(std::span<const ComponentText> texts, std::string_view name)
{
    return std::ranges::any_of(texts, [name](const ComponentText& text) { return text.type == 0 && text.key == name; });
}

void NameKeptComponents(ECS::World& world, ECS::EntityHandle entity, const SceneWriteContext& context,
                        SavedComponentSchemas& schemas, std::span<const ComponentText> known,
                        std::span<const ComponentText> instance, std::vector<ComponentText>& texts)
{
    for (std::size_t index = 0; index < texts.size();)
    {
        const std::string name = texts[index].key;
        std::vector<const ComponentText*> meant;
        if (texts[index].type == 0 && !KeepsLinesOf(instance, name))
        {
            if (!KeepsLinesOf(known, name))
                meant = FindMeant(name, known, texts);
            if (meant.size() != 1)
                meant = FindMeant(name, instance, texts);
        }
        if (meant.empty())
        {
            ++index;
            continue;
        }
        // An entity with several of them has each as its own: it neither follows the kept component nor removes it.
        std::optional<ComponentText> read;
        if (meant.size() == 1)
            read = ReadKeptAs(world, entity, *meant.front(), context, schemas);
        std::erase_if(texts, [&name](const ComponentText& text) { return text.type == 0 && text.key == name; });
        if (read)
            texts.push_back(std::move(*read));
    }
}

// Gives each kept component of the instance entity that means one of `templateText` the name of that one. The template
// comes from its file: the instance can still keep the text of a name that the file no longer has.
static void NameKeptComponentsOfInstance(std::span<const ComponentText> templateText,
                                         std::vector<ComponentText>& instance)
{
    for (ComponentText& text : instance)
    {
        if (text.type != 0 || HoldsComponentKey(templateText, text.key))
            continue;
        const std::vector<const ComponentText*> meant = FindMeant(text.key, templateText, instance);
        if (meant.size() != 1)
            continue;
        for (std::string& line : text.lines)
            line.replace(0, text.token.size(), meant.front()->token);
        text.token = meant.front()->token;
        text.key = meant.front()->key;
    }
}

void CollectComparedText(const ComparedEntity& instance, const ComparedEntity& prefab,
                         std::span<const ComponentText> known, SavedComponentSchemas& schemas,
                         std::vector<ComponentText>& instanceText, std::vector<ComponentText>& templateText)
{
    CollectComponentText(instance.World, instance.Entity, instance.Context, schemas, instanceText);
    CollectComponentText(prefab.World, prefab.Entity, prefab.Context, schemas, templateText);
    NameKeptComponents(prefab.World, prefab.Entity, prefab.Context, schemas, known, instanceText, templateText);
    NameKeptComponentsOfInstance(templateText, instanceText);
}

// The components of an instance's root that place it in the scene rather than override its prefab: written whatever the
// prefab holds, the place only where SceneWriteContext::PlacesToWrite has the instance.
bool IsPlacementComponent(std::string_view key)
{
    return key == "transform" || key == "name" || key == "hierarchyorder";
}

static std::vector<ComponentText>::const_iterator FindComponentText(const std::vector<ComponentText>& texts,
                                                                     const std::string& key)
{
    return std::find_if(texts.begin(), texts.end(), [&key](const ComponentText& t) { return t.key == key; });
}

// True when the instance entity has a component its template entity does not.
static bool AddsAComponent(const std::vector<ComponentText>& instance, const std::vector<ComponentText>& templateText)
{
    return std::any_of(instance.begin(), instance.end(), [&templateText](const ComponentText& text) {
        return FindComponentText(templateText, text.key) == templateText.end();
    });
}

void WriteEntityOverrides(std::string_view address, const std::vector<ComponentText>& instance,
                          const std::vector<ComponentText>& added, const std::vector<ComponentText>& templateText,
                          std::span<const std::string> recorded, std::string& out)
{
    const bool isRoot = address.empty();

    for (const ComponentText& text : instance)
    {
        if (!isRoot && text.key == "hierarchyorder")
            continue;
        const auto templateIt = FindComponentText(templateText, text.key);
        if (isRoot && IsPlacementComponent(text.key))
        {
            for (const auto& line : text.lines)
                out.append(line).append(1, '\n');
            continue;
        }
        // In a file, a component that is on has a line only where the prefab switches it off (below).
        const bool isSwitchedByTag = IsSwitchedByTag(text);
        const std::string switchedOn = SwitchLine(text.token, true);
        if (templateIt == templateText.end())
        {
            out.append("+").append(Addressed(address, text.token)).append(1, '\n');
            for (const auto& line : FindComponentText(added, text.key)->lines)
            {
                // A component with no fields writes its bare name; on an override the "+" line says it.
                if (line != text.token && !(isSwitchedByTag && line == switchedOn))
                    out.append(Addressed(address, line)).append(1, '\n');
            }
            continue;
        }
        for (const auto& line : text.lines)
        {
            if (isSwitchedByTag && line == switchedOn)
                continue;
            if (std::find(templateIt->lines.begin(), templateIt->lines.end(), line) == templateIt->lines.end() ||
                PrefabOverrideRecords::HoldsLine(recorded, line))
                out.append(Addressed(address, line)).append(1, '\n');
        }
        // A component the prefab switches off and the instance switches on writes its switch.
        if (HasSwitchLine(*templateIt, false) && !HasSwitchLine(text, false) &&
            (isSwitchedByTag || !HasSwitchLine(text, true)))
            out.append(Addressed(address, switchedOn)).append(1, '\n');
    }
    for (const ComponentText& text : templateText)
    {
        if (text.key == "hierarchyorder")
            continue;
        if (FindComponentText(instance, text.key) == instance.end())
            out.append("-").append(Addressed(address, text.token)).append(1, '\n');
    }
}

// Why a save cannot write an instance of a prefab that the project no longer has, with the repair. The message names
// the prefab by its path while the engine holds its template, else by its GUID.
static std::string MissingPrefabReason(const SceneWriteContext& ctx, const GUID& source)
{
    const PrefabLibrary* library = EngineCore::GetInstance().TryGetPrefabLibrary();
    const PrefabTemplate* known = library ? library->FindByGuid(source) : nullptr;
    const std::string prefab = known ? "prefab '" + ctx.AssetPathTexts->RelativeText(known->Path) + "'"
                                     : "prefab with the GUID " + source.ToString();
    return "the project has no " + prefab + ". Put the prefab back, or delete the instance, then save again.";
}

// The world of the save's own entities, made on first use.
static ECS::World& WorldOf(PrefabTemplates& templates, const ECS::World& sceneWorld)
{
    if (!templates.world)
    {
        templates.world = std::make_unique<ECS::World>();
        SplineECS::SplineService::RegisterWorldHooks(*templates.world);
        // The log named the missing assets of the scene at its load, so a save and an autosave do not name them again.
        TakeMissingAssetPaths(*templates.world, sceneWorld);
    }
    return *templates.world;
}

// The template of the prefab at `prefabPath`, placed on first use. Null, with the message, when the
// prefab cannot be placed.
static const PrefabTemplates::Template* GetPrefabTemplate(PrefabTemplates& templates, const ECS::World& sceneWorld,
                                                          const std::filesystem::path& sceneFilePath,
                                                          const std::filesystem::path& prefabPath,
                                                          std::string& outError, std::filesystem::path& outFile,
                                                          int& outLine)
{
    const std::string key = PathToUtf8(prefabPath.lexically_normal());
    if (auto* found = templates.byPath.Find(key))
        return found->get();
    ECS::World& world = WorldOf(templates, sceneWorld);
    if (!templates.placement)
        templates.placement = std::make_unique<PrefabPlacement>(world, templates.loadOptions, nullptr);

    // The template is placed as a scene that holds one instance of the prefab would place it.
    SceneDoc owner{};
    owner.resources["prefab"] = SceneDoc::Resource{"prefab", PathToUtf8(prefabPath), {}, 0};
    SceneDoc::PrefabInstanceSection section{};
    section.id = "template_" + std::to_string(templates.byPath.Size());
    section.sourceResourceId = "prefab";
    const SceneReadContext ownerCtx =
        MakeDocumentLoadContext(world, sceneFilePath, owner, templates.loadOptions);

    auto made = std::make_unique<PrefabTemplates::Template>();
    if (!PlaceInstanceSection(*templates.placement, ownerCtx, sceneFilePath, owner, section, section.id, made->placed,
                              LoadFailure{&outError, &outFile, &outLine}))
        return nullptr;
    for (const auto& [address, h] : made->placed.members)
        made->byAddress.InsertOrAssign(address, h);
    made->displacedParts = FindDisplacedParts(world, made->placed.members);
    return templates.byPath.InsertOrAssign(key, std::move(made)).get();
}

TakenIds::TakenIds(const FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash>& tagByEntity)
{
    OfObjects.reserve(tagByEntity.size());
    for (const auto& [entity, tag] : tagByEntity)
        OfObjects.insert(tag);
}

// Gives `h` a scene-level id from its name when its tag cannot be one (it holds '.' or '/': an
// entity that left its prefab instance, or a member written as an entity), one that is not in `taken`.
void AssignSceneLevelIdIfNeeded(const ECS::World& world, ECS::EntityHandle h,
                                FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash>& tagByEntity,
                                TakenIds& taken)
{
    auto it = tagByEntity.find(h);
    if (it == tagByEntity.end() || it->second.find_first_of(kIdSeparators) == std::string::npos)
        return;
    std::string preferred;
    if (const auto* name = world.GetComponent<Components::Name>(h))
        preferred = SlugifyDisplayNameForSceneEntityId(name->View());
    if (preferred.empty())
        preferred = SlugifyDisplayNameForSceneEntityId(LastIdOf(it->second));
    if (!taken.OfKeptLines)
        ReserveKeptIds(world, taken.OfKeptLines.emplace());
    do
        it->second = AllocateUniqueSceneEntityId(preferred, taken.OfObjects);
    while (taken.OfKeptLines->contains(it->second));
}

// The scene identity that `entity` has in the world, empty without one.
static std::string_view IdInWorld(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity);
    return tag ? tag->View() : std::string_view{};
}

// Gives `instance` the path, the GUID and the template of its prefab `source`. False, with `error`, when the save
// cannot name or read the prefab.
static bool TakeTemplate(const ECS::World& world, const GUID& source, const SceneWriteContext& saveCtx,
                         const std::filesystem::path& sceneFilePath, PrefabTemplates& templates,
                         SavedPrefabInstance& instance, SceneIOError& error)
{
    if (!ResolvePrefabSourceForSave(saveCtx, source, instance.sourcePath))
    {
        const std::string reason = saveCtx.Resolver ? MissingPrefabReason(saveCtx, source)
                                                    : "the save has no asset database that knows the path of its "
                                                      "prefab. Save while the engine runs, or set "
                                                      "SceneWriteOptions::assetResolver.";
        error = SceneIOError{sceneFilePath, 0, "Cannot save prefab instance '" + instance.id + "': " + reason};
        return false;
    }
    instance.sourceGuid = source.ToString();
    std::filesystem::path prefabPath;
    AssetType type = AssetType::Unknown;
    saveCtx.Resolver->TryGetPathAndType(saveCtx.Resolver->ResolveGuid(source), prefabPath, type);
    std::string templateError;
    std::filesystem::path errorFile;
    int errorLine = 0;
    instance.templ = GetPrefabTemplate(templates, world, sceneFilePath, prefabPath, templateError, errorFile,
                                       errorLine);
    if (!instance.templ)
    {
        if (!FileSystem::ContentOrDiskHasFile(prefabPath))
        {
            errorFile.clear();
            errorLine = 0;
            templateError = MissingPrefabReason(saveCtx, source);
        }
        error = SceneIOError{errorFile.empty() ? sceneFilePath : errorFile, errorLine,
                             "Cannot save prefab instance '" + instance.id + "': " + templateError};
        return false;
    }
    return true;
}

// Sorts the scene's entities into prefab instances and the rest. An entity is a member of the
// outermost instance above it when its parent is that instance's root or a member, the address its
// parent chain gives it is one the prefab has and no other member took, and it has the identity of the
// part there; its tag in `tagByEntity` is then made again from its path. Any other entity is the
// scene's own (one added on an instance among them) and keeps a scene-level id. Members and roots go to `excluded`.
bool CollectPrefabInstances(const ECS::World& world, const std::vector<ECS::EntityHandle>& entities,
                            const SceneWriteOptions& options, const SceneWriteContext& saveCtx,
                            const std::filesystem::path& sceneFilePath,
                            FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash>& tagByEntity,
                            FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash>& excluded, PrefabTemplates& templates,
                            std::vector<SavedPrefabInstance>& instances, SceneIOError& error)
{
    TakenIds taken(tagByEntity);
    FastHashMap<ECS::EntityHandle, std::pair<std::size_t, std::string>, ECS::EntityHandleHash> placeById; // instance, address

    for (const ECS::EntityHandle h : entities)
    {
        if (excluded.count(h) > 0)
            continue;
        const auto* parent = world.GetComponent<Components::Parent>(h);
        const auto parentPlace = parent && parent->Entity.IsValid() ? placeById.find(parent->Entity) : placeById.end();
        const auto tagIt = tagByEntity.find(h);
        std::string_view partId = tagIt != tagByEntity.end() ? std::string_view(tagIt->second) : std::string_view{};
        // The last save gave a part that was away from its instance an id of the scene's own. Back in the instance, it
        // is a part again by its id in the world, when no other entity has that id.
        if (!partId.empty() && !IsMemberTag(partId) && !taken.OfObjects.contains(IdInWorld(world, h)))
            partId = IdInWorld(world, h);
        // An instance whose prefab did not load has no parts.
        if (options.preservePrefabInstances && parentPlace != placeById.end() && IsMemberTag(partId) &&
            instances[parentPlace->second.first].templ)
        {
            const std::size_t parentInstanceIndex = parentPlace->second.first;
            SavedPrefabInstance& instance = instances[parentInstanceIndex];
            // By the ids of the world, as InstancePlaces asks. A game save and an autosave give the file other ids.
            const std::string_view rootInWorld = IdInWorld(world, instance.h);
            std::string address =
                AddressFromPlace(instance.templ->displacedParts, rootInWorld, parentPlace->second.second, partId);
            if (partId == JoinPath(rootInWorld, address) && instance.templ->byAddress.Contains(address) &&
                instance.addresses.Insert(address))
            {
                tagIt->second = JoinPath(instance.id, address);
                instance.members.emplace_back(address, h);
                placeById[h] = {parentInstanceIndex, std::move(address)};
                excluded.insert(h);
                continue;
            }
        }

        AssignSceneLevelIdIfNeeded(world, h, tagByEntity, taken);
        const auto* marker = world.GetComponent<Components::PrefabInstance>(h);
        const auto* lost = world.GetComponent<Components::SceneLostPrefab>(h);
        if (!options.preservePrefabInstances || (!marker && !lost))
            continue;

        SavedPrefabInstance instance{};
        instance.h = h;
        const auto foundTag = tagByEntity.find(h);
        instance.id = foundTag != tagByEntity.end() ? foundTag->second : SceneEntityFallbackId(h);
        if (lost)
        {
            instance.sourcePath = lost->SourcePath.View();
            instance.sourceGuid = lost->SourceGuid.View();
        }
        else if (!TakeTemplate(world, marker->Source, saveCtx, sceneFilePath, templates, instance, error))
        {
            return false;
        }
        if (parent && parent->Entity.IsValid())
            instance.parentId = SavedParentId(world, h, tagByEntity);
        instance.members.emplace_back(std::string(), h);
        instance.addresses.Insert(std::string());
        placeById[h] = {instances.size(), std::string()};
        excluded.insert(h);
        instances.push_back(std::move(instance));
    }
    return true;
}

// True when `entity` has no kept component and no kept field in `world`.
static bool KeepsNoText(const ECS::World& world, ECS::EntityHandle entity)
{
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    return !store || (!store->Map().contains(entity) && !store->FieldsFor(entity));
}

// True when the lines of the member `h` and of its template entity `t` are the lines of their schemas alone: no kept
// component or field, and no driven field of `h`.
static bool WritesSchemaLinesOnly(const ECS::World& world, ECS::EntityHandle h, const PrefabTemplates& templates,
                                  ECS::EntityHandle t, const SceneWriteContext& context)
{
    return KeepsNoText(world, h) && KeepsNoText(*templates.world, t) && !HasDrivenLines(context, world, h);
}

// True when `recorded` (PrefabOverrideRecords::Find) holds a field of the component whose lowercase token is `key`.
static bool RecordsAFieldOf(std::span<const std::string> recorded, std::string_view key)
{
    return std::any_of(recorded.begin(), recorded.end(), [key](const std::string& line)
                       { return line.size() > key.size() && line[key.size()] == '.' && StartsWithIgnoreCase(line, key); });
}

// True when the component `type` holds the same bytes on `h` in `world` and on `t` in the template world.
static bool HoldEqualBytes(const ECS::World& world, ECS::EntityHandle h, PrefabTemplates& templates,
                           ECS::EntityHandle t, ECS::ComponentTypeId type)
{
    std::size_t size = 0;
    if (!world.ReadComponentBytes(h, type, nullptr, 0, size) || size == 0)
        return false;
    templates.instanceBytes.resize(size);
    templates.templateBytes.resize(size);
    std::size_t instanceSize = 0;
    std::size_t templateSize = 0;
    return world.ReadComponentBytes(h, type, templates.instanceBytes.data(), size, instanceSize) &&
           templates.world->ReadComponentBytes(t, type, templates.templateBytes.data(), size, templateSize) &&
           templateSize == size && templates.instanceBytes == templates.templateBytes;
}

// The lines of the component of `text` on the template entity `t`, written once in a save. Only for a component
// whose lines follow its bytes: its lines name no entity, so they are the same for every instance.
static const std::vector<std::string>& TemplateLines(PrefabTemplates& templates, ECS::EntityHandle t,
                                                     const ComponentText& text, SceneWriteContext& templateCtx)
{
    FlatMap<ECS::ComponentTypeId, std::vector<std::string>>& byType = templates.linesByEntity[t];
    if (const std::vector<std::string>* lines = byType.Find(text.type))
        return *lines;
    std::vector<std::string> lines;
#if !defined(NDEBUG)
    templateCtx.StoredTemplateLinesOf = text.token;
#endif
    text.schema->Serialize(*templates.world, t, templateCtx, lines);
#if !defined(NDEBUG)
    templateCtx.StoredTemplateLinesOf = {};
#endif
    return byType.InsertOrAssign(text.type, std::move(lines));
}

// The texts of the member `h` and of its template entity `t` (WritesSchemaLinesOnly). A component with equal
// bytes on both, whose lines follow its bytes and of which `recorded` holds no field, gets no lines: it writes no
// override. A component that only the instance holds gets no lines here: the added collect writes it.
static void CollectMemberTexts(ECS::World& world, ECS::EntityHandle h, ECS::EntityHandle t, bool isRoot,
                               std::span<const std::string> recorded, const SceneWriteContext& instanceCtx,
                               SceneWriteContext& templateCtx, SavedComponentSchemas& schemas,
                               PrefabTemplates& templates, std::vector<ComponentText>& instanceText,
                               std::vector<ComponentText>& templateText)
{
    ListSchemaComponents(world, h, instanceCtx.PlacesToWrite, schemas, instanceText);
    ListSchemaComponents(*templates.world, t, templateCtx.PlacesToWrite, schemas, templateText);
    for (ComponentText& text : instanceText)
    {
        if (isRoot && IsPlacementComponent(text.key))
        {
            text.schema->Serialize(world, h, instanceCtx, text.lines);
            continue;
        }
        const auto templateIt = std::find_if(templateText.begin(), templateText.end(),
                                             [&text](const ComponentText& other) { return other.key == text.key; });
        if (templateIt == templateText.end())
            continue;
        const bool followsBytes = schemas.Find(text.type).LinesFollowBytes;
        if (followsBytes && !RecordsAFieldOf(recorded, text.key) && HoldEqualBytes(world, h, templates, t, text.type))
            continue;
        text.schema->Serialize(world, h, instanceCtx, text.lines);
        if (followsBytes)
            templateIt->lines = TemplateLines(templates, t, *templateIt, templateCtx);
        else
            templateIt->schema->Serialize(*templates.world, t, templateCtx, templateIt->lines);
    }
    // WriteEntityOverrides needs no line of a component that is on.
    AddSwitchLines(world, h, schemas, /*everyField=*/false, instanceText);
    AddSwitchLines(*templates.world, t, schemas, /*everyField=*/false, templateText);
}

// The components of the entity at `address` in the resident generation of the prefab of the instance at `root`. It can
// be from a time when each name in the prefab's file was clear. Empty off the main thread, which owns the library.
static std::vector<ComponentText> ListResidentComponents(const ECS::World& world, ECS::EntityHandle root,
                                                         std::string_view address, SavedComponentSchemas& schemas)
{
    std::vector<ComponentText> components;
    EngineCore& engine = EngineCore::GetInstance();
    const PrefabLibrary* library = engine.IsMainThread() ? engine.TryGetPrefabLibrary() : nullptr;
    const auto* marker = world.GetComponent<Components::PrefabInstance>(root);
    const PrefabTemplate* prefab = library && marker ? library->FindByGuid(marker->Source) : nullptr;
    if (!prefab)
        return components;
    if (const auto at = std::ranges::find(prefab->Addresses, address); at != prefab->Addresses.end())
        ListSchemaComponents(library->GetWorld(),
                             prefab->Entities[static_cast<std::size_t>(at - prefab->Addresses.begin())],
                             /*placesToWrite=*/nullptr, schemas, components);
    return components;
}

// Writes the body of one instance's [prefab] section: the root's placement and its overrides, each
// member's overrides at its address, then "-entity address" for each part of the prefab the
// instance no longer has.
void WritePrefabInstanceBody(ECS::World& world, const SavedPrefabInstance& instance,
                             PrefabTemplates& templates, const SceneWriteContext& saveCtx,
                             SavedComponentSchemas& schemas, std::string& out)
{
    if (!instance.templ)
    {
        WriteLostPrefabBody(world, instance.h, instance.id, WorldOf(templates, world), saveCtx, schemas, out);
        return;
    }
    // A template's entity references write as the identities the instance's entities have. A member
    // that the instance does not have has no identity, so a field that names it writes as empty.
    FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> templateTags;
    templateTags.reserve(instance.templ->placed.members.size());
    for (const auto& [address, h] : instance.templ->placed.members)
        templateTags[h] = instance.addresses.Contains(address) ? JoinPath(instance.id, address) : std::string();
    // The template's lines are compared and not saved. They take the paths of missing assets from the scene's world, as
    // the instance's lines do, so two references are equal when their GUIDs are.
    SceneWriteContext templateCtx = saveCtx;
    templateCtx.EntityTagById = &templateTags;
    templateCtx.PlacesToWrite = nullptr;
    templateCtx.WriteEveryField = true;
    SceneWriteContext instanceCtx = saveCtx;
    instanceCtx.WriteEveryField = true;
    // The collect of added components writes only the components that the template entity lacks: a subset of the
    // lines of the instance's collect, which records each driven line that it leaves out. So it records none.
    SceneWriteContext addedCtx = saveCtx;
    addedCtx.LinesLeftOut = nullptr;

    std::vector<ComponentText> instanceText;
    std::vector<ComponentText> addedText;
    std::vector<ComponentText> templateText;
    for (const auto& [address, h] : instance.members)
    {
        const ECS::EntityHandle t = *instance.templ->byAddress.Find(address);
        const std::vector<std::string> recorded = PrefabOverrideRecords::Get().Find(world, h);
        if (WritesSchemaLinesOnly(world, h, templates, t, saveCtx))
        {
            CollectMemberTexts(world, h, t, address.empty(), recorded, instanceCtx, templateCtx, schemas, templates,
                               instanceText, templateText);
        }
        else
        {
            const std::vector<ComponentText> known =
                KeepsNoText(*templates.world, t) ? std::vector<ComponentText>()
                                                 : ListResidentComponents(world, instance.h, address, schemas);
            CollectComparedText({world, h, instanceCtx}, {*templates.world, t, templateCtx}, known, schemas,
                                instanceText, templateText);
        }
        addedText.clear();
        if (AddsAComponent(instanceText, templateText))
            CollectComponentTextExcept(world, h, addedCtx, schemas, templateText, addedText);
        WriteEntityOverrides(address, instanceText, addedText, templateText, recorded, out);
    }

    for (const auto& [address, h] : instance.templ->placed.members)
    {
        if (address.empty() || instance.addresses.Contains(address))
            continue;
        if (instance.addresses.Contains(ParentAddressOf(instance.templ->displacedParts, address)))
            out.append("-entity ").append(address).append(1, '\n');
    }
}

// Drops the components that place an instance's root in the scene.
static void RemovePlacementText(std::vector<ComponentText>& texts)
{
    std::erase_if(texts, [](const ComponentText& text) { return IsPlacementComponent(text.key); });
}

// The overrides of the instance entity at `address` against the template entity, read from the
// lines the saver writes. Placement components are no override on the root.
static void CollectEntityOverrides(const std::string& address, std::vector<ComponentText>& instanceText,
                                   std::vector<ComponentText>& templateText, std::span<const std::string> recorded,
                                   std::vector<PrefabOverride>& out)
{
    if (address.empty())
    {
        RemovePlacementText(instanceText);
        RemovePlacementText(templateText);
    }
    std::string text;
    WriteEntityOverrides(address, instanceText, instanceText, templateText, recorded, text);
    const std::string prefix = Addressed(address, {});
    std::string_view addedComponent;
    for (std::string_view line : Split(text, '\n'))
    {
        if (line.empty())
            continue;
        const char sign = line.front();
        if (sign == '+' || sign == '-')
        {
            const std::string_view component = line.substr(1 + prefix.size());
            addedComponent = sign == '+' ? component : std::string_view();
            out.push_back({sign == '+' ? PrefabOverrideKind::AddedComponent : PrefabOverrideKind::RemovedComponent,
                           std::string(component), {}});
            continue;
        }
        // "Component.field = value": the field lines of an added component are part of the addition.
        const std::string_view body = line.substr(prefix.size());
        const std::size_t dot = body.find('.');
        const std::size_t equals = body.find(" = ");
        if (dot == std::string_view::npos || equals == std::string_view::npos || dot > equals)
            continue;
        const std::string_view component = body.substr(0, dot);
        if (component == addedComponent)
            continue;
        out.push_back(
            {PrefabOverrideKind::Field, std::string(component), std::string(body.substr(dot + 1, equals - dot - 1))});
    }
}

bool DescribePrefabInstance(ECS::World& world, ECS::EntityHandle root, Components::ParentRelationIndex& parentIndex,
                            std::vector<PrefabInstanceEntity>& out)
{
    out.clear();
    PrefabLibrary* library = EngineCore::GetInstance().TryGetPrefabLibrary();
    const auto* marker = world.IsValid(root) ? world.GetComponent<Components::PrefabInstance>(root) : nullptr;
    const auto* rootTag = marker ? world.GetComponent<Components::SceneEntityTag>(root) : nullptr;
    const PrefabTemplate* prefab = library && rootTag ? library->FindByGuid(marker->Source) : nullptr;
    if (!prefab)
        return false;
    std::vector<std::string> addresses;
    DescribePrefabInstanceAgainst(world, root, *library, *prefab, parentIndex, out, addresses);
    return true;
}

PrefabInstanceMembers FindPrefabInstanceMembers(ECS::World& world, ECS::EntityHandle root, const PrefabTemplate& prefab,
                                                Components::ParentRelationIndex& parentIndex)
{
    PrefabInstanceMembers members;
    const auto* rootTag = world.GetComponent<Components::SceneEntityTag>(root);
    if (!rootTag)
        return members;

    const std::string instanceId(rootTag->View());
    FlatMap<std::string, std::size_t> templateIndexByAddress;
    for (std::size_t index = 0; index < prefab.Addresses.size(); ++index)
        templateIndexByAddress.InsertOrAssign(prefab.Addresses[index], index);

    members.InstanceTags.reserve(prefab.Addresses.size());
    members.InstanceTags.emplace(root, instanceId);
    InstancePlaces places(world);
    const std::size_t instance = places.StartAt(root, &prefab).Instance;
    const auto add = [&](ECS::EntityHandle entity, bool isMember, std::string address)
    {
        members.Entities.push_back({entity, !isMember, {}});
        members.TemplateEntities.push_back(isMember ? prefab.Entities[*templateIndexByAddress.Find(address)]
                                                    : ECS::EntityHandle{});
        members.Addresses.push_back(isMember ? std::move(address) : std::string());
    };
    add(root, true, std::string());
    for (std::size_t index = 0; index < members.Entities.size(); ++index)
    {
        if (members.Entities[index].AddedOnInstance)
            continue;
        const std::vector<ECS::EntityHandle>* children = parentIndex.GetSources(world, members.Entities[index].Entity);
        if (!children)
            continue;
        const InstancePlace parent{instance, members.Addresses[index]};
        for (const ECS::EntityHandle child : *children)
        {
            const auto* tag = world.GetComponent<Components::SceneEntityTag>(child);
            std::optional<InstancePlace> place;
            if (tag)
            {
                place = places.PlaceUnder(parent, tag->View());
                members.InstanceTags[child] = std::string(tag->View());
            }
            const bool isMember = place && place->IsPart;
            add(child, isMember, isMember ? std::move(place->Address) : std::string());
        }
    }

    // The template's entity references write as the identities that the members have in the instance; a
    // member that the instance does not have has none.
    members.TemplateTags.reserve(prefab.Addresses.size());
    for (const ECS::EntityHandle entity : prefab.Entities)
        members.TemplateTags[entity];
    for (std::size_t index = 0; index < members.Entities.size(); ++index)
    {
        const PrefabInstanceEntity& entry = members.Entities[index];
        if (!entry.AddedOnInstance)
            members.TemplateTags[members.TemplateEntities[index]] = members.InstanceTags[entry.Entity];
    }
    return members;
}

void DescribePrefabInstanceAgainst(ECS::World& world, ECS::EntityHandle root, PrefabLibrary& library,
                                   const PrefabTemplate& prefab, Components::ParentRelationIndex& parentIndex,
                                   std::vector<PrefabInstanceEntity>& out, std::vector<std::string>& outAddresses)
{
    EngineCore& engine = EngineCore::GetInstance();
    PrefabInstanceMembers members = FindPrefabInstanceMembers(world, root, prefab, parentIndex);
    out = std::move(members.Entities);
    outAddresses = std::move(members.Addresses);
    if (out.empty())
        return;

    AssetManagerSceneResolver resolver(engine.GetAssetManager(), engine.GetResolvedAssetRoot(),
                                       AssetManagerSceneResolver::UnknownFile::AssignGuid);
    SceneWriteContext instanceCtx = SceneWriteContext::ForWorld(world);
    instanceCtx.SceneFile = &prefab.Path;
    instanceCtx.AssetRoot = resolver.GetAssetRoot();
    instanceCtx.Resolver = &resolver;
    instanceCtx.EntityTagById = &members.InstanceTags;
    instanceCtx.Unresolved = world.TryGetUnresolvedComponents();
    instanceCtx.WriteEveryField = true;
    // Both take the paths of missing assets from `world`, so two references are equal when their GUIDs are.
    SceneWriteContext templateCtx = instanceCtx;
    templateCtx.EntityTagById = &members.TemplateTags;

    SavedComponentSchemas schemas;
    std::vector<ComponentText> instanceText;
    std::vector<ComponentText> templateText;
    FlatMap<std::string, std::size_t> entryByAddress;
    for (std::size_t index = 0; index < out.size(); ++index)
    {
        if (out[index].AddedOnInstance)
            continue;
        const std::string& address = outAddresses[index];
        entryByAddress.InsertOrAssign(address, index);
        CollectComparedText({world, out[index].Entity, instanceCtx},
                            {library.GetWorld(), members.TemplateEntities[index], templateCtx}, {}, schemas,
                            instanceText, templateText);
        CollectEntityOverrides(address, instanceText, templateText,
                               PrefabOverrideRecords::Get().Find(world, out[index].Entity), out[index].Overrides);
    }

    // A removed child is an override of its parent.
    for (const std::string& address : prefab.Addresses)
    {
        if (address.empty() || entryByAddress.Contains(address))
            continue;
        if (const std::size_t* parent = entryByAddress.Find(ParentAddressOf(prefab.DisplacedParts, address)))
            out[*parent].Overrides.push_back({PrefabOverrideKind::RemovedChild, {}, address});
    }
}

} // namespace GameEngine::Scene
