#include "Scene/SavedSections.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneLostParent.h"
#include "Components/SceneSubsceneInstance.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/LostPartParent.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIO.h"

#include <algorithm>
#include <cstddef>
#include <format>
#include <utility>

namespace GameEngine::Scene
{

namespace
{

// The name that the user sees, or the id of an object with no name.
std::string NameOrId(const ECS::World& world, ECS::EntityHandle entity, std::string_view id)
{
    const auto* name = world.GetComponent<Components::Name>(entity);
    return std::string(name && !name->View().empty() ? name->View() : id);
}

// The one of `subscenes` that an object with the tag `tag` came with, or null.
const SavedSubscene* SubsceneOfTag(std::span<const SavedSubscene> subscenes, std::string_view tag)
{
    const auto found = std::find_if(subscenes.begin(), subscenes.end(), [tag](const SavedSubscene& subscene) {
        return Components::IsTagOfSubscene(tag, subscene.id);
    });
    return found != subscenes.end() ? &*found : nullptr;
}

ECS::EntityHandle ParentOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* parent = world.GetComponent<Components::Parent>(entity);
    return parent && world.IsValid(parent->Entity) ? parent->Entity : ECS::EntityHandle{};
}

std::string_view TagIn(const SceneTagMap& tagByEntity, ECS::EntityHandle entity)
{
    const auto found = tagByEntity.find(entity);
    return found != tagByEntity.end() ? std::string_view(found->second) : std::string_view{};
}

// Whether `entity`, which has no id of the subscene at `root` in the file, has one in the world. Then another object has
// the same one, and nobody can say which of the two came with the subscene.
bool SharesIdOfSubscene(const ECS::World& world, ECS::EntityHandle entity, ECS::EntityHandle root)
{
    const auto* rootTag = world.GetComponent<Components::SceneEntityTag>(root);
    const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity);
    return rootTag && tag && Components::IsTagOfSubscene(tag->View(), rootTag->View());
}

// Whether the subscene at `root`, or one that it is under, has an offset. The root has no place of its own, so the
// Transform of an object directly under it is a place in the world, and the file cannot say so next to an offset.
bool IsMovedByAnOffset(const ECS::World& world, ECS::EntityHandle root)
{
    for (std::size_t depth = 0; depth < Components::kMaxHierarchyDepth; ++depth)
    {
        const auto* subscene = world.GetComponent<Components::SceneSubsceneInstance>(root);
        if (!subscene)
            return false;
        if (subscene->hasOffset)
            return true;
        root = ParentOf(world, root);
    }
    return false;
}

// Whether a [subscene] section can hold `subscene` where it is, under `parent`.
bool HoldsSubsceneUnder(const ECS::World& world, const SavedSubscenes& subscenes, ECS::EntityHandle subscene,
                        ECS::EntityHandle parent)
{
    const auto above = subscenes.RootByObject.find(parent);
    if (above == subscenes.RootByObject.end())
        return false;
    return FindLostParent(world, subscene) ||
           (world.HasComponent<Components::SceneSubsceneInstance>(parent) && !IsMovedByAnOffset(world, parent) &&
            !SharesIdOfSubscene(world, subscene, above->second));
}

// Why an [entity] or a [prefab] section cannot hold `child` under `parent`, an object of `subscene`; empty when it can.
std::string DescribeRefusedChild(const ECS::World& world, ECS::EntityHandle child, std::string_view childId,
                                 ECS::EntityHandle parent, const SavedSubscene& subscene)
{
    if (FindLostParent(world, child))
        return {};
    const std::string name = NameOrId(world, child, childId);
    const std::string subsceneName = NameOrId(world, subscene.h, subscene.id);
    if (SharesIdOfSubscene(world, child, subscene.h))
        return std::format("'{}' has the id of another object of the subscene '{}'. Delete one of the two. The code of a "
                           "game copies an object with Scene::CopyEntitySubtrees, which gives the copy its own id",
                           name, subsceneName);
    if (world.HasComponent<Components::SceneSubsceneInstance>(parent) && IsMovedByAnOffset(world, parent))
        return std::format("'{0}' is directly under a subscene with an offset, and this file cannot hold the place of "
                           "'{0}' there. Move '{0}' under an object of the subscene '{1}', or out of it",
                           name, subsceneName);
    return {};
}

constexpr std::size_t kNoSection = static_cast<std::size_t>(-1);

// A section that is under itself, or kNoSection. `parentSection[i]` is the section of the parent of section i.
std::size_t SectionInParentLoop(std::span<const std::size_t> parentSection)
{
    // Each walk goes up until a section that a walk reached before. When its own walk did, the parents make a loop.
    std::vector<std::size_t> reachedBy(parentSection.size(), kNoSection);
    for (std::size_t i = 0; i < parentSection.size(); ++i)
    {
        std::size_t at = i;
        while (at != kNoSection && reachedBy[at] == kNoSection)
        {
            reachedBy[at] = i;
            at = parentSection[at];
        }
        if (at != kNoSection && reachedBy[at] == i)
            return at;
    }
    return kNoSection;
}

} // namespace

ECS::EntityHandle FindSubsceneOf(ECS::World& world, ECS::EntityHandle entity)
{
    const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity);
    if (!tag)
        return {};
    ECS::EntityHandle innermost{};
    std::size_t innermostSize = 0;
    world.Query<ECS::Read<Components::SceneSubsceneInstance>, ECS::Read<Components::SceneEntityTag>>()
        .IncludeDisabled()
        .Each(
            [&](ECS::EntityHandle root, const Components::SceneSubsceneInstance&,
                const Components::SceneEntityTag& rootTag)
            {
                if (rootTag.View().size() <= innermostSize || !Components::IsTagOfSubscene(tag->View(), rootTag.View()))
                    return;
                innermost = root;
                innermostSize = rootTag.View().size();
            });
    return innermost;
}

bool IsEntityOfSubscene(ECS::World& world, ECS::EntityHandle entity)
{
    return world.HasComponent<Components::SceneSubsceneInstance>(entity) || FindSubsceneOf(world, entity).IsValid();
}

std::string SavedParentId(const ECS::World& world, ECS::EntityHandle entity, const SceneTagMap& tagByEntity)
{
    std::string id(TagIn(tagByEntity, ParentOf(world, entity)));
    if (const Components::SceneLostParent* lost = FindLostParent(world, entity); lost && !id.empty())
        id.append(1, '.').append(lost->Path.View());
    return id;
}

SavedSubscenes CollectSubscenes(const ECS::World& world, std::span<const ECS::EntityHandle> entities,
                                const SceneTagMap& tagByEntity)
{
    std::vector<SavedSubscene> all;
    for (const ECS::EntityHandle h : entities)
    {
        const auto* instance = world.GetComponent<Components::SceneSubsceneInstance>(h);
        if (!instance)
            continue;
        SavedSubscene subscene{};
        subscene.h = h;
        const std::string_view tag = TagIn(tagByEntity, h);
        subscene.id = tag.empty() ? SceneEntityFallbackId(h) : std::string(tag);
        subscene.sourcePath = std::string(instance->SourcePath());
        subscene.sourceGuid = std::string(instance->SourceGuid());
        subscene.hasOffset = instance->hasOffset;
        subscene.ox = instance->offsetX;
        subscene.oy = instance->offsetY;
        subscene.oz = instance->offsetZ;
        subscene.enabled = !IsOffInFile(world, h);
        all.push_back(std::move(subscene));
    }

    // The id of an outer subscene is the start of the ids inside it, so it sorts before them.
    std::sort(all.begin(), all.end(), [](const SavedSubscene& a, const SavedSubscene& b) { return a.id < b.id; });
    SavedSubscenes subscenes;
    for (SavedSubscene& subscene : all)
    {
        if (!SubsceneOfTag(subscenes.All, subscene.id))
            subscenes.All.push_back(std::move(subscene));
    }
    if (subscenes.All.empty())
        return subscenes;

    for (const ECS::EntityHandle h : entities)
    {
        if (const SavedSubscene* source = SubsceneOfTag(subscenes.All, TagIn(tagByEntity, h)))
            subscenes.RootByObject.emplace(h, source->h);
    }
    for (const SavedSubscene& subscene : subscenes.All)
        subscenes.RootByObject.insert_or_assign(subscene.h, subscene.h);
    for (SavedSubscene& subscene : subscenes.All)
    {
        if (HoldsSubsceneUnder(world, subscenes, subscene.h, ParentOf(world, subscene.h)))
            subscene.parentId = SavedParentId(world, subscene.h, tagByEntity);
    }
    return subscenes;
}

SubsceneFaults FindSubsceneFaults(const ECS::World& world, std::span<const ECS::EntityHandle> entities,
                                  const SavedSubscenes& subscenes, const SceneTagMap& tagByEntity)
{
    SubsceneFaults faults;
    if (subscenes.All.empty())
        return faults;

    FastHashMap<ECS::EntityHandle, const SavedSubscene*, ECS::EntityHandleHash> subsceneByRoot;
    for (const SavedSubscene& subscene : subscenes.All)
    {
        subsceneByRoot.emplace(subscene.h, &subscene);
        if (subscene.id.find_first_of(kIdSeparators) != std::string::npos)
        {
            const std::string name = NameOrId(world, subscene.h, subscene.id);
            faults.Refusal = std::format("the subscene '{}' came with a scene that was added to this one, and this "
                                         "file cannot hold it. Delete '{}'",
                                         name, name);
            return faults;
        }
        const ECS::EntityHandle parent = ParentOf(world, subscene.h);
        if (!parent.IsValid() || !subscene.parentId.empty())
            continue;
        ++faults.LostMoveCount;
        if (faults.LostMoveCount > 1)
            continue;
        const std::string name = NameOrId(world, subscene.h, subscene.id);
        faults.LostMove = std::format("the subscene '{}' is under '{}', and the file holds a subscene only at the top, "
                                      "or under another subscene that has no offset",
                                      name, NameOrId(world, parent, TagIn(tagByEntity, parent)));
        faults.UndoLostMove = std::format("Move '{}' to the top of the hierarchy", name);
    }

    for (const ECS::EntityHandle h : entities)
    {
        if (subsceneByRoot.contains(h) || world.HasComponent<Components::RuntimeOnlyEntity>(h))
            continue;
        const std::string_view tag = TagIn(tagByEntity, h);
        const ECS::EntityHandle parent = ParentOf(world, h);
        const auto sourceRoot = subscenes.RootByObject.find(h);
        const auto placeRoot = subscenes.RootByObject.find(parent);
        const SavedSubscene* source =
            sourceRoot != subscenes.RootByObject.end() ? subsceneByRoot.at(sourceRoot->second) : nullptr;
        const SavedSubscene* place =
            placeRoot != subscenes.RootByObject.end() ? subsceneByRoot.at(placeRoot->second) : nullptr;
        if (source == place)
            continue;
        if (source)
            ++faults.LostMoveCount;
        if (source && faults.LostMoveCount > 1)
            continue;
        if (!source)
        {
            faults.Refusal = DescribeRefusedChild(world, h, tag, parent, *place);
            if (!faults.Refusal.empty())
                return faults;
            continue;
        }
        const std::string name = NameOrId(world, h, tag);
        const std::string subscene = NameOrId(world, source->h, source->id);
        faults.LostMove = std::format("'{}' is a part of the subscene '{}' and is no longer in its place there, and "
                                      "the next open would put it back",
                                      name, subscene);
        faults.UndoLostMove = std::format("Undo the move, or move '{}' back to its place in '{}'", name, subscene);
    }
    return faults;
}

std::optional<std::string> DescribeRefusedSections(const ECS::World& world, std::span<const SavedSection> sections)
{
    constexpr std::string_view kNewId = "Duplicate it and delete the original, because the copy gets a new id";

    FastHashMap<std::string_view, std::size_t, StringHash, std::equal_to<>> sectionById;
    InstanceIdSet instanceIds;
    sectionById.reserve(sections.size());
    for (std::size_t i = 0; i < sections.size(); ++i)
    {
        const SavedSection& section = sections[i];
        if (section.Id.find_first_of(kIdSeparators) != std::string::npos)
            return std::format("the file cannot hold the id \"{}\" of '{}'. {}", section.Id,
                               NameOrId(world, section.Entity, section.Id), kNewId);
        const auto [first, added] = sectionById.emplace(section.Id, i);
        if (!added)
        {
            const SavedSection& other = sections[first->second];
            const std::string firstName = NameOrId(world, other.Entity, section.Id);
            const std::string secondName = NameOrId(world, section.Entity, section.Id);
            return std::format("'{0}' and '{1}' have the same id \"{2}\". Select '{1}'. {3}", firstName, secondName,
                               section.Id, kNewId);
        }
        if (section.Kind != SavedSectionKind::Entity)
            instanceIds.insert(section.Id);
    }

    std::vector<std::size_t> parentSection(sections.size(), kNoSection);
    for (std::size_t i = 0; i < sections.size(); ++i)
    {
        const SavedSection& section = sections[i];
        if (section.ParentId.empty())
            continue;
        if (!sectionById.contains(section.ParentId) && !NamesInstanceMember(instanceIds, section.ParentId))
        {
            const std::string name = NameOrId(world, section.Entity, section.Id);
            return std::format("the file cannot hold the parent of '{}'. Move '{}' under another object", name, name);
        }
        // A part of an instance and an object of a subscene are under the root of their section.
        if (const auto parent = sectionById.find(Components::FirstIdOf(section.ParentId)); parent != sectionById.end())
            parentSection[i] = parent->second;
    }

    if (const std::size_t looped = SectionInParentLoop(parentSection); looped != kNoSection)
    {
        const std::string name = NameOrId(world, sections[looped].Entity, sections[looped].Id);
        return std::format("'{}' is under itself, because its parents make a loop. Move '{}' to the top of the "
                           "hierarchy",
                           name, name);
    }
    return std::nullopt;
}

} // namespace GameEngine::Scene
