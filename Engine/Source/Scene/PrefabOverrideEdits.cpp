// Apply and revert of one prefab instance override, and the propagation of a prefab file change to
// the instances of an open world. Both compare the lines the scene saver writes, as
// DescribePrefabInstance does, so an apply or a revert removes exactly the override it names.

#include "Scene/PrefabAuthoring.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneEntityTag.h"
#include "Core/Engine.h"
#include "ECS/ClonePlan.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/EntityRemap.h"
#include "ECS/Query.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/HierarchyPlaces.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/PrefabOverrideRecords.h"
#include "Scene/PrefabOverrideWriter.h"
#include "Scene/PrefabPlacement.h"
#include "Scene/ReplacedPrefabFile.h"
#include "Scene/SavedComponentSchemas.h"
#include "Scene/SceneComponentNames.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneFileIds.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scripting/AbiMainThread.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <algorithm>
#include <cassert>
#include <format>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace GameEngine::Scene
{

namespace
{

using IdByEntity = FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash>;

// One instance entity with the prefab entity it derives from, and the identities both sides write
// their entity fields with.
struct PrefabMember
{
    ECS::EntityHandle Root;
    ECS::EntityHandle Entity;
    std::string Address;
    std::size_t TemplateIndex = 0;
    IdByEntity InstanceTags;
    IdByEntity TemplateTags;
    std::unordered_map<std::string, ECS::EntityHandle> EntityByTag;
};

constexpr std::size_t kNoPart = std::numeric_limits<std::size_t>::max();

// The change of a prefab from one generation to the next.
struct PrefabChange
{
    const PrefabTemplate& Before;
    const PrefabTemplate& After;
    // For each part of Before, the index of the same part in After, or kNoPart.
    std::vector<std::size_t> IndexInAfter;
    // For each part of Before, its address in After, or its own address when After does not have it.
    std::vector<std::string> NextAddresses;
    // For each part of After, the index of its parent, or kNoPart for the root.
    std::vector<std::size_t> ParentInAfter;
    // For each part of Before, true when the same part of After has another parent.
    std::vector<bool> HasNewParent;
};

// An entity cloned into an instance for a prefab entity the instance did not have.
struct GainedMember
{
    ECS::EntityHandle Clone;
    std::size_t TemplateIndex = 0; // the index of its entity in the new generation
};

// The index of `address` in the template's addresses, or the address count when it has none.
std::size_t FindAddress(const PrefabTemplate& prefab, std::string_view address)
{
    const auto it = std::find(prefab.Addresses.begin(), prefab.Addresses.end(), address);
    return static_cast<std::size_t>(it - prefab.Addresses.begin());
}

// The addresses of `prefab` that the described instance, whose member addresses are `addresses`, does
// not have: the members that it removes.
FlatSet<std::string> RemovedAddresses(const PrefabTemplate& prefab, const std::vector<std::string>& addresses)
{
    FlatSet<std::string> kept;
    for (const std::string& address : addresses)
        kept.Insert(address);
    FlatSet<std::string> removed;
    for (const std::string& address : prefab.Addresses)
    {
        if (!kept.Contains(address))
            removed.Insert(address);
    }
    return removed;
}

// The index in `prefab` of the parent of each of its parts, or kNoPart for the root.
std::vector<std::size_t> ParentIndexes(const ECS::World& libraryWorld, const PrefabTemplate& prefab)
{
    FastHashMap<ECS::EntityHandle, std::size_t, ECS::EntityHandleHash> indexOf;
    for (std::size_t index = 0; index < prefab.Entities.size(); ++index)
        indexOf.emplace(prefab.Entities[index], index);
    std::vector<std::size_t> parents;
    for (const ECS::EntityHandle entity : prefab.Entities)
    {
        const auto* parent = libraryWorld.GetComponent<Components::Parent>(entity);
        const auto at = parent ? indexOf.find(parent->Entity) : indexOf.end();
        parents.push_back(at == indexOf.end() ? kNoPart : at->second);
    }
    return parents;
}

// Finds each part of `before` in `after`. The same part has the same ids in the files, also when it has another parent
// now. Without such a part, it is the one at its address: for example, the root of a variant that loses its base.
PrefabChange CompareGenerations(const ECS::World& libraryWorld, const PrefabTemplate& before, const PrefabTemplate& after)
{
    PrefabChange change{before, after, {}, before.Addresses, ParentIndexes(libraryWorld, after), {}};
    FlatMap<std::string, std::size_t> afterByIds;
    for (std::size_t index = 0; index < after.Origins.size(); ++index)
        afterByIds.InsertOrAssign(after.Origins[index].Ids, index);
    std::vector<bool> isFound(after.Addresses.size(), false);
    for (const PrefabTemplate::Origin& origin : before.Origins)
    {
        const std::size_t* same = afterByIds.Find(origin.Ids);
        change.IndexInAfter.push_back(same ? *same : kNoPart);
        if (same)
            isFound[*same] = true;
    }
    for (std::size_t index = 0; index < before.Addresses.size(); ++index)
    {
        std::size_t& indexInAfter = change.IndexInAfter[index];
        if (indexInAfter == kNoPart)
        {
            const std::size_t atAddress = FindAddress(after, before.Addresses[index]);
            if (atAddress == after.Addresses.size() || isFound[atAddress])
                continue;
            indexInAfter = atAddress;
        }
        change.NextAddresses[index] = after.Addresses[indexInAfter];
    }
    const std::vector<std::size_t> parentInBefore = ParentIndexes(libraryWorld, before);
    for (std::size_t index = 0; index < before.Addresses.size(); ++index)
    {
        const std::size_t indexInAfter = change.IndexInAfter[index];
        const std::size_t parent = parentInBefore[index] == kNoPart ? kNoPart : change.IndexInAfter[parentInBefore[index]];
        change.HasNewParent.push_back(indexInAfter != kNoPart && change.ParentInAfter[indexInAfter] != parent);
    }
    return change;
}

// The identities of the described instance entities, both ways.
void CollectInstanceTags(const ECS::World& world, const std::vector<PrefabInstanceEntity>& described,
                         IdByEntity& instanceTags, std::unordered_map<std::string, ECS::EntityHandle>& entityByTag)
{
    for (const PrefabInstanceEntity& entry : described)
    {
        if (const auto* tag = world.GetComponent<Components::SceneEntityTag>(entry.Entity))
        {
            instanceTags[entry.Entity] = std::string(tag->View());
            entityByTag[std::string(tag->View())] = entry.Entity;
        }
    }
}

// The identities of the entities of `prefab` as the instance at `instanceId` names them: `addresses` has the address of
// each one in the instance, and `members` its instance entity, or an invalid one. A part that the instance does not have
// has an empty identity, so a link to it is empty: its id would be the kept text of a link that nobody made.
IdByEntity TagsOfParts(const PrefabTemplate& prefab, std::span<const std::string> addresses,
                       std::span<const ECS::EntityHandle> members, std::string_view instanceId,
                       const IdByEntity& instanceTags)
{
    IdByEntity tags;
    for (std::size_t index = 0; index < prefab.Entities.size(); ++index)
    {
        std::string& tag = tags[prefab.Entities[index]];
        if (!members[index].IsValid())
            continue;
        // A lost member keeps its old id, which is not the path of its address in the new generation.
        const auto member = instanceTags.find(members[index]);
        tag = member != instanceTags.end() ? member->second : JoinPath(instanceId, addresses[index]);
    }
    return tags;
}

// Finds the prefab entity `entity` derives from in the newest generation of its prefab. False, with
// the cause, when `entity` is no prefab entity.
bool FindMember(ECS::World& world, ECS::EntityHandle entity, PrefabLibrary& library,
                Components::ParentRelationIndex& parentIndex, const PrefabTemplate*& outPrefab, PrefabMember& out,
                std::string& outError)
{
    out.Root = FindOutermostRoot(world, entity);
    const auto* marker = out.Root.IsValid() ? world.GetComponent<Components::PrefabInstance>(out.Root) : nullptr;
    const auto* rootTag = marker ? world.GetComponent<Components::SceneEntityTag>(out.Root) : nullptr;
    outPrefab = rootTag ? library.FindByGuid(marker->Source) : nullptr;
    if (!outPrefab)
    {
        outError = "The entity is not part of a prefab instance whose prefab is loaded.";
        return false;
    }
    std::vector<PrefabInstanceEntity> described;
    std::vector<std::string> addresses;
    DescribePrefabInstanceAgainst(world, out.Root, library, *outPrefab, parentIndex, described, addresses);
    const auto it = std::find_if(described.begin(), described.end(),
                                 [entity](const PrefabInstanceEntity& entry) { return entry.Entity == entity; });
    if (it == described.end() || it->AddedOnInstance)
    {
        outError = "The entity was added on this instance. The prefab does not have it.";
        return false;
    }
    out.Entity = entity;
    out.Address = addresses[static_cast<std::size_t>(it - described.begin())];
    out.TemplateIndex = FindAddress(*outPrefab, out.Address);
    std::vector<ECS::EntityHandle> members(outPrefab->Addresses.size());
    for (std::size_t index = 0; index < described.size(); ++index)
    {
        if (!described[index].AddedOnInstance)
            members[FindAddress(*outPrefab, addresses[index])] = described[index].Entity;
    }
    CollectInstanceTags(world, described, out.InstanceTags, out.EntityByTag);
    out.TemplateTags = TagsOfParts(*outPrefab, outPrefab->Addresses, members, rootTag->View(), out.InstanceTags);
    return true;
}

const ComponentText* FindText(const std::vector<ComponentText>& texts, std::string_view key)
{
    const auto it = std::find_if(texts.begin(), texts.end(), [key](const ComponentText& text) { return text.key == key; });
    return it == texts.end() ? nullptr : &*it;
}

// The line of `text` whose key is `key`, case-insensitively; null when it has none.
const std::string* FindLine(const std::vector<std::string>& lines, std::string_view key)
{
    const auto it = std::find_if(lines.begin(), lines.end(), [key](const std::string& line)
                                 { return EqualsIgnoreCase(PrefabOverrideRecords::LineKey(line), key); });
    return it == lines.end() ? nullptr : &*it;
}

// The fields of the component `token` that hold one value in two or more forms (ISceneComponentSchema::GetFormFields).
std::span<const std::string_view> FormFieldsOf(std::string_view token)
{
    const ISceneComponentSchema* schema = SceneSchemaRegistry::Find(ToLowerAscii(token));
    return schema ? schema->GetFormFields() : std::span<const std::string_view>();
}

bool IsFormField(std::span<const std::string_view> formFields, std::string_view field)
{
    return std::any_of(formFields.begin(), formFields.end(),
                       [field](std::string_view formField) { return EqualsIgnoreCase(formField, field); });
}

// Whether the line key `key` ("token.field") names one of `formFields` of the component `token`.
bool IsFormKey(std::string_view key, std::string_view token, std::span<const std::string_view> formFields)
{
    return key.size() > token.size() && key[token.size()] == '.' && StartsWithIgnoreCase(key, token) &&
           IsFormField(formFields, key.substr(token.size() + 1));
}

// The lines of `component` whose field is one of `formFields`: its whole form of that value.
std::vector<std::string> FormLines(const ComponentText& component, std::span<const std::string_view> formFields)
{
    std::vector<std::string> lines;
    for (const std::string& line : component.lines)
    {
        // The key is "token.field".
        if (IsFormField(formFields, PrefabOverrideRecords::LineKey(line).substr(component.token.size() + 1)))
            lines.push_back(line);
    }
    return lines;
}

// Drops the record of the form field `field` of the component `token` on `entity`. Adds it to `outForgottenRecords`
// when it had a record and is not the field of `target`, whose record the caller handles.
void ForgetFormRecord(const ECS::World& world, ECS::EntityHandle entity, std::string_view token, std::string_view field,
                      const PrefabOverride& target, std::vector<PrefabOverrideTarget>& outForgottenRecords)
{
    if (PrefabOverrideRecords::Get().Forget(world, entity, token, field) && !EqualsIgnoreCase(field, target.Field))
        outForgottenRecords.push_back({entity, {PrefabOverrideKind::Field, std::string(token), std::string(field)}});
}

std::string NotInPrefab(const PrefabOverride& prefabOverride)
{
    const std::string target = prefabOverride.Kind == PrefabOverrideKind::Field
                                   ? IdentifierToWords(prefabOverride.Component) + " " + IdentifierToWords(prefabOverride.Field)
                                   : IdentifierToWords(prefabOverride.Component);
    return std::format("{} is not in the prefab.", target);
}

constexpr std::string_view kNoMemoryToWritePrefab =
    "Cannot write the prefab: there is not enough memory. Close other programs, then try again.";
constexpr std::string_view kNoMemoryToShowApply =
    "The prefab is written, but there is not enough memory to show the change in each instance. Undo, close other "
    "programs, then apply again.";

// `text` as the error of an edit that got no memory, or a text that needs no allocation while there is no memory.
std::string NoMemoryError(std::string_view text)
{
    try
    {
        return std::string(text);
    }
    catch (const std::bad_alloc&)
    {
        return "out of memory";
    }
}

std::string DescribeFailedWrite(const std::filesystem::path& file, std::string_view reason)
{
    return std::format("Cannot write the prefab {}: {}. Make sure that the file and its folder are writable and that "
                       "the disk has free space.",
                       PathToNativeUtf8(file.filename()), reason);
}

// Writes `text` to the prefab `file`. False, with the cause in `outError`, when the file keeps its old text, also when
// the cause is memory.
bool WritePrefabText(const std::filesystem::path& file, const std::string& text, std::string& outError)
{
    try
    {
        std::string reason;
        if (WriteTextFileAtomic(file, text, &reason))
            return true;
        outError = DescribeFailedWrite(file, reason);
    }
    catch (const std::bad_alloc&)
    {
        outError = NoMemoryError(kNoMemoryToWritePrefab);
    }
    return false;
}

// The scene contexts an edit writes and reads lines with.
struct LineContexts
{
    explicit LineContexts(ECS::World& world, const std::filesystem::path& file)
        : Engine(EngineCore::GetInstance())
        , Resolver(Engine.GetAssetManager(), Engine.GetResolvedAssetRoot(),
                   AssetManagerSceneResolver::UnknownFile::AssignGuid)
        , File(file)
        , Save(SceneWriteContext::ForWorld(world))
    {
        Save.SceneFile = &File;
        Save.AssetRoot = Resolver.GetAssetRoot();
        Save.Resolver = &Resolver;
        Save.Unresolved = world.TryGetUnresolvedComponents();
        Save.WriteEveryField = true;
        Options.Read.AssetResolver = &Resolver;
        Options.Read.AssetRootOverride = Resolver.GetAssetRoot();
        Load = MakeDocumentLoadContext(world, File, SceneDoc{}, Options);
    }

    EngineCore& Engine;
    AssetManagerSceneResolver Resolver;
    std::filesystem::path File;
    SceneWriteContext Save;
    SceneLoadOptions Options;
    SceneReadContext Load;
};

// The components that `entity` keeps the lines of under `name`, in any letter case. It can keep two of one name.
std::vector<ECS::PreservedComponent> KeptUnder(const ECS::World& world, ECS::EntityHandle entity, std::string_view name)
{
    std::vector<ECS::PreservedComponent> named;
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    if (!store)
        return named;
    if (const auto kept = store->Map().find(entity); kept != store->Map().end())
        std::ranges::copy_if(kept->second, std::back_inserter(named), [name](const ECS::PreservedComponent& component)
                             { return EqualsIgnoreCase(component.Name, name); });
    return named;
}

// The lines that the prefab entity `prefab` keeps under `name`, as its instance has them after a load: each id names
// the member that stands for the entity that the line names in the prefab, or an invalid entity when the instance does
// not have that part. `context` finds a member by its identity.
std::vector<ECS::PreservedComponent> KeptLinesOfPrefab(const SceneReadContext& context, const ComparedEntity& prefab,
                                                       std::string_view name)
{
    std::vector<ECS::PreservedComponent> lines = KeptUnder(prefab.World, prefab.Entity, name);
    for (ECS::PreservedComponent& kept : lines)
    {
        std::vector<std::pair<std::string, ECS::EntityHandle>> namedInPrefab;
        namedInPrefab.swap(kept.NamedEntities);
        for (auto& [id, named] : namedInPrefab)
        {
            const auto tag = prefab.Context.EntityTagById->find(named);
            const auto member = tag == prefab.Context.EntityTagById->end() ? context.EntityIdMap->end()
                                                                           : context.EntityIdMap->find(tag->second);
            kept.NamedEntities.emplace_back(std::move(id), member == context.EntityIdMap->end() ? ECS::EntityHandle{}
                                                                                                : member->second);
        }
    }
    return lines;
}

// Whether a component of `components` has a line of `field`.
bool HasLineOf(std::span<const ECS::PreservedComponent> components, std::string_view field)
{
    const auto isOfField = [field](const auto& line) { return EqualsIgnoreCase(line.first, field); };
    return std::ranges::any_of(components, [&isOfField](const ECS::PreservedComponent& component)
                               { return std::ranges::any_of(component.Props, isOfField); });
}

// The lines under `name` that `entity` has of its own, as the scene file has them for the instance: each one that is
// not the same in `prefab`, the text of the component in the prefab, or that has a record in `recorded`. All lines
// when `prefab` is null. Not the line of the field `reverted`.
std::vector<ECS::PreservedComponent> OwnKeptLines(const ECS::World& world, ECS::EntityHandle entity,
                                                  std::string_view name, const ComponentText* prefab,
                                                  std::span<const std::string> recorded, std::string_view reverted = {})
{
    std::vector<ECS::PreservedComponent> own = KeptUnder(world, entity, name);
    if (!prefab)
        return own;
    const auto isOfPrefab = [name, prefab, recorded](const std::string& field, const std::string& value)
    {
        const std::string key = std::string(name) + "." + field;
        const std::string* line = FindLine(prefab->lines, key);
        return line && line->substr(key.size()) == " = " + value && !PrefabOverrideRecords::HoldsLine(recorded, key);
    };
    for (std::size_t index = 0; index < own.size(); ++index)
    {
        // The last line of a field counts.
        const std::span<const ECS::PreservedComponent> later = std::span(own).subspan(index + 1);
        std::vector<std::pair<std::string, std::string>>& lines = own[index].Props;
        std::erase_if(lines, [later, reverted, &isOfPrefab](const auto& line)
        {
            return HasLineOf(later, line.first) || EqualsIgnoreCase(line.first, reverted) ||
                   isOfPrefab(line.first, line.second);
        });
        std::erase_if(own[index].NamedEntities, [&lines](const auto& named)
        {
            return std::ranges::none_of(lines, [&named](const auto& line)
                                        { return ECS::HasNamedId(line.second, named.first); });
        });
    }
    std::erase_if(own, [](const ECS::PreservedComponent& component) { return component.Props.empty(); });
    return own;
}

// Whether `entity` has the component that `name` means, but no schema reads it: its module is not loaded, or a reload
// replaced its type.
bool HasUnreadComponent(const ECS::World& world, ECS::EntityHandle entity, std::string_view name)
{
    const ECS::Archetype* archetype = world.GetEntityArchetype(entity);
    const auto isNamed = [name](ECS::ComponentTypeId type)
    {
        const ECS::ComponentRegistry::ComponentInfo* purged = ECS::ComponentRegistry::GetPurgedComponentInfo(type);
        if (!purged)
            return EqualsIgnoreCase(SceneSchemaRegistry::SchemaTokenForComponentType(type), name);
        return EqualsIgnoreCase(name, IsFullComponentName(name) ? FullNameInFile(purged->Name)
                                                                : std::string(UnqualifiedName(purged->Name)));
    };
    return archetype && std::ranges::any_of(archetype->GetSignature().GetComponents(), isNamed);
}

// Gives `entity` the lines that a load of its scene gives it to keep under `name`: `fromPrefab`, the ones of its prefab
// entity, and then `own`, the ones of the instance. True when it changed the entity. An entity that still has the
// component keeps its values, and no lines beside them.
bool KeepLines(ECS::World& world, ECS::EntityHandle entity, std::string_view name,
               std::vector<ECS::PreservedComponent> fromPrefab, std::vector<ECS::PreservedComponent> own)
{
    if (HasUnreadComponent(world, entity, name))
        return false;
    fromPrefab.insert(fromPrefab.end(), std::make_move_iterator(own.begin()), std::make_move_iterator(own.end()));
    return world.GetUnresolvedComponents().Replace(entity, name, std::move(fromPrefab));
}

// Sets the fields `lines` name on `entity` through the component's schema, as a load reads them; adds
// the component when the entity does not have it.
void ApplyLines(ECS::World& world, const SceneReadContext& context, ECS::EntityHandle entity, std::string_view token,
                std::span<const std::string> lines)
{
    std::string text = "[prefab version=1]\n[entity id=\"edit\"]\n";
    for (const std::string& line : lines)
        text.append(line).append(1, '\n');
    SceneDoc doc;
    std::string error;
    if (!ParseDocument(*context.SceneFile, text, doc, &error) || doc.entities.empty())
    {
        Logger::Log::Error("Prefab edit: the lines of {} do not parse: {}", token, error);
        return;
    }
    for (const SceneDoc::ComponentProps& component : doc.entities.front().components)
    {
        if (const ISceneComponentSchema* schema = SceneSchemaRegistry::Find(component.name))
            ApplyComponentBlock(world, context, *schema, entity, component, {}, *context.SceneFile, 0, nullptr);
    }
}

// Removes the component `token` names from `entity`, or its kept lines.
void RemoveComponent(ECS::World& world, ECS::EntityHandle entity, std::string_view token)
{
    const ISceneComponentSchema* schema = SceneSchemaRegistry::Find(ToLowerAscii(token));
    if (schema && schema->IsPresent(world, entity))
        schema->Remove(world, entity);
    else
        world.GetUnresolvedComponents().DiscardComponent(entity, token);
}

// Whether `first` and `second` hold their lines under the same keys, in the same order.
bool HoldSameKeys(const std::vector<std::string>& first, const std::vector<std::string>& second)
{
    return std::equal(first.begin(), first.end(), second.begin(), second.end(),
                      [](const std::string& left, const std::string& right)
                      { return EqualsIgnoreCase(PrefabOverrideRecords::LineKey(left), PrefabOverrideRecords::LineKey(right)); });
}

// Decides the form lines of the instance `current` as a whole when the prefab's form changes or `current` holds the
// other form: the instance keeps the next form, takes it when it holds the previous form with no record, or keeps its
// own form with records. False when all three hold one form: each form line then propagates by itself.
bool PropagateForm(const ECS::World& world, ECS::EntityHandle entity, const ComponentText& next,
                   const ComponentText& previous, const ComponentText& current, std::span<const std::string> recorded,
                   std::span<const std::string_view> formFields, std::vector<std::string>& outChanged)
{
    const std::vector<std::string> nextForm = FormLines(next, formFields);
    const std::vector<std::string> previousForm = FormLines(previous, formFields);
    const std::vector<std::string> currentForm = FormLines(current, formFields);
    if (nextForm == previousForm || (HoldSameKeys(nextForm, previousForm) && HoldSameKeys(currentForm, previousForm)))
        return false;
    // The instance holds the next form already, for example the instance that applied it.
    if (currentForm == nextForm)
        return true;
    const bool overridden = currentForm != previousForm ||
                            std::any_of(currentForm.begin(), currentForm.end(), [recorded](const std::string& line)
                                        { return PrefabOverrideRecords::HoldsLine(recorded, line); });
    if (!overridden)
    {
        outChanged.insert(outChanged.end(), nextForm.begin(), nextForm.end());
        return true;
    }
    for (const std::string& line : currentForm)
    {
        // A line equal to the prefab's line of its key needs no record, as in the line-by-line rule.
        const std::string_view key = PrefabOverrideRecords::LineKey(line);
        const std::string* previousLine = FindLine(previousForm, key);
        const std::string* nextLine = FindLine(nextForm, key);
        if ((previousLine && *previousLine == line) || (nextLine && *nextLine == line))
            continue;
        // The key is "token.field".
        PrefabOverrideRecords::Get().Record(world, entity, current.token, key.substr(current.token.size() + 1));
    }
    return true;
}

// PropagateToMember for the lines that `entity` keeps under one name. `next` and `previous` are the texts of the
// component in the new and in the old prefab, null in one that does not have it. `prefab` is the new prefab entity.
bool PropagateKeptLines(ECS::World& world, const SceneReadContext& context, ECS::EntityHandle entity,
                        const ComponentText* next, const ComponentText* previous, const ComparedEntity& prefab,
                        std::span<const std::string> recorded)
{
    const std::string& name = next ? next->token : previous->token;
    const std::vector<ECS::PreservedComponent> own = OwnKeptLines(world, entity, name, previous, recorded);
    std::vector<ECS::PreservedComponent> fromPrefab;
    if (next)
        fromPrefab = KeptLinesOfPrefab(context, prefab, name);
    const bool isChanged = KeepLines(world, entity, name, std::move(fromPrefab), own);
    // An own line stays an override when the line of the prefab changes to the same value, as the ones that a load
    // records. An instance that applied its own component to the prefab changes nothing, and has no override of it.
    const auto isNewInPrefab = [&name, next, previous, isChanged](const std::string& field)
    {
        if (!previous)
            return isChanged;
        const std::string* before = FindLine(previous->lines, name + "." + field);
        const std::string* now = next ? FindLine(next->lines, name + "." + field) : nullptr;
        return !before || !now || *before != *now;
    };
    for (const ECS::PreservedComponent& component : own)
        for (const auto& [field, value] : component.Props)
            if (isNewInPrefab(field))
                PrefabOverrideRecords::Get().Record(world, entity, name, field);
    return isChanged;
}

// The parts that the instances of a world lose with one change: the id in the scene of each, and the reason of
// LostMemberReason for that id. Found has the ids of the entities of the scene that the change makes parts again.
struct LostParts
{
    IdByEntity Ids;
    FastHashMap<std::string, std::string, StringHash, std::equal_to<>> Reasons;
    FastHashSet<std::string, StringHash, std::equal_to<>> Found;

    // `line` with an empty link in the place of each id of Found, as a prefab without these parts writes it.
    std::string WithoutFound(const std::string& line) const
    {
        std::string text = line;
        for (const std::string_view id : Split(line, '"'))
        {
            if (Found.contains(id))
                text = ReplaceAll(std::move(text), FormatQuoted(id), FormatQuoted({}));
        }
        return text;
    }

    // The reason for the first id of a lost part that `line` has between quotation marks, or null.
    const std::string* FindReason(std::string_view line) const
    {
        if (Reasons.empty())
            return nullptr;
        for (const std::string_view text : Split(line, '"'))
        {
            if (const auto reason = Reasons.find(text); reason != Reasons.end())
                return &reason->second;
        }
        return nullptr;
    }
};

// Whether the field `key` of `entity` links to an entity that `isMeant` is true for. `context` is the one of the text with the
// field. Only a link differs between a line that has an identity for these entities and one that has none: a plain text with
// the form of a handle is the same in both.
bool LinksToAny(ECS::World& world, ECS::EntityHandle entity, std::string_view key, SceneWriteContext context,
                SavedComponentSchemas& schemas, const std::function<bool(ECS::EntityHandle)>& isMeant)
{
    std::vector<ComponentText> text;
    const auto writeField = [&]
    {
        CollectComponentText(world, entity, context, schemas, text);
        for (const ComponentText& component : text)
        {
            if (const std::string* line = FindLine(component.lines, key))
                return *line;
        }
        return std::string();
    };
    context.WriteReferencesAsHandles = true;
    const std::string withHandles = writeField();
    IdByEntity identities;
    for (const auto& name : Split(withHandles, '"'))
    {
        const std::optional<ECS::EntityHandle> named = ECS::EntityHandle::Parse(name);
        if (named && isMeant(*named))
            identities.emplace(*named, "linked");
    }
    if (identities.empty())
        return false;
    context.WriteReferencesAsHandles = false;
    context.EntityTagById = &identities;
    const std::string withIdentities = writeField();
    context.EntityTagById = nullptr;
    return writeField() != withIdentities;
}

// Whether the field links to a living object that neither is nor was a part of the instance `instanceId`. The text of the
// instance has no line for such a link, or an empty entry in a list. The identity of an object tells that it was a part. An
// unpacked part has a new one. It has the name of a part that `before`, the same entity in the old prefab, links the field to
// and that the instance does not have (TagsOfParts).
bool LinksToObjectOutside(ECS::World& world, ECS::EntityHandle entity, std::string_view key, std::string_view instanceId,
                          const SceneWriteContext& context, const ComparedEntity& before, SavedComponentSchemas& schemas)
{
    const auto nameOf = [](const ECS::World& of, ECS::EntityHandle named)
    {
        const auto* name = of.GetComponent<Components::Name>(named);
        return name ? name->View() : std::string_view();
    };
    const auto isOutside = [&](ECS::EntityHandle linked)
    {
        if (!world.IsValid(linked))
            return false;
        const auto* tag = world.GetComponent<Components::SceneEntityTag>(linked);
        if (tag && (tag->View() == instanceId || tag->View().starts_with(std::string(instanceId) + ".")))
            return false;
        const auto wasLinked = [&](ECS::EntityHandle part)
        {
            const auto id = before.Context.EntityTagById->find(part);
            const bool isMissing = id != before.Context.EntityTagById->end() && id->second.empty();
            return isMissing && nameOf(before.World, part) == nameOf(world, linked);
        };
        return !LinksToAny(before.World, before.Entity, key, before.Context, schemas, wasLinked);
    };
    return LinksToAny(world, entity, key, context, schemas, isOutside);
}

// Gives the instance entity the prefab's new fields and components that it does not override. A field kept because it
// differs from the old prefab gets a record, so it stays an override when the new value equals it. A form crosses a
// change of form whole (PropagateForm). `after` is the text of `prefab`. A line with the id of a part of `lost` names
// another part now, also when both generations have the same line. A link that differs from the old one only because an entity
// of `lost.Found` was no part is no override when the new prefab has it. `hasLinkOutside` tells for the key of a field whether
// it has a link of the user that `instance` cannot name. True when it changed the entity.
bool PropagateToMember(ECS::World& world, const SceneReadContext& context, ECS::EntityHandle entity, bool isRoot,
                       const std::vector<ComponentText>& instance, const std::vector<ComponentText>& before,
                       const std::vector<ComponentText>& after, const ComparedEntity& prefab, const LostParts& lost,
                       const std::function<bool(std::string_view key)>& hasLinkOutside)
{
    PrefabOverrideRecords& records = PrefabOverrideRecords::Get();
    const std::vector<std::string> recorded = records.Find(world, entity);
    bool changedEntity = false;
    for (const ComponentText& next : after)
    {
        const ComponentText* previous = FindText(before, next.key);
        const ComponentText* current = FindText(instance, next.key);
        // The placement of the root belongs to the instance. An instance without one takes the one that the prefab gains.
        if (next.key == "hierarchyorder" || (isRoot && current && IsPlacementComponent(next.key)))
            continue;
        if (next.type == 0 && (current ? current->type == 0 : !previous))
        {
            changedEntity =
                PropagateKeptLines(world, context, entity, &next, previous, prefab, recorded) || changedEntity;
            continue;
        }
        if (!previous)
        {
            if (!current)
            {
                ApplyLines(world, context, entity, next.token, next.lines);
                changedEntity = true;
            }
            continue;
        }
        if (!current)
            continue;
        std::vector<std::string> changed;
        const std::span<const std::string_view> formFields = FormFieldsOf(next.token);
        const bool formDecided = !formFields.empty() &&
                                 PropagateForm(world, entity, next, *previous, *current, recorded, formFields, changed);
        for (const std::string& line : next.lines)
        {
            if (std::find(previous->lines.begin(), previous->lines.end(), line) != previous->lines.end() &&
                !lost.FindReason(line))
                continue;
            const std::string_view key = PrefabOverrideRecords::LineKey(line);
            if (formDecided && IsFormKey(key, next.token, formFields))
                continue;
            const std::string* previousLine = FindLine(previous->lines, key);
            const std::string* currentLine = FindLine(current->lines, key);
            if (PrefabOverrideRecords::HoldsLine(recorded, line))
                continue;
            // A link to an entity outside of the instance has no line here: the tags are of its members.
            const bool isOfPrefab = !currentLine || (previousLine && *currentLine == *previousLine);
            const bool canBeLink = line.find('"') != std::string::npos ||
                                   (previousLine && previousLine->find('"') != std::string::npos); // of a list that is empty now
            if (isOfPrefab && canBeLink && hasLinkOutside(key))
                records.Record(world, entity, next.token, key.substr(next.token.size() + 1));
            else if (isOfPrefab)
                changed.push_back(line);
            else if (previousLine && (*currentLine != line || lost.WithoutFound(line) != *previousLine))
                records.Record(world, entity, next.token, key.substr(next.token.size() + 1)); // the key is "token.field"
        }
        if (!changed.empty())
        {
            ApplyLines(world, context, entity, next.token, changed);
            changedEntity = true;
        }
    }
    for (const ComponentText& previous : before)
    {
        // The placement of the root belongs to the instance, also when the prefab has none.
        if (previous.key == "hierarchyorder" || (isRoot && IsPlacementComponent(previous.key)))
            continue;
        const ComponentText* current = FindText(instance, previous.key);
        if (!current || FindText(after, previous.key))
            continue;
        if (previous.type == 0 && current->type == 0)
        {
            changedEntity =
                PropagateKeptLines(world, context, entity, nullptr, &previous, prefab, recorded) || changedEntity;
            continue;
        }
        RemoveComponent(world, entity, previous.token);
        changedEntity = true;
    }
    return changedEntity;
}

// Applies to `clone` each line of `after`, the text of `prefab`, that the text of the clone does not have. A clone
// holds the values of its prefab entity, so only its entity fields differ: they name the copy it came from.
void ApplyClonedEntityFields(ECS::World& world, const SceneReadContext& context, ECS::EntityHandle clone,
                             const std::vector<ComponentText>& current, const std::vector<ComponentText>& after,
                             const ComparedEntity& prefab)
{
    for (const ComponentText& next : after)
    {
        if (next.key == "hierarchyorder")
            continue;
        if (next.type == 0)
        {
            KeepLines(world, clone, next.token, KeptLinesOfPrefab(context, prefab, next.token), {});
            continue;
        }
        const ComponentText* held = FindText(current, next.key);
        std::vector<std::string> differing;
        for (const std::string& line : next.lines)
        {
            if (!held || std::find(held->lines.begin(), held->lines.end(), line) == held->lines.end())
                differing.push_back(line);
        }
        if (!differing.empty())
            ApplyLines(world, context, clone, next.token, differing);
    }
}

// The members of one instance while its prefab changes.
struct ChangingInstance
{
    std::vector<PrefabInstanceEntity> Described;
    // For each described entity: its address, and its index in the old and the new generation, or kNoPart.
    std::vector<std::string> Addresses;
    std::vector<std::size_t> IndexInBefore;
    std::vector<std::size_t> IndexInAfter;
    // The addresses in the new generation of the parts that the instance removes.
    FlatSet<std::string> Removed;
    // For each part of the new generation, the address of the removed part that it moved under, or empty.
    std::vector<std::string> MovedUnder;
    // The entity of each part of the new generation.
    std::vector<ECS::EntityHandle> Members;
    FlatSet<ECS::EntityHandle> Lost;
    // The indexes in Described of the members with a new address or a new parent.
    std::vector<std::size_t> Moved;

    // The address of the removed part that the part `index` of the new generation goes with: the part or one above it
    // moved under that one. Empty for a part that stays.
    std::string_view FindRemovedFor(const PrefabChange& change, std::size_t index) const
    {
        while (index != kNoPart && MovedUnder[index].empty())
            index = change.ParentInAfter[index];
        return index == kNoPart ? std::string_view() : std::string_view(MovedUnder[index]);
    }
};

// The entities that stand at the place of a part in `gained`, with the identity of the part, each with the index of that part.
// An undo leaves such an entity when the file lost the part, with the parts that were under it. One of `lost`, which the change
// takes away, does not count.
std::vector<std::pair<std::size_t, ECS::EntityHandle>> FindEntitiesAtTheirPlaces(ECS::World& world, ECS::EntityHandle root,
                                                                                const PrefabTemplate& after,
                                                                                Components::ParentRelationIndex& parentIndex,
                                                                                const FlatSet<ECS::EntityHandle>& lost,
                                                                                const std::vector<bool>& gained)
{
    std::vector<std::pair<std::size_t, ECS::EntityHandle>> found;
    FlatMap<std::string, std::size_t> gainedAt;
    for (std::size_t index = 0; index < gained.size(); ++index)
    {
        if (gained[index])
            gainedAt.InsertOrAssign(after.Addresses[index], index);
    }
    if (gainedAt.Empty())
        return found;
    const PrefabInstanceMembers present = FindPrefabInstanceMembers(world, root, after, parentIndex);
    for (std::size_t at = 0; at < present.Entities.size(); ++at)
    {
        const PrefabInstanceEntity& entry = present.Entities[at];
        const std::size_t* index = entry.AddedOnInstance ? nullptr : gainedAt.Find(present.Addresses[at]);
        if (index && !lost.Contains(entry.Entity))
            found.emplace_back(*index, entry.Entity);
    }
    return found;
}

// Clones into the instance `instanceId` at `root` every entity that the prefab gained, under the instance entity of its
// parent and with the identity of its address. A clone whose parent the instance removed is not kept. An entity of the
// instance that has this identity already is the gained part, and gets no clone. Its identity goes to `found`. Records each
// gained part in the members of `instance` and in `entityByTag`, and returns the clones.
std::vector<GainedMember> AddGainedMembers(ECS::World& world, PrefabLibrary& library, ECS::EntityHandle root,
                                           std::string_view instanceId, const PrefabChange& change,
                                           Components::ParentRelationIndex& parentIndex, ChangingInstance& instance,
                                           std::unordered_map<std::string, ECS::EntityHandle>& entityByTag,
                                           FastHashSet<std::string, StringHash, std::equal_to<>>& found)
{
    const PrefabTemplate& after = change.After;
    std::vector<bool> gained(after.Addresses.size(), true);
    for (const std::size_t index : change.IndexInAfter)
    {
        if (index != kNoPart)
            gained[index] = false;
    }
    for (const auto& [index, entity] : FindEntitiesAtTheirPlaces(world, root, after, parentIndex, instance.Lost, gained))
    {
        const std::string identity = JoinPath(instanceId, after.Addresses[index]);
        instance.Members[index] = entity;
        entityByTag[identity] = entity;
        found.insert(identity);
        gained[index] = false;
    }
    for (std::size_t index = 0; index < gained.size(); ++index)
    {
        if (!gained[index])
            continue;
        const auto present = entityByTag.find(JoinPath(instanceId, after.Addresses[index]));
        if (present != entityByTag.end())
        {
            instance.Members[index] = present->second;
            found.insert(present->first);
        }
        gained[index] = present == entityByTag.end() && !instance.Removed.Contains(after.Addresses[index]);
    }
    if (std::ranges::find(gained, true) == gained.end())
        return {};
    ECS::EntityRemap remap;
    if (library.Clone(after, world, remap) != ECS::CloneResult::Created)
    {
        Logger::Log::Error("Prefab {}: the entities it gained could not be added to the instance \"{}\". Reload "
                           "the scene.",
                           PathToNativeUtf8(after.Path.filename()), instanceId);
        return {};
    }
    const std::vector<ECS::EntityHandle> copy(remap.GetTargets().begin(), remap.GetTargets().end());
    for (std::size_t index = 0; index < copy.size(); ++index)
    {
        const std::size_t parent = gained[index] ? change.ParentInAfter[index] : kNoPart;
        if (parent != kNoPart && !gained[parent] && instance.Members[parent].IsValid())
            world.GetComponentForWrite<Components::Parent>(copy[index])->Entity = instance.Members[parent];
    }
    // A copy of a member that the instance has can be under a gained one, so it does not always go with the root.
    for (std::size_t index = 0; index < copy.size(); ++index)
    {
        if (!gained[index] && world.IsValid(copy[index]))
            Components::DestroySubtreeImmediate(world, copy[index]);
    }
    std::vector<GainedMember> kept;
    for (std::size_t index = 0; index < copy.size(); ++index)
    {
        if (!gained[index] || !world.IsValid(copy[index]))
            continue;
        const std::string tag = JoinPath(instanceId, after.Addresses[index]);
        world.AddComponentImmediate(copy[index], Components::MakeSceneEntityTag(tag));
        entityByTag[tag] = copy[index];
        instance.Members[index] = copy[index];
        kept.push_back({copy[index], index});
    }
    return kept;
}

// Destroys the members `lost` of the instance, which `after` does not have, with their subtrees. An entity
// the instance added under a destroyed member first moves to the nearest member that stays and keeps its
// world pose, with a line in the log. Returns true when it destroyed a member.
bool RemoveLostMembers(ECS::World& world, std::string_view instanceId, const PrefabTemplate& after,
                       const FlatSet<ECS::EntityHandle>& lost, const std::vector<PrefabInstanceEntity>& described,
                       const std::vector<std::string>& addresses)
{
    if (lost.Empty())
        return false;
    for (const PrefabInstanceEntity& entry : described)
    {
        const auto* parent = entry.AddedOnInstance ? world.GetComponent<Components::Parent>(entry.Entity) : nullptr;
        if (!parent || !lost.Contains(parent->Entity))
            continue;
        const ECS::EntityHandle lostParent = parent->Entity;
        ECS::EntityHandle keeper = lostParent;
        while (lost.Contains(keeper))
            keeper = world.GetComponent<Components::Parent>(keeper)->Entity;
        Components::ReparentKeepingWorldPose(world, entry.Entity, keeper);
        const auto addressOf = [&described, &addresses](ECS::EntityHandle member)
        {
            const auto at = std::ranges::find(described, member, &PrefabInstanceEntity::Entity);
            return std::string_view(addresses[static_cast<std::size_t>(at - described.begin())]);
        };
        Logger::Log::Warning("{} no longer has the part \"{}\", which \"{}\" was under in the instance \"{}\". It is under "
                             "\"{}\" now, at the same place in the world.",
                             PathToNativeUtf8(after.Path.filename()), addressOf(lostParent),
                             DescribeEntity(world, entry.Entity), instanceId, JoinPath(instanceId, addressOf(keeper)));
    }
    for (const ECS::EntityHandle member : lost)
    {
        const auto* parent = world.GetComponent<Components::Parent>(member);
        if (!parent || !lost.Contains(parent->Entity))
            Components::DestroySubtreeImmediate(world, member);
    }
    return true;
}

// Describes the instance at `root` and gives each member that has another address in the new generation the identity of
// that address. A member that moved under a part that the instance removes is lost, with the parts under it. One that
// did not move stays: an undo can bring the removed part back.
ChangingInstance DescribeForChange(ECS::World& world, PrefabLibrary& library, ECS::EntityHandle root,
                                   std::string_view instanceId, const PrefabChange& change,
                                   Components::ParentRelationIndex& parentIndex)
{
    ChangingInstance out;
    DescribePrefabInstanceAgainst(world, root, library, change.Before, parentIndex, out.Described, out.Addresses);
    // A save writes a removal only for a removed part that the new generation has.
    std::vector<std::string> removedInAfter;
    for (const std::string& address : RemovedAddresses(change.Before, out.Addresses))
    {
        const std::size_t before = FindAddress(change.Before, address);
        out.Removed.Insert(change.NextAddresses[before]);
        if (change.IndexInAfter[before] != kNoPart)
            removedInAfter.push_back(change.NextAddresses[before]);
    }
    out.MovedUnder.resize(change.After.Addresses.size());
    for (std::size_t before = 0; before < change.IndexInAfter.size(); ++before)
    {
        const std::string& next = change.NextAddresses[before];
        const bool isMoved = change.HasNewParent[before] || next != change.Before.Addresses[before];
        const auto removed = std::ranges::find_if(removedInAfter, [&next](const std::string& candidate)
                                                  { return IsAtOrUnder(next, candidate); });
        if (isMoved && change.IndexInAfter[before] != kNoPart && removed != removedInAfter.end())
            out.MovedUnder[change.IndexInAfter[before]] = *removed;
    }
    out.Members.resize(change.After.Addresses.size());
    out.IndexInBefore.assign(out.Described.size(), kNoPart);
    out.IndexInAfter.assign(out.Described.size(), kNoPart);
    for (std::size_t index = 0; index < out.Described.size(); ++index)
    {
        const ECS::EntityHandle entity = out.Described[index].Entity;
        if (out.Described[index].AddedOnInstance)
            continue;
        const std::size_t before = FindAddress(change.Before, out.Addresses[index]);
        const std::string& next = change.NextAddresses[before];
        const bool hasNewAddress = next != out.Addresses[index];
        const bool isLost = !out.FindRemovedFor(change, change.IndexInAfter[before]).empty();
        const std::size_t after = isLost ? kNoPart : change.IndexInAfter[before];
        out.IndexInBefore[index] = before;
        out.IndexInAfter[index] = after;
        if (after == kNoPart)
        {
            out.Lost.Insert(entity);
            continue;
        }
        out.Members[after] = entity;
        if (hasNewAddress || change.HasNewParent[before])
            out.Moved.push_back(index);
        if (!hasNewAddress)
            continue;
        out.Addresses[index] = next;
        world.AddComponentImmediate(entity, Components::MakeSceneEntityTag(JoinPath(instanceId, next)));
    }
    return out;
}

// Logs that the open scene loses `line` of the instance `instanceId`, which names the part at `address`. `reason` says
// what the line names and what became of it in the prefab `after`.
void LogLostOverride(const PrefabTemplate& after, std::string_view instanceId, std::string_view address,
                     std::string_view line, std::string_view reason)
{
    Logger::Log::Warning("Prefab {}: entity \"{}\": '{}' names {}",
                         PathToNativeUtf8(after.Path.filename()), JoinPath(instanceId, address), line, reason);
}

// The reason for an entity or a component `name` that the prefab does not have.
std::string NotInPrefabReason(std::string_view name, std::string_view kind)
{
    return std::format("\"{}\", which the prefab does not have. The open scene loses the line. To have it again, put the {} "
                       "back in the prefab. Then set the value again, or open the scene again before you save it.",
                       name, kind);
}

// The reason for the lost member at `before` of the old generation: the prefab does not have it, or has it under a part
// that the instance removes.
std::string LostMemberReason(const PrefabChange& change, const ChangingInstance& instance, std::size_t before)
{
    const std::string& address = change.Before.Addresses[before];
    if (change.IndexInAfter[before] == kNoPart)
        return NotInPrefabReason(address, "entity");
    const std::string& next = change.NextAddresses[before];
    const std::string now = next == address ? std::string() : std::format(", which is \"{}\" in the prefab now", next);
    return std::format("\"{}\"{}. This instance removes \"{}\", so the open scene loses the line.", address, now,
                       instance.FindRemovedFor(change, change.IndexInAfter[before]));
}

// Logs each line of the component of `schema` of `entity` that names a part of `lost`: a save wrote it `before` the
// change, and no save writes it `now`.
void LogLostLinesOf(const ECS::World& world, ECS::EntityHandle entity, const ISceneComponentSchema& schema,
                    const PrefabTemplate& after, const LostParts& lost, const SceneWriteContext& before,
                    const SceneWriteContext& now)
{
    std::vector<std::string> linesBefore;
    schema.Serialize(world, entity, before, linesBefore);
    std::vector<std::string> linesNow;
    schema.Serialize(world, entity, now, linesNow);

    const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity);
    const std::string id = tag ? std::string(tag->View()) : DescribeEntity(world, entity);
    for (const std::string& line : linesBefore)
    {
        const std::string* reason = lost.FindReason(line);
        if (reason && std::ranges::find(linesNow, line) == linesNow.end())
            LogLostOverride(after, id, {}, line, *reason);
    }
}

// LogLostLinesOf for each component in `world` that a save writes and that can name an entity.
void LogFieldsOfLostParts(const ECS::World& world, const PrefabTemplate& after, const LostParts& lost)
{
    if (lost.Ids.empty())
        return;
    const std::vector<ECS::EntityHandle> entities = world.GetAliveEntitiesSnapshot();
    // Each entity has its id, as in a save: a line can name more than one, or have the number of its place in a list.
    IdByEntity idsNow;
    for (const ECS::EntityHandle entity : entities)
    {
        if (const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity))
            idsNow.emplace(entity, tag->View());
    }
    IdByEntity idsBefore = idsNow;
    idsBefore.insert(lost.Ids.begin(), lost.Ids.end());
    SceneWriteContext before = SceneWriteContext::WithoutWorld();
    before.EntityTagById = &idsBefore;
    SceneWriteContext now = before;
    now.EntityTagById = &idsNow;
    for (const ECS::ComponentTypeId type : SceneSchemaRegistry::GetSavedComponentTypes())
    {
        const ISceneComponentSchema* schema = SceneSchemaRegistry::SchemaForComponentType(type);
        if (!schema || schema->LinesFollowComponentBytes())
            continue;
        for (const ECS::EntityHandle entity : entities)
        {
            if (schema->IsPresent(world, entity) && !world.HasComponent<Components::RuntimeOnlyEntity>(entity))
                LogLostLinesOf(world, entity, *schema, after, lost, before, now);
        }
    }
}

// Logs each override of the instance that names a part it loses, with the line that a save writes for it.
void LogLostOverrides(ECS::World& world, PrefabLibrary& library, std::string_view instanceId, const PrefabChange& change,
                      const ChangingInstance& instance, const SceneWriteContext& instanceCtx,
                      const SceneWriteContext& beforeCtx, SavedComponentSchemas& schemas)
{
    std::vector<ComponentText> instanceText;
    std::vector<ComponentText> beforeText;
    for (std::size_t index = 0; index < instance.Described.size(); ++index)
    {
        const PrefabInstanceEntity& entry = instance.Described[index];
        for (const PrefabOverride& override : entry.Overrides)
        {
            if (override.Kind == PrefabOverrideKind::RemovedChild &&
                change.IndexInAfter[FindAddress(change.Before, override.Field)] == kNoPart)
                LogLostOverride(change.After, instanceId, override.Field, "-entity " + override.Field,
                                NotInPrefabReason(override.Field, "entity"));
        }
        if (!entry.HasOverrides() || !instance.Lost.Contains(entry.Entity))
            continue;
        const std::size_t before = instance.IndexInBefore[index];
        CollectComparedText({world, entry.Entity, instanceCtx},
                            {library.GetWorld(), change.Before.Entities[before], beforeCtx}, {}, schemas,
                            instanceText, beforeText);
        std::string lines;
        WriteEntityOverrides(instance.Addresses[index], instanceText, instanceText, beforeText,
                             PrefabOverrideRecords::Get().Find(world, entry.Entity), lines);
        const std::string reason = LostMemberReason(change, instance, before);
        for (const std::string_view line : Split(lines, '\n'))
        {
            if (!line.empty())
                LogLostOverride(change.After, instanceId, instance.Addresses[index], line, reason);
        }
    }
}

// Logs each override of the member at `address` in a component that the prefab removes from it: the change of the prefab
// takes the component from the member too. The placement of the root is no override. The member's own lines of a
// component that it only keeps stay.
void LogLostComponentOverrides(const PrefabTemplate& after, std::string_view instanceId, const std::string& address,
                               const std::vector<ComponentText>& instanceText,
                               const std::vector<ComponentText>& beforeText, const std::vector<ComponentText>& afterText,
                               std::span<const std::string> recorded)
{
    for (const ComponentText& previous : beforeText)
    {
        const ComponentText* current = FindText(instanceText, previous.key);
        if (!current || FindText(afterText, previous.key) || (previous.type == 0 && current->type == 0) ||
            (address.empty() && IsPlacementComponent(previous.key)))
            continue;
        const std::vector<ComponentText> own{*current};
        std::string lines;
        WriteEntityOverrides(address, own, own, {previous}, recorded, lines);
        const std::string reason = NotInPrefabReason(Addressed(address, previous.token), "component");
        for (const std::string_view line : Split(lines, '\n'))
        {
            if (!line.empty())
                LogLostOverride(after, instanceId, address, line, reason);
        }
    }
}

// Gives `entity` each component of `after`, its prefab entity, that it keeps the values of: the file of the prefab says
// now which component the name means, or the name is clear since a reload. While the prefab keeps lines under the name
// too, those of `entity` belong to them. True when it changed the entity.
bool TakeComponentsOfPrefab(ECS::World& world, const SceneReadContext& context, ECS::EntityHandle entity,
                            const std::vector<ComponentText>& instance, const std::vector<ComponentText>& after)
{
    bool changed = false;
    for (const ComponentText& kept : instance)
    {
        const ComponentText* same = FindText(after, kept.key);
        if (kept.type != 0 || (same && same->type == 0))
            continue;
        if (const std::vector<const ComponentText*> meant = FindMeant(kept.key, after, instance); meant.size() == 1)
            changed = TakeKeptComponentsAs(world, entity, *meant.front()->schema, context) || changed;
    }
    return changed;
}

// The components of `texts` that the entity only keeps the lines of.
std::vector<ComponentText> KeptTexts(const std::vector<ComponentText>& texts)
{
    std::vector<ComponentText> kept;
    std::ranges::copy_if(texts, std::back_inserter(kept), [](const ComponentText& text) { return text.type == 0; });
    return kept;
}

// The components that the entity of `texts` has beside lines that it keeps under a name that can mean them.
std::vector<ECS::ComponentTypeId> ComponentsBesideLines(const std::vector<ComponentText>& texts)
{
    const std::vector<ComponentText> kept = KeptTexts(texts);
    std::vector<ECS::ComponentTypeId> beside;
    for (const ComponentText& text : texts)
    {
        const auto canMeanIt = [&text](const ComponentText& lines)
        { return SceneSchemaRegistry::CanMean(lines.key, text.type); };
        if (text.type != 0 && std::ranges::any_of(kept, canMeanIt))
            beside.push_back(text.type);
    }
    return beside;
}

// Logs each name in the new generation that can mean two or more components that the entity had in the old one: nothing
// says which one it is, so the open instances keep theirs.
void LogNamesOfSeveralComponents(const ECS::World& library, const PrefabChange& change)
{
    const ECS::UnresolvedComponentStore* store = library.TryGetUnresolvedComponents();
    if (!store)
        return;
    for (std::size_t before = 0; before < change.IndexInAfter.size(); ++before)
    {
        if (change.IndexInAfter[before] == kNoPart)
            continue;
        const ECS::EntityHandle entity = change.After.Entities[change.IndexInAfter[before]];
        const auto kept = store->Map().find(entity);
        const ECS::Archetype* archetype = library.GetEntityArchetype(change.Before.Entities[before]);
        if (kept == store->Map().end() || !archetype)
            continue;
        for (const ECS::PreservedComponent& component : kept->second)
        {
            const auto isMeant = [&library, entity, &component](ECS::ComponentTypeId type)
            { return UseOfKeptLines(library, entity, component.Name, type) == KeptLinesUse::Values; };
            if (std::ranges::count_if(archetype->GetSignature().GetComponents(), isMeant) > 1)
                Logger::Log::Warning("Prefab {}: '{}' does not say which component it is: {}. The open instances keep "
                                     "the components that they have. Write the full name in the prefab",
                                     PathToNativeUtf8(change.After.Path.filename()), component.Name,
                                     SceneSchemaRegistry::DescribeUnclearName(component.Name));
        }
    }
}

// Lists the parts of `instance` as the new generation does, after the lost members are gone. True when a row changed.
bool FollowPlacesInAfter(ECS::World& world, const ECS::World& libraryWorld, const PrefabChange& change,
                         const ChangingInstance& instance, std::span<const GainedMember> gained)
{
    const auto placeInAfter = [&libraryWorld, &change](std::size_t index)
    {
        const auto* place = libraryWorld.GetComponent<Components::HierarchyOrder>(change.After.Entities[index]);
        return place ? std::optional(place->order) : std::nullopt; // the root has none
    };
    std::vector<ChangedSibling> siblings;
    siblings.reserve(instance.Described.size() + gained.size());
    for (std::size_t index = 0; index < instance.Described.size(); ++index)
    {
        const PrefabInstanceEntity& entry = instance.Described[index];
        // How many pieces a generator makes must not change the places of the objects beside them.
        if (world.HasComponent<Components::RuntimeOnlyEntity>(entry.Entity))
            continue;
        if (entry.AddedOnInstance)
            siblings.push_back({entry.Entity});
        else if (const std::size_t after = instance.IndexInAfter[index]; after != kNoPart)
            siblings.push_back({entry.Entity, placeInAfter(after), change.HasNewParent[instance.IndexInBefore[index]]});
    }
    for (const GainedMember& member : gained)
        siblings.push_back({member.Clone, placeInAfter(member.TemplateIndex), true});
    return FollowPlacesOfPrefab(world, siblings);
}

// Gives the instance at `root` the change of its prefab. When the instance changed, returns true and appends its parts
// to `outChanged`; a part that the instance removes has an invalid entity. Adds the parts that it loses to `outLost`.
bool PropagateToInstance(ECS::World& world, PrefabLibrary& library, ECS::EntityHandle root, std::string_view instanceId,
                         const PrefabChange& change, Components::ParentRelationIndex& parentIndex,
                         std::vector<ECS::EntityHandle>& outChanged, LostParts& outLost)
{
    const PrefabTemplate& before = change.Before;
    const PrefabTemplate& after = change.After;
    ChangingInstance instance = DescribeForChange(world, library, root, instanceId, change, parentIndex);
    IdByEntity instanceTags;
    std::unordered_map<std::string, ECS::EntityHandle> entityByTag;
    std::vector<ECS::EntityHandle> membersInBefore(before.Addresses.size());
    for (std::size_t index = 0; index < instance.Described.size(); ++index)
    {
        if (instance.IndexInBefore[index] != kNoPart)
            membersInBefore[instance.IndexInBefore[index]] = instance.Described[index].Entity;
    }
    CollectInstanceTags(world, instance.Described, instanceTags, entityByTag);
    // Another part can have the address of a lost member now: one that moves there, or one that the prefab gains.
    for (const ECS::EntityHandle lost : instance.Lost)
        entityByTag.erase(instanceTags[lost]);
    for (const std::size_t index : instance.Moved)
        entityByTag[instanceTags[instance.Described[index].Entity]] = instance.Described[index].Entity;
    const std::vector<GainedMember> gained =
        AddGainedMembers(world, library, root, instanceId, change, parentIndex, instance, entityByTag, outLost.Found);
    // The members are complete now, so each part of `after` without one is a part that the instance does not get.
    const IdByEntity beforeTags =
        TagsOfParts(before, change.NextAddresses, membersInBefore, instanceId, instanceTags);
    const IdByEntity afterTags = TagsOfParts(after, after.Addresses, instance.Members, instanceId, instanceTags);
    for (const std::size_t index : instance.Moved)
    {
        const std::size_t parent = change.ParentInAfter[instance.IndexInAfter[index]];
        if (parent != kNoPart && instance.Members[parent].IsValid())
            world.GetComponentForWrite<Components::Parent>(instance.Described[index].Entity)->Entity =
                instance.Members[parent];
    }

    LineContexts contexts(world, before.Path);
    contexts.Save.KeepMissingIdentity = true;
    contexts.Load.EntityIdMap = &entityByTag;
    SceneWriteContext instanceCtx = contexts.Save;
    instanceCtx.EntityTagById = &instanceTags;
    SceneWriteContext beforeCtx = contexts.Save;
    beforeCtx.EntityTagById = &beforeTags;
    SceneWriteContext afterCtx = beforeCtx;
    afterCtx.EntityTagById = &afterTags;

    SavedComponentSchemas schemas;
    std::vector<ComponentText> instanceText;
    std::vector<ComponentText> beforeText;
    std::vector<ComponentText> afterText;
    // A clone's entity fields name the copy it came from: read them again by identity, so that they name
    // the members of this instance.
    for (const GainedMember& member : gained)
    {
        CollectComponentText(world, member.Clone, instanceCtx, schemas, instanceText);
        const ECS::EntityHandle afterEntity = after.Entities[member.TemplateIndex];
        CollectComponentText(library.GetWorld(), afterEntity, afterCtx, schemas, afterText);
        ApplyClonedEntityFields(world, contexts.Load, member.Clone, instanceText, afterText,
                                {library.GetWorld(), afterEntity, afterCtx});
    }
    LogLostOverrides(world, library, instanceId, change, instance, instanceCtx, beforeCtx, schemas);
    for (std::size_t index = 0; index < instance.Described.size(); ++index)
    {
        const ECS::EntityHandle entity = instance.Described[index].Entity;
        if (!instance.Lost.Contains(entity))
            continue;
        outLost.Ids.emplace(entity, instanceTags[entity]);
        outLost.Reasons.emplace(instanceTags[entity],
                                LostMemberReason(change, instance, instance.IndexInBefore[index]));
    }
    bool changed = !gained.empty() || !instance.Moved.empty();
    for (std::size_t index = 0; index < instance.Described.size(); ++index)
    {
        if (instance.IndexInAfter[index] == kNoPart)
            continue;
        const ECS::EntityHandle entity = instance.Described[index].Entity;
        CollectComponentText(world, entity, instanceCtx, schemas, instanceText);
        const ECS::EntityHandle beforeEntity = before.Entities[instance.IndexInBefore[index]];
        const ECS::EntityHandle afterEntity = after.Entities[instance.IndexInAfter[index]];
        CollectComponentText(library.GetWorld(), beforeEntity, beforeCtx, schemas, beforeText);
        CollectComponentText(library.GetWorld(), afterEntity, afterCtx, schemas, afterText);
        if (TakeComponentsOfPrefab(world, contexts.Load, entity, instanceText, afterText))
        {
            CollectComponentText(world, entity, instanceCtx, schemas, instanceText);
            changed = true;
        }
        const std::vector<ECS::ComponentTypeId> beside = ComponentsBesideLines(beforeText);
        NameKeptComponents(library.GetWorld(), beforeEntity, beforeCtx, schemas, afterText, instanceText, beforeText);
        // The lines of the new generation are the same lines, so they are for no component that the old one had beside
        // them. These components go to the end of the text, out of the next two steps.
        const auto isNotBeside = [&beside](const ComponentText& text)
        { return std::ranges::find(beside, text.type) == beside.end(); };
        const auto firstBeside = std::ranges::stable_partition(beforeText, isNotBeside).begin();
        // Only the old generation says which component the prefab means now: the instance can have added its own one.
        NameKeptComponents(library.GetWorld(), afterEntity, afterCtx, schemas, {beforeText.begin(), firstBeside},
                           KeptTexts(instanceText), afterText);
        // The new generation keeps lines that can be the values of this component, so the prefab did not lose it.
        const auto isKept = [&library, afterEntity, &afterText](const ComponentText& previous)
        {
            return previous.type != 0 && !FindText(afterText, previous.key) &&
                   KeepsValuesOf(library.GetWorld(), afterEntity, previous.type);
        };
        beforeText.erase(std::remove_if(beforeText.begin(), firstBeside, isKept), firstBeside);
        LogLostComponentOverrides(after, instanceId, instance.Addresses[index], instanceText, beforeText, afterText,
                                  PrefabOverrideRecords::Get().Find(world, entity));
        changed = PropagateToMember(world, contexts.Load, entity, instance.Addresses[index].empty(), instanceText,
                                    beforeText, afterText, {library.GetWorld(), afterEntity, afterCtx}, outLost,
                                    [&](std::string_view key)
                                    {
                                        return LinksToObjectOutside(world, entity, key, instanceId, instanceCtx,
                                                                    {library.GetWorld(), beforeEntity, beforeCtx}, schemas);
                                    }) ||
                  changed;
    }
    changed = RemoveLostMembers(world, instanceId, after, instance.Lost, instance.Described, instance.Addresses) || changed;
    changed = FollowPlacesInAfter(world, library.GetWorld(), change, instance, gained) || changed;
    if (changed)
        outChanged.insert(outChanged.end(), instance.Members.begin(), instance.Members.end());
    return changed;
}

// The id on the section header line `header` ("[entity id=\"lid\" ...]"), or empty.
std::string_view HeaderId(std::string_view header)
{
    constexpr std::string_view kId = "id=\"";
    const std::size_t begin = header.find(kId);
    if (begin == std::string_view::npos)
        return {};
    const std::size_t end = header.find('"', begin + kId.size());
    return end == std::string_view::npos ? std::string_view() : header.substr(begin + kId.size(), end - begin - kId.size());
}

bool IsSectionHeader(std::string_view line)
{
    return TrimWhitespaceView(line).starts_with('[');
}

// The component name of a body line, "Combat::Health" of "Combat::Health.Value = 3": a component without fields has a
// line of its own with only the name.
std::string_view ComponentNameOf(std::string_view line)
{
    const std::string_view key = PrefabOverrideRecords::LineKey(line);
    const std::size_t dot = key.find('.');
    return key.substr(0, dot);
}

// The lines of one section of a scene file: the header at Header, the body up to End.
struct SectionLines
{
    std::vector<std::string> Lines;
    std::size_t Header = 0;
    std::size_t End = 0;

    // False when `headerLine` (1-based) is no section header of `text`.
    bool Read(const std::string& text, int headerLine)
    {
        for (std::string_view line : Split(text, '\n'))
            Lines.emplace_back(line);
        if (!Lines.empty() && Lines.back().empty())
            Lines.pop_back();
        if (headerLine < 1 || static_cast<std::size_t>(headerLine) > Lines.size() ||
            !IsSectionHeader(Lines[headerLine - 1]))
            return false;
        Header = static_cast<std::size_t>(headerLine - 1);
        End = Header + 1;
        while (End < Lines.size() && !IsSectionHeader(Lines[End]))
            ++End;
        return true;
    }

    // Puts `line` in place of the body line with its key, or after the last body line.
    void Set(const std::string& line)
    {
        const std::string_view key = PrefabOverrideRecords::LineKey(line);
        for (std::size_t index = Header + 1; index < End; ++index)
        {
            if (EqualsIgnoreCase(PrefabOverrideRecords::LineKey(Lines[index]), key))
            {
                Lines[index] = line;
                return;
            }
        }
        std::size_t at = End;
        while (at > Header + 1 && TrimWhitespaceView(Lines[at - 1]).empty())
            --at;
        Lines.insert(Lines.begin() + static_cast<std::ptrdiff_t>(at), line);
        ++End;
    }

    // Removes every body line of the component `token` whose field is one of `formFields`.
    void RemoveForm(std::string_view token, std::span<const std::string_view> formFields)
    {
        for (std::size_t index = End; index-- > Header + 1;)
        {
            if (IsFormKey(PrefabOverrideRecords::LineKey(Lines[index]), token, formFields))
            {
                Lines.erase(Lines.begin() + static_cast<std::ptrdiff_t>(index));
                --End;
            }
        }
    }

    // Takes out the line that switches the component `token` off. The name stays when the component has no other line,
    // so the entity keeps it. False when the section has no such line.
    bool SwitchOn(std::string_view token)
    {
        constexpr std::string_view kSwitchField = "enabled";
        const std::size_t end = End;
        RemoveForm(token, std::span(&kSwitchField, 1));
        if (End == end)
            return false;
        const auto body = std::span(Lines).subspan(Header + 1, End - Header - 1);
        if (std::ranges::none_of(body, [token](const std::string& line)
                                 { return EqualsIgnoreCase(ComponentNameOf(line), token); }))
            Set(std::string(token));
        return true;
    }

    // Removes the lines of the component of `schema` that a load does not read, because the section also has newer ones
    // (IsOlderBlock), and returns them. Under one name, the last line of a field would win.
    std::vector<std::string> TakeOlderLines(const ISceneComponentSchema& schema)
    {
        std::vector<SceneDoc::ComponentProps> blocks;
        for (std::size_t index = Header + 1; index < End; ++index)
            blocks.emplace_back().name = ComponentNameOf(Lines[index]);
        std::vector<std::string> taken;
        for (std::size_t index = End; index-- > Header + 1;)
        {
            const SceneDoc::ComponentProps& block = blocks[index - Header - 1];
            const ISceneComponentSchema* named = SceneSchemaRegistry::Find(block.name);
            if (!named || named->GetOwnedComponentType() != schema.GetOwnedComponentType() ||
                !IsOlderBlock(blocks, block, schema))
                continue;
            taken.emplace_back(TrimWhitespaceView(Lines[index]));
            Lines.erase(Lines.begin() + static_cast<std::ptrdiff_t>(index));
            --End;
        }
        std::ranges::reverse(taken);
        return taken;
    }

    // Gives each body line of the component `component` of `entity`, the prefab entity of this section, the name that a
    // save writes now: a file from before a change of the short names of the game has another one, and a line is found
    // by its name. Lines that the entity keeps beside the component are not of the component.
    void UsePresentName(const ComponentText& component, const ECS::World& world, ECS::EntityHandle entity)
    {
        for (std::size_t index = Header + 1; index < End; ++index)
        {
            const std::string name(ComponentNameOf(Lines[index]));
            if (!EqualsIgnoreCase(name, component.token) && SceneSchemaRegistry::CanMean(name, component.type) &&
                UseOfKeptLines(world, entity, name, component.type) != KeptLinesUse::OutOfDate)
                Lines[index].replace(Lines[index].find(name), name.size(), component.token);
        }
    }

    // Whether a body line of the component `token` holds one of `formFields` that `lines` has no line for: the
    // section holds that value in another form than `lines`.
    bool HoldsOtherForm(std::string_view token, std::span<const std::string_view> formFields,
                        const std::vector<std::string>& lines) const
    {
        for (std::size_t index = Header + 1; index < End; ++index)
        {
            const std::string_view key = PrefabOverrideRecords::LineKey(Lines[index]);
            if (IsFormKey(key, token, formFields) && !FindLine(lines, key))
                return true;
        }
        return false;
    }

    // Removes every body line of the component `token`.
    void RemoveComponent(std::string_view token)
    {
        for (std::size_t index = End; index-- > Header + 1;)
        {
            if (EqualsIgnoreCase(ComponentNameOf(Lines[index]), token))
            {
                Lines.erase(Lines.begin() + static_cast<std::ptrdiff_t>(index));
                --End;
            }
        }
    }

    std::string Join() const
    {
        std::string text;
        for (const std::string& line : Lines)
            text.append(line).append(1, '\n');
        return text;
    }
};

// The identities the prefab file `fileIndex` of `prefab` gives its entities, by instance entity: the
// id on the header that authors each member in that file.
FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> CollectFileIds(
    ECS::World& world, ECS::EntityHandle root, PrefabLibrary& library, const PrefabTemplate& prefab,
    Components::ParentRelationIndex& parentIndex, std::uint32_t fileIndex, const std::vector<std::string>& fileLines)
{
    std::vector<PrefabInstanceEntity> described;
    std::vector<std::string> addresses;
    DescribePrefabInstanceAgainst(world, root, library, prefab, parentIndex, described, addresses);
    FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> ids;
    for (std::size_t entryIndex = 0; entryIndex < described.size(); ++entryIndex)
    {
        const PrefabInstanceEntity& entry = described[entryIndex];
        const std::size_t index =
            entry.AddedOnInstance ? prefab.Addresses.size() : FindAddress(prefab, addresses[entryIndex]);
        if (index == prefab.Addresses.size())
            continue;
        const PrefabTemplate::Origin& origin = prefab.Origins[index];
        if (origin.File == fileIndex && origin.Line >= 1 && static_cast<std::size_t>(origin.Line) <= fileLines.size())
            ids[entry.Entity] = std::string(HeaderId(fileLines[origin.Line - 1]));
    }
    return ids;
}

// The parts of each instance that was asked for, or no value when the world does not hold the prefab of the instance.
using PartsByInstance =
    FastHashMap<ECS::EntityHandle, std::optional<FlatSet<ECS::EntityHandle>>, ECS::EntityHandleHash>;

// Whether `instance` is a part of the instance `owner` above it, by the rule of a save.
bool IsPartOf(ECS::World& world, const PrefabLibrary& library, ECS::EntityHandle owner, ECS::EntityHandle instance,
              Components::ParentRelationIndex& parentIndex, PartsByInstance& partsOf)
{
    const auto* tag = world.GetComponent<Components::SceneEntityTag>(instance);
    if (!tag || !IsMemberTag(tag->View()))
        return false;
    const auto [at, isNew] = partsOf.try_emplace(owner);
    std::optional<FlatSet<ECS::EntityHandle>>& parts = at->second;
    const GUID source = world.GetComponent<Components::PrefabInstance>(owner)->Source;
    if (const PrefabTemplate* shown = isNew ? library.FindShown(world, source) : nullptr)
    {
        parts.emplace();
        for (const PrefabInstanceEntity& entry : FindPrefabInstanceMembers(world, owner, *shown, parentIndex).Entities)
        {
            if (!entry.AddedOnInstance)
                parts->Insert(entry.Entity);
        }
    }
    // Without the prefab of `owner`, the id is all that is known: it can be the id of a part.
    return !parts || parts->Contains(instance);
}

// True when the instance at `root` is a part of another one, which gives it each change of its prefab. As in a save,
// the nearest instance above it that is no part itself decides. The id does not: each id in a subscene and in an added
// scene has a dot too.
bool IsPartOfAnotherInstance(ECS::World& world, const PrefabLibrary& library, ECS::EntityHandle root,
                             Components::ParentRelationIndex& parentIndex, PartsByInstance& partsOf)
{
    std::vector<ECS::EntityHandle> above;
    for (ECS::EntityHandle at = FindEnclosingInstance(world, root);
         at.IsValid() && above.size() < Components::kMaxHierarchyDepth; at = FindEnclosingInstance(world, at))
        above.push_back(at);
    if (above.empty())
        return false;
    ECS::EntityHandle owner = above.back();
    for (std::size_t index = above.size() - 1; index-- > 0;)
    {
        if (!IsPartOf(world, library, owner, above[index], parentIndex, partsOf))
            owner = above[index];
    }
    return IsPartOf(world, library, owner, root, parentIndex, partsOf);
}

} // namespace

ECS::EntityHandle FindOutermostRoot(const ECS::World& world, ECS::EntityHandle entity)
{
    ECS::EntityHandle root;
    for (ECS::EntityHandle at = entity; at.IsValid() && world.IsValid(at);)
    {
        if (world.GetComponent<Components::PrefabInstance>(at))
            root = at;
        const auto* parent = world.GetComponent<Components::Parent>(at);
        at = parent ? parent->Entity : ECS::EntityHandle{};
    }
    return root;
}

ECS::EntityHandle FindEnclosingInstance(const ECS::World& world, ECS::EntityHandle entity)
{
    // A limit, because parents can form a loop.
    for (std::size_t depth = 0; depth < Components::kMaxHierarchyDepth; ++depth)
    {
        const auto* parent = world.GetComponent<Components::Parent>(entity);
        if (!parent || !parent->Entity.IsValid())
            break;
        entity = parent->Entity;
        if (world.GetComponent<Components::PrefabInstance>(entity))
            return entity;
    }
    return {};
}

std::vector<ECS::EntityHandle> FindInstancesToChange(ECS::World& world, const PrefabLibrary& library,
                                                    Components::ParentRelationIndex& parentIndex)
{
    std::vector<ECS::EntityHandle> roots;
    world.Query<ECS::Read<Components::PrefabInstance>, ECS::Read<Components::SceneEntityTag>>()
        .IncludeDisabled()
        .Each(
            [&roots, &library, &world](ECS::EntityHandle entity, const Components::PrefabInstance& marker,
                                       const Components::SceneEntityTag&)
            {
                const PrefabTemplate* shown = library.FindShown(world, marker.Source);
                if (shown && shown != library.FindByGuid(marker.Source))
                    roots.push_back(entity);
            });
    PartsByInstance partsOf;
    std::erase_if(roots, [&](ECS::EntityHandle root)
                  { return IsPartOfAnotherInstance(world, library, root, parentIndex, partsOf); });
    return roots;
}

bool PropagatePrefabGeneration(ECS::World& world, PrefabLibrary& library, std::span<const ECS::EntityHandle> instances,
                               const PrefabTemplate& before, const PrefabTemplate& after,
                               Components::ParentRelationIndex& parentIndex)
{
    if (after.Source.IsNull())
        return false;
    std::vector<std::pair<ECS::EntityHandle, std::string>> roots;
    for (const ECS::EntityHandle instance : instances)
    {
        // Not by the GUID of `after`: a moved prefab has two.
        if (library.FindByGuid(world.GetComponent<Components::PrefabInstance>(instance)->Source) == &after)
            roots.emplace_back(instance, world.GetComponent<Components::SceneEntityTag>(instance)->View());
    }
    if (roots.empty())
        return false;
    TakeMissingAssetPaths(world, library.GetWorld());
    const PrefabChange change = CompareGenerations(library.GetWorld(), before, after);
    LogNamesOfSeveralComponents(library.GetWorld(), change);
    bool changed = false;
    std::vector<ECS::EntityHandle> members;
    LostParts lost;
    for (const auto& [root, instanceId] : roots)
        changed = PropagateToInstance(world, library, root, instanceId, change, parentIndex, members, lost) || changed;
    LogFieldsOfLostParts(world, after, lost);
    std::erase_if(members, [&world](ECS::EntityHandle member) { return !world.IsValid(member); });
    if (!members.empty())
    {
        // As a scene load does, hold the prefabs that the PrefabRef fields of the changed instances name.
        const LineContexts contexts(world, after.Path);
        HoldReferencedPrefabs(library, world, contexts.Options, members);
    }
    return changed;
}

bool RevertPrefabOverride(ECS::World& world, ECS::EntityHandle entity, const PrefabOverride& prefabOverride,
                          std::vector<PrefabOverrideTarget>& outForgottenRecords, std::string& outError)
{
    EngineCore& engine = EngineCore::GetInstance();
    PrefabLibrary* library = engine.TryGetPrefabLibrary();
    assert(ScriptingAbi::IsMainThreadOutsideJobFor(engine) && "Scene::RevertPrefabOverride runs on the main thread only");
    const PrefabTemplate* prefab = nullptr;
    PrefabMember member;
    Components::ParentRelationIndex parentIndex;
    if (!library || !FindMember(world, entity, *library, parentIndex, prefab, member, outError))
        return false;

    if (prefabOverride.Kind == PrefabOverrideKind::AddedComponent)
    {
        RemoveComponent(world, entity, prefabOverride.Component);
        PrefabOverrideRecords::Get().Forget(world, entity, prefabOverride.Component, {});
        return true;
    }
    if (prefabOverride.Kind != PrefabOverrideKind::Field && prefabOverride.Kind != PrefabOverrideKind::RemovedComponent)
    {
        outError = "Only a field, an added component and a removed component revert from the Inspector.";
        return false;
    }

    TakeMissingAssetPaths(world, library->GetWorld());
    LineContexts contexts(world, prefab->Path);
    contexts.Load.EntityIdMap = &member.EntityByTag;
    SceneWriteContext templateCtx = contexts.Save;
    templateCtx.EntityTagById = &member.TemplateTags;
    std::vector<ComponentText> instanceText;
    std::vector<ComponentText> templateText;
    SavedComponentSchemas schemas;
    const ComparedEntity templateEntity{library->GetWorld(), prefab->Entities[member.TemplateIndex], templateCtx};
    CollectComparedText({world, entity, contexts.Save}, templateEntity, {}, schemas, instanceText, templateText);

    const ComponentText* component = FindText(templateText, ToLowerAscii(prefabOverride.Component));
    if (!component)
    {
        outError = NotInPrefab(prefabOverride);
        return false;
    }
    const std::string* line = FindLine(component->lines, component->token + "." + prefabOverride.Field);
    // The prefab keeps only the lines of its file, so it can have none for a field that the instance has a line for.
    const bool hasOwnLine = component->type == 0 && prefabOverride.Kind == PrefabOverrideKind::Field &&
                            HasLineOf(KeptUnder(world, entity, component->token), prefabOverride.Field);
    if (component->type == 0 && (line || hasOwnLine || prefabOverride.Kind == PrefabOverrideKind::RemovedComponent))
    {
        PrefabOverrideRecords& records = PrefabOverrideRecords::Get();
        KeepLines(world, entity, component->token, KeptLinesOfPrefab(contexts.Load, templateEntity, component->token),
                  OwnKeptLines(world, entity, component->token, component, records.Find(world, entity),
                               prefabOverride.Field));
        if (prefabOverride.Kind == PrefabOverrideKind::Field)
            records.Forget(world, entity, component->token, prefabOverride.Field);
        return true;
    }
    if (prefabOverride.Kind == PrefabOverrideKind::RemovedComponent)
    {
        ApplyLines(world, contexts.Load, entity, component->token, component->lines);
        return true;
    }
    const std::span<const std::string_view> formFields = FormFieldsOf(component->token);
    if (!line && IsFormField(formFields, prefabOverride.Field))
    {
        // The prefab holds the value in another form: the entity takes the prefab's whole form.
        ApplyLines(world, contexts.Load, entity, component->token, FormLines(*component, formFields));
        for (const std::string_view formField : formFields)
            ForgetFormRecord(world, entity, component->token, formField, prefabOverride, outForgottenRecords);
        return true;
    }
    if (!line)
    {
        outError = NotInPrefab(prefabOverride);
        return false;
    }
    ApplyLines(world, contexts.Load, entity, component->token, std::span(line, 1));
    PrefabOverrideRecords::Get().Forget(world, entity, component->token, prefabOverride.Field);
    return true;
}

std::vector<PrefabOverrideTarget> RecordPrefabOverrides(const ECS::World& world,
                                                        std::span<const PrefabOverrideTarget> targets)
{
    PrefabOverrideRecords& records = PrefabOverrideRecords::Get();
    std::vector<PrefabOverrideTarget> recorded;
    for (const PrefabOverrideTarget& target : targets)
        if (target.Override.Kind == PrefabOverrideKind::Field &&
            records.Record(world, target.Entity, target.Override.Component, target.Override.Field))
            recorded.push_back(target);
    return recorded;
}

std::vector<PrefabOverrideTarget> ForgetPrefabOverrides(const ECS::World& world,
                                                        std::span<const PrefabOverrideTarget> targets)
{
    PrefabOverrideRecords& records = PrefabOverrideRecords::Get();
    std::vector<PrefabOverrideTarget> forgotten;
    for (const PrefabOverrideTarget& target : targets)
        if (target.Override.Kind == PrefabOverrideKind::Field &&
            records.Forget(world, target.Entity, target.Override.Component, target.Override.Field))
            forgotten.push_back(target);
    return forgotten;
}

void CopyPrefabOverrideRecords(const ECS::World& world, ECS::EntityHandle from, ECS::EntityHandle to)
{
    PrefabOverrideRecords::Get().Copy(world, from, to);
}

PrefabTemplateEntity FindPrefabTemplateEntity(ECS::World& world, ECS::EntityHandle entity)
{
    EngineCore& engine = EngineCore::GetInstance();
    PrefabLibrary* library = engine.TryGetPrefabLibrary();
    assert(ScriptingAbi::IsMainThreadOutsideJobFor(engine) &&
           "Scene::FindPrefabTemplateEntity runs on the main thread only");
    const PrefabTemplate* prefab = nullptr;
    PrefabMember member;
    std::string error;
    Components::ParentRelationIndex parentIndex;
    if (!library || !FindMember(world, entity, *library, parentIndex, prefab, member, error))
        return {};
    return {&library->GetWorld(), prefab->Entities[member.TemplateIndex]};
}

PrefabTemplateEntity FindPrefabTemplateEntityAt(ECS::World& world, ECS::EntityHandle entity, std::string_view address)
{
    EngineCore& engine = EngineCore::GetInstance();
    PrefabLibrary* library = engine.TryGetPrefabLibrary();
    assert(ScriptingAbi::IsMainThreadOutsideJobFor(engine) &&
           "Scene::FindPrefabTemplateEntityAt runs on the main thread only");
    const ECS::EntityHandle root = FindOutermostRoot(world, entity);
    const auto* marker = root.IsValid() ? world.GetComponent<Components::PrefabInstance>(root) : nullptr;
    const PrefabTemplate* prefab = library && marker ? library->FindByGuid(marker->Source) : nullptr;
    if (!prefab)
        return {};
    const std::size_t index = FindAddress(*prefab, address);
    if (index >= prefab->Entities.size())
        return {};
    return {&library->GetWorld(), prefab->Entities[index]};
}

namespace
{

// One target of an apply, with the prefab entity it names.
struct PlannedApply
{
    const PrefabTemplate* Prefab = nullptr;
    PrefabMember Member;
    const PrefabOverride* Override = nullptr;
    std::filesystem::path File;
    int Line = 0;
    // The file held the field in another form, so the apply wrote the entity's whole form (GetFormFields).
    bool WroteWholeForm = false;
    // The lines of the component that the apply took out of the file (SectionLines::TakeOlderLines).
    std::vector<std::string> OlderLines;
};

// A prefab file that an apply writes: its text on disk, and its text with the overrides put in so far.
struct PendingPrefabFile
{
    std::filesystem::path File;
    std::string Before;
    std::string Text;
};

// Whether `line` of `component`, a component of `entity`, has an id that only the scene file knows. A save of a loaded
// component writes such an id for a kept link, and in the text of a value that the load could not read.
bool HasIdOfTheScene(const ECS::World& world, ECS::EntityHandle entity, const ComponentText& component,
                     std::string_view line)
{
    const auto isInLine = [line](const auto& named) { return ECS::HasNamedId(line, named.first); };
    if (std::ranges::any_of(component.namedEntities, isInLine))
        return true;
    std::string_view field;
    std::string_view value;
    if (!SplitComponentLine(line, component.token, field, value))
        return false;
    if (HasFileId(value))
        return true;
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    const std::vector<ECS::PreservedField>* kept = store ? store->FieldsFor(entity) : nullptr;
    return kept && std::ranges::any_of(*kept, [&](const ECS::PreservedField& link)
    {
        return link.TypeId == component.type && EqualsIgnoreCase(link.Field, field) &&
               std::ranges::any_of(link.NamedEntities, isInLine);
    });
}

// Why an apply does not write `target` ("Health Value") of a component that the scene only keeps the lines of.
std::string KeptLineRefusal(const std::string& target)
{
    return std::format("Cannot apply {} to the prefab: the scene only keeps the text of this component. Load its "
                       "module, or write its full name in the scene, then apply again.",
                       target);
}

// The same for a loaded component, whose `line` has an id of the scene file.
std::string FileIdRefusal(const std::string& target, std::string_view line)
{
    return std::format("Cannot apply {} to the prefab: the line '{}' has an id that only the scene file knows. Set the "
                       "field in the Inspector, then apply again.",
                       target, line);
}

// Puts the override of `planned` into `text`, the text of the file that authors its entity, and sets
// `planned.WroteWholeForm` and `planned.OlderLines`.
bool PutOverrideInText(ECS::World& world, PrefabLibrary& library, Components::ParentRelationIndex& parentIndex,
                       PlannedApply& planned, std::string& text, std::string& outError)
{
    const PrefabOverride& prefabOverride = *planned.Override;
    const PrefabMember& member = planned.Member;
    const PrefabTemplate& prefab = *planned.Prefab;
    SectionLines section;
    if (!section.Read(text, planned.Line))
    {
        outError = std::format("Cannot read the prefab {}. Check that the file exists and is not locked.",
                               PathToNativeUtf8(planned.File.filename()));
        return false;
    }

    // The entity fields write as the identities the prefab file gives its entities.
    const FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> fileIds = CollectFileIds(
        world, member.Root, library, prefab, parentIndex, prefab.Origins[member.TemplateIndex].File, section.Lines);
    LineContexts contexts(world, planned.File);
    SceneWriteContext instanceCtx = contexts.Save;
    instanceCtx.EntityTagById = &fileIds;
    SceneWriteContext templateCtx = contexts.Save;
    templateCtx.EntityTagById = &member.TemplateTags;
    templateCtx.Unresolved = library.GetWorld().TryGetUnresolvedComponents();
    SavedComponentSchemas schemas;
    std::vector<ComponentText> instanceText;
    std::vector<ComponentText> templateText;
    CollectComparedText({world, member.Entity, instanceCtx},
                        {library.GetWorld(), prefab.Entities[member.TemplateIndex], templateCtx}, {}, schemas,
                        instanceText, templateText);

    const std::string key = ToLowerAscii(prefabOverride.Component);
    const ComponentText* instanceComponent = FindText(instanceText, key);
    const ComponentText* templateComponent = FindText(templateText, key);
    if (templateComponent && templateComponent->type != 0)
    {
        planned.OlderLines = section.TakeOlderLines(*templateComponent->schema);
        section.UsePresentName(*templateComponent, library.GetWorld(), prefab.Entities[member.TemplateIndex]);
    }
    switch (prefabOverride.Kind)
    {
        case PrefabOverrideKind::Field:
        {
            const std::string* line =
                instanceComponent ? FindLine(instanceComponent->lines, instanceComponent->token + "." + prefabOverride.Field)
                                  : nullptr;
            if (!line || !templateComponent)
            {
                outError = NotInPrefab(prefabOverride);
                return false;
            }
            // The text is right in the scene file only: it can have an id of the scene or a path from its folder.
            if (instanceComponent->type == 0)
            {
                outError = KeptLineRefusal(IdentifierToWords(prefabOverride.Component) + " " +
                                           IdentifierToWords(prefabOverride.Field));
                return false;
            }
            if (IsSwitchedByTag(*instanceComponent) && *line == SwitchLine(instanceComponent->token, true))
            {
                if (section.SwitchOn(instanceComponent->token))
                    break;
                outError = std::format("Cannot apply {} to the prefab: {} does not switch the component off. A prefab "
                                       "that is made from it does. Switch the component on there.",
                                       IdentifierToWords(prefabOverride.Component) + " " +
                                           IdentifierToWords(prefabOverride.Field),
                                       PathToNativeUtf8(planned.File.filename()));
                return false;
            }
            // When the file holds the value in another form, the instance's whole form replaces the file's.
            const std::span<const std::string_view> formFields = FormFieldsOf(instanceComponent->token);
            const bool writesWholeForm =
                IsFormField(formFields, prefabOverride.Field) &&
                section.HoldsOtherForm(instanceComponent->token, formFields, instanceComponent->lines);
            const std::vector<std::string> newLines =
                writesWholeForm ? FormLines(*instanceComponent, formFields) : std::vector<std::string>{*line};
            for (const std::string& newLine : newLines)
            {
                if (HasIdOfTheScene(world, member.Entity, *instanceComponent, newLine))
                {
                    outError = FileIdRefusal(IdentifierToWords(prefabOverride.Component) + " " +
                                                 IdentifierToWords(prefabOverride.Field),
                                             newLine);
                    return false;
                }
            }
            if (writesWholeForm)
                section.RemoveForm(instanceComponent->token, formFields);
            for (const std::string& newLine : newLines)
                section.Set(newLine);
            planned.WroteWholeForm = writesWholeForm;
            break;
        }
        case PrefabOverrideKind::AddedComponent:
        {
            if (!instanceComponent)
            {
                outError = std::format("The entity does not have {}.", IdentifierToWords(prefabOverride.Component));
                return false;
            }
            std::vector<std::string> newLines = instanceComponent->lines;
            if (IsSwitchedByTag(*instanceComponent))
                std::erase(newLines, SwitchLine(instanceComponent->token, true)); // a prefab file has none
            if (newLines.empty())
                newLines.push_back(instanceComponent->token);
            for (const std::string& line : newLines)
            {
                if (HasIdOfTheScene(world, member.Entity, *instanceComponent, line))
                {
                    const std::string target = IdentifierToWords(prefabOverride.Component);
                    outError = instanceComponent->type == 0 ? KeptLineRefusal(target) : FileIdRefusal(target, line);
                    return false;
                }
                section.Set(line);
            }
            break;
        }
        case PrefabOverrideKind::RemovedComponent:
            if (!templateComponent)
            {
                outError = NotInPrefab(prefabOverride);
                return false;
            }
            // A prefab entity without a Name line takes its id as its name.
            if (key == "name")
            {
                outError = "Every prefab entity has a name, so the prefab cannot remove Name. Use Revert to restore the name.";
                return false;
            }
            section.RemoveComponent(templateComponent->token);
            break;
        case PrefabOverrideKind::RemovedChild:
            break;
    }
    text = section.Join();
    return true;
}

// Edits a file's sections bottom first: an edit changes the line count of its own section only, so each header
// stays at the line the template read it at.
bool IsEditedBefore(const PlannedApply& a, const PlannedApply& b)
{
    return a.File != b.File ? a.File < b.File : a.Line > b.Line;
}

// ApplyPrefabOverrides, which turns a std::bad_alloc of this function into an error. `outEdits` has the edit of each
// file that is written, also when the function throws.
bool ApplyPrefabOverridesInSteps(ECS::World& world, std::span<const PrefabOverrideTarget> targets,
                                 std::vector<PrefabFileEdit>& outEdits,
                                 std::vector<PrefabOverrideTarget>& outForgottenRecords, std::string& outError)
{
    EngineCore& engine = EngineCore::GetInstance();
    PrefabLibrary* library = engine.TryGetPrefabLibrary();
    assert(ScriptingAbi::IsMainThreadOutsideJobFor(engine) && "Scene::ApplyPrefabOverrides runs on the main thread only");
    if (!library)
    {
        outError = "Scene::ApplyPrefabOverrides needs an initialized engine: call EngineCore::Initialize first.";
        return false;
    }
    library->FollowMovedFiles();
    Components::ParentRelationIndex parentIndex;
    std::vector<PlannedApply> plan;
    plan.reserve(targets.size());
    for (const PrefabOverrideTarget& target : targets)
    {
        PlannedApply& planned = plan.emplace_back();
        if (!FindMember(world, target.Entity, *library, parentIndex, planned.Prefab, planned.Member, outError))
            return false;
        if (target.Override.Kind == PrefabOverrideKind::RemovedChild)
        {
            outError = "Only a field, an added component and a removed component apply from the Inspector.";
            return false;
        }
        // Such a component has no text, so the instance shows it as removed: an apply would delete it from the file.
        if (const std::optional<std::string> lost = DescribeComponentOfRefusedModule(world, target.Entity))
        {
            outError = "Cannot apply to the prefab: " + *lost + ", then apply again.";
            return false;
        }
        const PrefabTemplate::Origin& origin = planned.Prefab->Origins[planned.Member.TemplateIndex];
        planned.Override = &target.Override;
        planned.File = planned.Prefab->Files[origin.File];
        planned.Line = origin.Line;
    }
    std::stable_sort(plan.begin(), plan.end(), IsEditedBefore);

    std::vector<PendingPrefabFile> files;
    for (PlannedApply& planned : plan)
    {
        if (files.empty() || files.back().File != planned.File)
        {
            PendingPrefabFile& file = files.emplace_back();
            file.File = planned.File;
            if (!ReadTextFile(file.File, file.Before))
            {
                outError = std::format("Cannot read the prefab {}. Check that the file exists and is not locked.",
                                       PathToNativeUtf8(file.File.filename()));
                return false;
            }
            file.Text = file.Before;
        }
        if (!PutOverrideInText(world, *library, parentIndex, planned, files.back().Text, outError))
            return false;
    }

    // Both lists get their memory before the first write, so that each written file has its edit, which the undo needs.
    std::vector<std::filesystem::path> paths;
    paths.reserve(files.size());
    for (const PendingPrefabFile& file : files)
        paths.push_back(file.File);
    outEdits.reserve(outEdits.size() + files.size());
    std::size_t written = 0;
    for (PendingPrefabFile& file : files)
    {
        if (!WritePrefabText(file.File, file.Text, outError))
            break;
        outEdits.push_back({std::move(file.File), std::move(file.Before), std::move(file.Text)});
        ++written;
    }
    // One rebuild for all written files, so each instance takes the new prefab values once.
    const std::span<const std::filesystem::path> writtenPaths = std::span(paths).first(written);
    library->RebuildFiles(writtenPaths);
    // The prefab holds each applied value now, so the applying entity keeps no record of it, nor of a field of a whole
    // form that the apply wrote.
    ForgetPrefabOverrides(world, targets);
    for (const PlannedApply& planned : plan)
    {
        if (!planned.OlderLines.empty() && std::ranges::find(writtenPaths, planned.File) != writtenPaths.end())
            Logger::Log::Warning("Prefab {}: the apply removed the old lines '{}'. The prefab has newer lines of the "
                                 "same component, so no instance had these values",
                                 PathToNativeUtf8(planned.File.filename()),
                                 Join(planned.OlderLines, ", "));
        if (!planned.WroteWholeForm)
            continue;
        for (const std::string_view formField : FormFieldsOf(planned.Override->Component))
            ForgetFormRecord(world, planned.Member.Entity, planned.Override->Component, formField, *planned.Override,
                             outForgottenRecords);
    }
    return written == files.size();
}

} // namespace

bool ApplyPrefabOverrides(ECS::World& world, std::span<const PrefabOverrideTarget> targets,
                          std::vector<PrefabFileEdit>& outEdits, std::vector<PrefabOverrideTarget>& outForgottenRecords,
                          std::string& outError)
{
    const std::size_t editsBefore = outEdits.size();
    try
    {
        return ApplyPrefabOverridesInSteps(world, targets, outEdits, outForgottenRecords, outError);
    }
    catch (const std::bad_alloc&)
    {
        outError = NoMemoryError(outEdits.size() == editsBefore ? kNoMemoryToWritePrefab : kNoMemoryToShowApply);
        return false;
    }
}

// Gives each written file of a write that failed what it had before, and the instances its values. False when the
// system does not put one back: `outError` then names the file that has the old prefab.
static bool PutFilesBack(PrefabLibrary& library, std::span<ReplacedPrefabFile> replaced,
                         std::span<const std::filesystem::path> files, std::string& outError)
{
    bool areBack = true;
    for (ReplacedPrefabFile& file : replaced)
        areBack &= file.PutBack(outError);
    try
    {
        library.RebuildFiles(files);
    }
    catch (...)
    {
        // The code of a component that failed the write can throw here too. The templates then follow the next change
        // of their files.
    }
    return areBack;
}

bool WritePrefabFileTexts(std::span<const PrefabFileText> files, std::string& outError)
{
    EngineCore& engine = EngineCore::GetInstance();
    PrefabLibrary* library = engine.TryGetPrefabLibrary();
    assert(ScriptingAbi::IsMainThreadOutsideJobFor(engine) &&
           "Scene::WritePrefabFileTexts runs on the main thread only");
    if (!library)
    {
        outError = "Scene::WritePrefabFileTexts needs an initialized engine: call EngineCore::Initialize first.";
        return false;
    }
    std::vector<std::filesystem::path> paths;
    std::unique_ptr<ReplacedPrefabFile[]> replaced;
    std::size_t written = 0;
    const auto putBack = [&]
    { return PutFilesBack(*library, {replaced.get(), written}, std::span(paths).first(written), outError); };
    try
    {
        // Each file is kept before the first write, so a file that cannot be kept stops them all.
        paths.reserve(files.size());
        replaced = std::make_unique<ReplacedPrefabFile[]>(files.size());
        for (std::size_t file = 0; file < files.size(); ++file)
        {
            paths.push_back(files[file].File);
            if (std::string reason; !replaced[file].Capture(paths[file], reason))
            {
                outError = DescribeFailedWrite(paths[file], reason);
                return false;
            }
        }
        while (written < files.size() && WritePrefabText(paths[written], files[written].Text, outError))
            ++written;
        if (written == files.size())
        {
            library->RebuildFiles(paths);
            return true;
        }
    }
    catch (const std::bad_alloc&)
    {
        outError = NoMemoryError(kNoMemoryToWritePrefab);
    }
    catch (...)
    {
        // The caller gets the exception and not `outError`, so the Log says where an old prefab is that is not back.
        outError.clear();
        if (!putBack())
            Logger::Log::Error("Scene::WritePrefabFileTexts:{}", outError);
        throw;
    }
    (void)putBack();
    return false;
}

} // namespace GameEngine::Scene
