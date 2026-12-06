#include "Scene/PrefabOverrideWriter.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/SceneEntityTag.h"
#include "Core/Engine.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/PrefabOverrideRecords.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/FlatMap.h"
#include "Types/StringHash.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <algorithm>
#include <functional>
#include <span>
#include <string>

namespace GameEngine::Scene
{

// The lines the scene saver writes for `entity`, grouped by component: the hand-written schemas', the reflected
// components', the switch lines of components switched off, the components no build registers, and the authored
// text of fields the load could not read. A field that another component drives in the world of `context` has none.
void CollectComponentText(ECS::World& world, ECS::EntityHandle entity, const SceneWriteContext& context,
                          const std::vector<const ISceneComponentSchema*>& schemas, std::vector<ComponentText>& out)
{
    out.clear();
    const auto add = [&out](std::string_view token) -> ComponentText& {
        ComponentText& text = out.emplace_back();
        text.token = std::string(token);
        text.key = ToLowerAscii(text.token);
        return text;
    };
    for (const auto* schema : schemas)
    {
        if (schema && schema->IsPresent(world, entity))
            schema->Serialize(world, entity, context, add(schema->GetComponentName()).lines);
    }
    auto* arch = world.GetEntityArchetype(entity);
    if (arch)
    {
        const auto& signature = arch->GetSignature();
        for (ECS::ComponentTypeId typeId : signature.GetComponents())
        {
            if (const ISceneComponentSchema* s = SceneSchemaRegistry::ReflectionSchemaForUnhandledType(typeId))
                s->Serialize(world, entity, context, add(s->GetComponentName()).lines);
        }
        for (ECS::ComponentTypeId typeId : signature.GetComponents())
        {
            const ECS::ComponentRegistry::ComponentInfo* info = ECS::ComponentRegistry::GetComponentInfo(typeId);
            if (!info || !signature.Contains(ECS::ComponentDisabledTypeId(info->Name)) ||
                !ECS::ComponentRegistry::SwitchesThroughDisabledTag(typeId))
                continue;
            const std::string_view token = SceneSchemaRegistry::SchemaTokenForComponentType(typeId);
            if (token.empty())
                continue;
            const std::string key = ToLowerAscii(std::string(token));
            auto it = std::find_if(out.begin(), out.end(), [&key](const ComponentText& t) { return t.key == key; });
            ComponentText& text = it != out.end() ? *it : add(token);
            text.lines.insert(text.lines.begin(), std::string(token) + ".enabled = false");
        }
    }
    if (const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents())
    {
        if (auto it = store->Map().find(entity); it != store->Map().end())
        {
            for (const ECS::PreservedComponent& pc : it->second)
            {
                ComponentText& text = add(pc.Name);
                for (const auto& [prop, value] : pc.Props)
                    text.lines.push_back(pc.Name + "." + prop + " = " + value);
            }
        }
    }
    for (ComponentText& text : out)
    {
        ApplyPreservedFieldOverrides(world, entity, text.lines);
        RemoveDrivenLines(context, world, entity, text.lines);
    }
}

// The components of an instance's root that place it in the scene rather than override its prefab:
// written on every instance, whatever the prefab holds.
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

// The override lines of the entity at `address` ("" for the root): each line that differs from the template's
// or whose key `recorded` holds, "+address/Component" with `added`'s lines, and "-address/Component". Both texts
// hold every field (WriteEveryField), so a cleared field differs; a member's HierarchyOrder is never written.
static void WriteEntityOverrides(std::string_view address, const std::vector<ComponentText>& instance,
                                 const std::vector<ComponentText>& added,
                                 const std::vector<ComponentText>& templateText,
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
        if (templateIt == templateText.end())
        {
            out.append("+").append(Addressed(address, text.token)).append(1, '\n');
            for (const auto& line : FindComponentText(added, text.key)->lines)
            {
                // A component with no fields writes its bare name; on an override the "+" line says it.
                if (line != text.token)
                    out.append(Addressed(address, line)).append(1, '\n');
            }
            continue;
        }
        for (const auto& line : text.lines)
        {
            if (std::find(templateIt->lines.begin(), templateIt->lines.end(), line) == templateIt->lines.end() ||
                PrefabOverrideRecords::HoldsLine(recorded, line))
                out.append(Addressed(address, line)).append(1, '\n');
        }
        // A component the prefab switches off and the instance switches on writes its switch.
        const std::string switchedOff = templateIt->token + ".enabled = false";
        if (std::find(templateIt->lines.begin(), templateIt->lines.end(), switchedOff) != templateIt->lines.end() &&
            std::find(text.lines.begin(), text.lines.end(), text.token + ".enabled = false") == text.lines.end())
            out.append(Addressed(address, text.token + ".enabled = true")).append(1, '\n');
    }
    for (const ComponentText& text : templateText)
    {
        if (text.key == "hierarchyorder")
            continue;
        if (FindComponentText(instance, text.key) == instance.end())
            out.append("-").append(Addressed(address, text.token)).append(1, '\n');
    }
}

// The template of the prefab at `prefabPath`, placed on first use. Null, with the message, when the
// prefab cannot be placed.
static const PrefabTemplates::Template* GetPrefabTemplate(PrefabTemplates& templates,
                                                          const std::filesystem::path& sceneFilePath,
                                                          const std::filesystem::path& prefabPath,
                                                          std::string& outError, std::filesystem::path& outFile,
                                                          int& outLine)
{
    const std::string key = prefabPath.lexically_normal().generic_string();
    if (auto* found = templates.byPath.Find(key))
        return found->get();
    if (!templates.world)
    {
        templates.world = std::make_unique<ECS::World>();
        templates.placement = std::make_unique<PrefabPlacement>(*templates.world, templates.loadOptions, nullptr);
    }

    // The template is placed as a scene that holds one instance of the prefab would place it.
    SceneDoc owner{};
    owner.resources["prefab"] = SceneDoc::Resource{"prefab", prefabPath.generic_string(), {}, 0};
    SceneDoc::PrefabInstanceSection section{};
    section.id = "template_" + std::to_string(templates.byPath.Size());
    section.sourceResourceId = "prefab";
    const SceneReadContext ownerCtx =
        MakeDocumentLoadContext(*templates.world, sceneFilePath, owner, templates.loadOptions);

    auto made = std::make_unique<PrefabTemplates::Template>();
    if (!PlaceInstanceSection(*templates.placement, ownerCtx, sceneFilePath, owner, section, section.id, made->placed,
                              LoadFailure{&outError, &outFile, &outLine}))
        return nullptr;
    for (const auto& [address, h] : made->placed.members)
        made->byAddress.InsertOrAssign(address, h);
    return templates.byPath.InsertOrAssign(key, std::move(made)).get();
}

// Gives `h` a scene-level id from its name when its tag cannot be one (it holds '.', '/' or '~': an
// entity that left its prefab instance, or a member written as an entity), unique in `usedTags`.
void AssignSceneLevelIdIfNeeded(ECS::World& world, ECS::EntityHandle h,
                                FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash>& tagByEntity,
                                FastHashSet<std::string, StringHash, std::equal_to<>>& usedTags)
{
    auto it = tagByEntity.find(h);
    if (it == tagByEntity.end() || it->second.find_first_of(kIdSeparators) == std::string::npos)
        return;
    std::string preferred;
    if (const auto* name = world.GetComponent<Components::Name>(h))
        preferred = SlugifyDisplayNameForSceneEntityId(name->View());
    if (preferred.empty())
        preferred = SlugifyDisplayNameForSceneEntityId(LastIdOf(it->second));
    it->second = AllocateUniqueSceneEntityId(preferred, usedTags);
    world.AddComponentImmediate(h, MakeTag(it->second));
}

// Sorts the scene's entities into prefab instances and the rest. An entity is a member of the
// outermost instance above it when its parent is that instance's root or a member, its tag is a
// member tag, and the address its parent chain gives it is one the prefab has and no other member
// took; its tag is then written again from its path. Any other entity is the scene's own (one added
// on an instance among them) and keeps a scene-level id. Members and roots go to `excluded`.
bool CollectPrefabInstances(ECS::World& world, const std::vector<ECS::EntityHandle>& entities,
                            const SceneWriteOptions& options, const SceneWriteContext& saveCtx,
                            const std::filesystem::path& sceneFilePath,
                            FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash>& tagByEntity,
                            FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash>& excluded, PrefabTemplates& templates,
                            std::vector<SavedPrefabInstance>& instances, SceneIOError& error)
{
    FastHashSet<std::string, StringHash, std::equal_to<>> usedTags;
    usedTags.reserve(tagByEntity.size());
    for (const auto& [entity, tag] : tagByEntity)
        usedTags.insert(tag);
    FastHashMap<ECS::EntityHandle, std::pair<std::size_t, std::string>, ECS::EntityHandleHash> placeById; // instance, address
    FlatMap<std::string, std::string> pathByHashedTag;

    for (const ECS::EntityHandle h : entities)
    {
        if (excluded.count(h) > 0)
            continue;
        const auto* parent = world.GetComponent<Components::Parent>(h);
        const auto parentPlace = parent && parent->Entity.IsValid() ? placeById.find(parent->Entity) : placeById.end();
        const auto tagIt = tagByEntity.find(h);
        if (options.preservePrefabInstances && parentPlace != placeById.end() && tagIt != tagByEntity.end() &&
            IsMemberTag(tagIt->second))
        {
            const std::size_t parentInstanceIndex = parentPlace->second.first;
            SavedPrefabInstance& instance = instances[parentInstanceIndex];
            std::string address = JoinPath(parentPlace->second.second, LastIdOf(tagIt->second));
            const std::string path = JoinPath(instance.id, address);
            std::string tag = SceneTagForPath(path);
            // The entity that carries the identity the path gives keeps the address; another one
            // there (dragged in from an instance of the same prefab) is an added entity.
            const bool ownsAddress = tagIt->second == tag || usedTags.count(tag) == 0;
            if (ownsAddress && instance.templ->byAddress.Contains(address) && instance.addresses.Insert(address))
            {
                if (tag != path)
                {
                    if (const std::string* claimed = pathByHashedTag.Find(tag); claimed && *claimed != path)
                    {
                        error = SceneIOError{sceneFilePath, 0,
                                             "Cannot save: two entities get the scene identity \"" + tag + "\": \"" +
                                                 *claimed + "\" and \"" + path +
                                                 "\". Shorten an id in one of the chains."};
                        return false;
                    }
                    pathByHashedTag.InsertOrAssign(tag, path);
                }
                if (tagIt->second != tag)
                {
                    tagIt->second = tag;
                    world.AddComponentImmediate(h, MakeTag(tag));
                }
                instance.members.emplace_back(address, h);
                placeById[h] = {parentInstanceIndex, std::move(address)};
                excluded.insert(h);
                continue;
            }
        }

        AssignSceneLevelIdIfNeeded(world, h, tagByEntity, usedTags);
        const auto* marker = world.GetComponent<Components::PrefabInstance>(h);
        if (!options.preservePrefabInstances || !marker)
            continue;

        SavedPrefabInstance instance{};
        instance.h = h;
        const auto foundTag = tagByEntity.find(h);
        instance.id = foundTag != tagByEntity.end() ? foundTag->second : SceneEntityFallbackId(h);
        if (!ResolvePrefabSourceForSave(saveCtx, marker->Source, instance.sourcePath))
        {
            error = SceneIOError{sceneFilePath, 0,
                                 "Cannot save prefab instance '" + instance.id +
                                     "': the asset database does not know its source prefab. Save the scene "
                                     "from the project that holds the prefab, reimport the prefab, or delete the "
                                     "instance."};
            return false;
        }
        instance.sourceGuid = marker->Source.ToString();
        std::filesystem::path prefabPath;
        AssetType type = AssetType::Unknown;
        saveCtx.Resolver->TryGetPathAndType(saveCtx.Resolver->ResolveGuid(marker->Source), prefabPath, type);
        std::string templateError;
        std::filesystem::path errorFile;
        int errorLine = 0;
        instance.templ = GetPrefabTemplate(templates, sceneFilePath, prefabPath, templateError, errorFile, errorLine);
        if (!instance.templ)
        {
            error = SceneIOError{errorFile.empty() ? sceneFilePath : errorFile, errorLine,
                                 "Cannot save prefab instance '" + instance.id + "': " + templateError};
            return false;
        }
        if (parent && parent->Entity.IsValid())
        {
            if (auto it = tagByEntity.find(parent->Entity); it != tagByEntity.end())
                instance.parentId = it->second;
            if (parentPlace != placeById.end())
                instance.parentInstance = parentPlace->second.first;
        }
        instance.members.emplace_back(std::string(), h);
        instance.addresses.Insert(std::string());
        placeById[h] = {instances.size(), std::string()};
        excluded.insert(h);
        instances.push_back(std::move(instance));
    }
    return true;
}

// Writes the body of one instance's [prefab] section: the root's placement and its overrides, each
// member's overrides at its address, then "-entity address" for each part of the prefab the
// instance no longer has.
void WritePrefabInstanceBody(ECS::World& world, const SavedPrefabInstance& instance,
                             const PrefabTemplates& templates, const SceneWriteContext& saveCtx,
                             const std::vector<const ISceneComponentSchema*>& schemas, std::string& out)
{
    // A template's entity references write as the identities the instance's entities have. A member
    // that the instance does not have has no identity, so a field that names it writes as empty.
    FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> templateTags;
    templateTags.reserve(instance.templ->placed.members.size());
    for (const auto& [address, h] : instance.templ->placed.members)
        templateTags[h] =
            instance.addresses.Contains(address) ? SceneTagForPath(JoinPath(instance.id, address)) : std::string();
    SceneWriteContext templateCtx = saveCtx;
    templateCtx.EntityTagById = &templateTags;
    templateCtx.Unresolved = templates.world->TryGetUnresolvedComponents();
    templateCtx.WriteEveryField = true;
    SceneWriteContext instanceCtx = saveCtx;
    instanceCtx.WriteEveryField = true;
    // The collect of an added component reads a subset of the lines of the instance's collect, which records each
    // driven line that it leaves out. So the second collect records none.
    SceneWriteContext addedCtx = saveCtx;
    addedCtx.LinesLeftOut = nullptr;

    std::vector<ComponentText> instanceText;
    std::vector<ComponentText> addedText;
    std::vector<ComponentText> templateText;
    for (const auto& [address, h] : instance.members)
    {
        CollectComponentText(world, h, instanceCtx, schemas, instanceText);
        CollectComponentText(*templates.world, *instance.templ->byAddress.Find(address), templateCtx, schemas,
                             templateText);
        addedText.clear();
        if (AddsAComponent(instanceText, templateText))
            CollectComponentText(world, h, addedCtx, schemas, addedText);
        WriteEntityOverrides(address, instanceText, addedText, templateText,
                             PrefabOverrideRecords::Get().Find(world, h), out);
    }

    for (const auto& [address, h] : instance.templ->placed.members)
    {
        if (address.empty() || instance.addresses.Contains(address))
            continue;
        const std::size_t dot = address.rfind('.');
        const std::string parentAddress = dot == std::string::npos ? std::string() : address.substr(0, dot);
        if (instance.addresses.Contains(parentAddress))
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

// True when the tag of `child` is the identity its path under `parentAddress` gives.
static bool CarriesPathIdentity(ECS::World& world, ECS::EntityHandle child, std::string_view instanceId,
                                std::string_view parentAddress)
{
    const auto* tag = world.GetComponent<Components::SceneEntityTag>(child);
    return tag && tag->View() == SceneTagForPath(JoinPath(instanceId, JoinPath(parentAddress, LastIdOf(tag->View()))));
}

// Membership follows CollectPrefabInstances: a child is a member when its parent is one, its tag
// is a member tag and its address is in the template and not taken. The child whose tag is the
// identity the path gives takes the address first.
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

void DescribePrefabInstanceAgainst(ECS::World& world, ECS::EntityHandle root, PrefabLibrary& library,
                                   const PrefabTemplate& generation, Components::ParentRelationIndex& parentIndex,
                                   std::vector<PrefabInstanceEntity>& out, std::vector<std::string>& outAddresses)
{
    out.clear();
    outAddresses.clear();
    EngineCore& engine = EngineCore::GetInstance();
    const PrefabTemplate* prefab = &generation;
    const auto* rootTag = world.GetComponent<Components::SceneEntityTag>(root);
    if (!rootTag)
        return;

    const std::string instanceId(rootTag->View());
    FlatMap<std::string, std::size_t> templateIndexByAddress;
    for (std::size_t index = 0; index < prefab->Addresses.size(); ++index)
        templateIndexByAddress.InsertOrAssign(prefab->Addresses[index], index);

    std::vector<std::string>& addresses = outAddresses;
    addresses.push_back(std::string());
    FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> instanceTags;
    instanceTags.reserve(prefab->Addresses.size());
    instanceTags.emplace(root, instanceId);
    FlatSet<std::string> taken;
    taken.Insert(std::string());
    out.push_back({root, false, {}});
    std::vector<ECS::EntityHandle> ordered;
    for (std::size_t index = 0; index < out.size(); ++index)
    {
        if (out[index].AddedOnInstance)
            continue;
        const std::vector<ECS::EntityHandle>* children = parentIndex.GetSources(world, out[index].Entity);
        if (!children)
            continue;
        ordered.assign(children->begin(), children->end());
        const std::string parentAddress = addresses[index];
        if (ordered.size() > 1)
        {
            std::stable_partition(ordered.begin(), ordered.end(),
                                  [&world, &instanceId, &parentAddress](ECS::EntityHandle child)
                                  { return CarriesPathIdentity(world, child, instanceId, parentAddress); });
        }
        for (const ECS::EntityHandle child : ordered)
        {
            const auto* tag = world.GetComponent<Components::SceneEntityTag>(child);
            std::string address = tag ? JoinPath(parentAddress, LastIdOf(tag->View())) : std::string();
            const bool member = tag && IsMemberTag(tag->View()) && templateIndexByAddress.Contains(address) &&
                                taken.Insert(address);
            if (tag)
                instanceTags[child] = std::string(tag->View());
            out.push_back({child, !member, {}});
            addresses.push_back(member ? std::move(address) : std::string());
        }
    }

    // The template's entity references write as the identities the instance gives its members; a
    // member that the instance does not have has none.
    FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> templateTags;
    templateTags.reserve(prefab->Addresses.size());
    for (std::size_t index = 0; index < prefab->Addresses.size(); ++index)
    {
        const std::string& address = prefab->Addresses[index];
        templateTags[prefab->Entities[index]] =
            taken.Contains(address) ? SceneTagForPath(JoinPath(instanceId, address)) : std::string();
    }

    AssetManagerSceneResolver resolver(engine.GetAssetManager(), engine.GetResolvedAssetRoot(),
                                       AssetManagerSceneResolver::UnknownFile::AssignGuid);
    SceneWriteContext instanceCtx = SceneWriteContext::ForWorld(world);
    instanceCtx.SceneFile = &prefab->Path;
    instanceCtx.AssetRoot = resolver.GetAssetRoot();
    instanceCtx.Resolver = &resolver;
    instanceCtx.EntityTagById = &instanceTags;
    instanceCtx.Unresolved = world.TryGetUnresolvedComponents();
    instanceCtx.WriteEveryField = true;
    SceneWriteContext templateCtx = instanceCtx;
    templateCtx.EntityTagById = &templateTags;
    templateCtx.Unresolved = library.GetWorld().TryGetUnresolvedComponents();

    const auto schemas = SceneSchemaRegistry::GetAllSorted();
    std::vector<ComponentText> instanceText;
    std::vector<ComponentText> templateText;
    FlatMap<std::string, std::size_t> entryByAddress;
    for (std::size_t index = 0; index < out.size(); ++index)
    {
        if (out[index].AddedOnInstance)
            continue;
        const std::string& address = addresses[index];
        entryByAddress.InsertOrAssign(address, index);
        CollectComponentText(world, out[index].Entity, instanceCtx, schemas, instanceText);
        CollectComponentText(library.GetWorld(), prefab->Entities[*templateIndexByAddress.Find(address)], templateCtx,
                             schemas, templateText);
        CollectEntityOverrides(address, instanceText, templateText,
                               PrefabOverrideRecords::Get().Find(world, out[index].Entity), out[index].Overrides);
    }

    // A removed child is an override of its parent.
    for (const std::string& address : prefab->Addresses)
    {
        if (address.empty() || taken.Contains(address))
            continue;
        const std::size_t dot = address.rfind('.');
        const std::string parentAddress = dot == std::string::npos ? std::string() : address.substr(0, dot);
        if (const std::size_t* parent = entryByAddress.Find(parentAddress))
            out[*parent].Overrides.push_back({PrefabOverrideKind::RemovedChild, {}, address});
    }
}

} // namespace GameEngine::Scene
