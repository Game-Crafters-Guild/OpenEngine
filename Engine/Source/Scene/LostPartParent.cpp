#include "Scene/LostPartParent.h"

#include "Components/Hierarchy.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneLostParent.h"
#include "Components/SceneLostPrefab.h"
#include "Components/SceneSubsceneInstance.h"
#include "Components/Transform.h"
#include "ECS/Components.h"
#include "ECS/ECSTemplates.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneIOContext.h"
#include "Types/PathUtils.h"
#include "Types/Types.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <optional>

namespace GameEngine::Scene
{

namespace
{

// The file name of the prefab that `instance` places, or "its prefab" when the file names it by GUID only, or by a path
// that is not UTF-8 text.
std::string PrefabFileName(const SceneDoc& doc, const SceneDoc::PrefabInstanceSection& instance)
{
    const auto resource = doc.resources.find(instance.sourceResourceId);
    if (resource == doc.resources.end())
        return "its prefab";
    const std::optional<std::filesystem::path> path = PathFromUtf8IfValid(resource->second.path);
    return path && path->has_filename() ? PathToUtf8(path->filename()) : "its prefab";
}

// Why the part that `child` names is not there, where the child is now (under `nearest`), and the fix. The file has the
// instance of the part (ValidateDocument). A move in a scene does not change a line of a prefab file.
std::string LostPartMessage(const SceneDoc& doc, const ChildInFile& child, std::string_view nearest)
{
    const std::size_t dot = child.ParentName.find('.');
    const auto instance = std::ranges::find(doc.prefabInstances, child.ParentName.substr(0, dot),
                                            &SceneDoc::PrefabInstanceSection::id);
    const std::string_view fix = doc.isPrefab ? "Write another parent in this file" : "Move it where it belongs";
    const std::string_view address = child.ParentName.substr(dot + 1);
    const bool removedHere = RemovesPart(*instance, address);
    const std::string reason =
        removedHere ? std::string("which this instance removes")
                    : std::format("which {} does not have", PrefabFileName(doc, *instance));
    const std::string_view otherFix = removedHere    ? ""
                                      : doc.isPrefab ? ", or put the part back in the prefab"
                                                     : ", or put the part back in the prefab and open the file again "
                                                       "before you save";
    return std::format("parent=\"{}\" names the part \"{}\", {}. \"{}\" is under \"{}\" now, and its place can be "
                       "wrong. {}{}.",
                       child.ParentName, address, reason, child.Id, nearest, fix, otherFix);
}

// NearestNamedPart for the parent of `child`. A subscene goes under another subscene only.
NamedPart NearestParent(const ECS::World& world, const EntityByFileName& entities, std::string_view prefix,
                        const ChildInFile& child)
{
    NamedPart parent = NearestNamedPart(entities, prefix, child.ParentName);
    if (!world.HasComponent<Components::SceneSubsceneInstance>(child.Entity))
        return parent;
    while (!parent.Name.empty() && !world.HasComponent<Components::SceneSubsceneInstance>(parent.Entity))
    {
        const std::size_t dot = parent.Name.rfind('.');
        parent = dot == std::string_view::npos ? NamedPart{}
                                               : NearestNamedPart(entities, prefix, parent.Name.substr(0, dot));
    }
    return parent;
}

// Switches `child` off under `nearest`, with the link to the parent that its subscene or its prefab does not have.
void KeepLostParent(ECS::World& world, const ChildInFile& child, const NamedPart& nearest,
                    const std::filesystem::path& file, SceneDegradation* degradation)
{
    Components::SceneLostParent lost;
    lost.Above = nearest.Entity;
    if (const auto* transform = world.GetComponent<Components::Transform>(child.Entity))
    {
        lost.Position = transform->Position;
        lost.Basis = transform->Basis;
    }
    lost.IsOffInFile = world.HasComponent<ECS::Disabled>(child.Entity);
    if (!lost.IsOffInFile)
        world.AddComponentImmediate(child.Entity, ECS::Disabled{});

    lost.Path = Memory::ProcessLifetimeText(std::string_view(child.ParentName).substr(nearest.Name.size() + 1));
    world.AddComponentImmediate(child.Entity, lost);

    SceneDegradation::Skip row;
    row.entityId = child.ReportedId;
    row.field = "parent";
    row.message = LostParentMessage(world, child.Entity, child.ParentName);
    row.file = file;
    row.line = child.Line;
    row.preserved = true;
    row.entityHandle = child.Entity;
    row.kind = SceneDegradation::SkipKind::LostParent;
    if (degradation)
        degradation->skips.push_back(std::move(row));
}

} // namespace

bool RemovesPart(const SceneDoc::PrefabInstanceSection& instance, std::string_view address)
{
    return std::ranges::any_of(instance.removedEntities,
                               [address](const auto& removed)
                               { return IsAtOrUnder(address, removed.address); });
}

bool NamesObjectOfSubscene(const SceneDoc& doc, std::string_view name)
{
    return std::ranges::find(doc.subscenes, Components::FirstIdOf(name), &SceneDoc::Subscene::id) !=
           doc.subscenes.end();
}

// Whether the parent of `child` can be there at another load: it is an object of a subscene, or a part of an instance
// whose prefab did not load. `nearest` is what the load has of it.
static bool CanComeBack(const ECS::World& world, const SceneDoc& doc, const ChildInFile& child,
                        const NamedPart& nearest)
{
    return NamesObjectOfSubscene(doc, child.ParentName) ||
           (!nearest.Name.empty() && world.HasComponent<Components::SceneLostPrefab>(nearest.Entity));
}

NamedPart NearestNamedPart(const EntityByFileName& entities, std::string_view prefix, std::string_view name)
{
    std::string key = std::string(prefix) + std::string(name);
    for (;;)
    {
        if (const auto it = entities.find(key); it != entities.end())
            return {name.substr(0, key.size() - prefix.size()), it->second};
        const std::size_t dot = key.rfind('.');
        if (dot == std::string::npos || dot < prefix.size())
            return {};
        key.resize(dot);
    }
}

void LinkToParent(ECS::World& world, ChildInFile child, const SceneReadContext& ctx, const SceneDoc& doc,
                  const std::filesystem::path& file, SceneDegradation* degradation)
{
    const EntityByFileName& entities = *ctx.EntityIdMap;
    const std::string& prefix = ctx.EntityIdPrefix;
    const NamedPart parent = NearestParent(world, entities, prefix, child);
    const bool isFound = parent.Name == child.ParentName;
    if (!isFound && ctx.ChildrenToLink)
    {
        // The second call writes the parent in its place, so the child stays ahead of the subscenes in a query.
        world.AddComponentImmediate(child.Entity, Components::Parent{});
        ctx.ChildrenToLink->push_back(std::move(child));
        return;
    }
    if (parent.Name.empty())
        world.RemoveComponentImmediate<Components::Parent>(child.Entity);
    else
        world.AddComponentImmediate(child.Entity, Components::Parent{parent.Entity});
    if (isFound)
        return;
    if (CanComeBack(world, doc, child, parent))
    {
        KeepLostParent(world, child, parent, file, degradation);
        return;
    }
    if (!degradation)
        return;
    degradation->skips.push_back(SceneDegradation::Skip{child.ReportedId,
                                                        {},
                                                        "parent",
                                                        LostPartMessage(doc, child, parent.Name),
                                                        file,
                                                        child.Line,
                                                        /*preserved=*/false,
                                                        child.Entity});
}

const Components::SceneLostParent* FindLostParent(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* lost = world.GetComponent<Components::SceneLostParent>(entity);
    if (!lost || !world.IsValid(lost->Above) || !world.HasComponent<ECS::Disabled>(entity))
        return nullptr;
    const auto* parent = world.GetComponent<Components::Parent>(entity);
    if (!parent || parent->Entity != lost->Above)
        return nullptr;
    const auto* transform = world.GetComponent<Components::Transform>(entity);
    const bool isInPlace = !transform || (transform->Position == lost->Position &&
                                          std::memcmp(&transform->Basis, &lost->Basis, sizeof(lost->Basis)) == 0);
    return isInPlace ? lost : nullptr;
}

std::string LostParentMessage(const ECS::World& world, ECS::EntityHandle entity, std::string_view parentName)
{
    if (world.HasComponent<Components::SceneSubsceneInstance>(entity))
        return std::format("There was no subscene \"{}\" when the scene opened, so this subscene is switched off. "
                           "Repair the file that has the other subscene and open the scene again, or move this "
                           "subscene to the top of the hierarchy and switch it on.",
                           parentName);
    return std::format("There was no object \"{}\" when the scene opened. This object is switched off, because its "
                       "place is relative to that parent. Repair the file of the subscene or the prefab and open the "
                       "scene again, or give this object another parent and a place, and switch it on.",
                       parentName);
}

bool IsOffInFile(const ECS::World& world, ECS::EntityHandle entity)
{
    if (!world.HasComponent<ECS::Disabled>(entity))
        return false;
    const Components::SceneLostParent* lost = FindLostParent(world, entity);
    return !lost || lost->IsOffInFile;
}

std::vector<PrefabTemplate::DisplacedPart> FindDisplacedParts(
    const ECS::World& world, std::span<const std::pair<std::string, ECS::EntityHandle>> members)
{
    FastHashMap<ECS::EntityHandle, const std::string*, ECS::EntityHandleHash> addressOf;
    addressOf.reserve(members.size());
    for (const auto& [address, member] : members)
        addressOf.emplace(member, &address);
    // For each member: the address of its parent, null for the root, and the address that its place gives it.
    std::vector<const std::string*> parents;
    std::vector<std::string> places;
    for (const auto& [address, member] : members)
    {
        const auto* parent = world.GetComponent<Components::Parent>(member);
        const auto at = parent ? addressOf.find(parent->Entity) : addressOf.end();
        parents.push_back(at == addressOf.end() ? nullptr : at->second);
        places.push_back(parents.back() ? JoinPath(*parents.back(), LastIdOf(address)) : std::string());
    }
    std::vector<PrefabTemplate::DisplacedPart> displaced;
    for (std::size_t index = 0; index < members.size(); ++index)
    {
        if (parents[index] && places[index] != members[index].first)
            displaced.push_back({members[index].first, *parents[index], std::ranges::count(places, places[index]) == 1});
    }
    return displaced;
}

std::string AddressFromPlace(std::span<const PrefabTemplate::DisplacedPart> displaced, std::string_view instanceId,
                             std::string_view parentAddress, std::string_view identity)
{
    const std::string_view id = LastIdOf(identity);
    std::string address = JoinPath(parentAddress, id);
    if (displaced.empty() || JoinPath(instanceId, address) == identity)
        return address;
    for (const PrefabTemplate::DisplacedPart& part : displaced)
    {
        if (part.ParentAddress == parentAddress && LastIdOf(part.Address) == id &&
            (part.HasIdAlone || JoinPath(instanceId, part.Address) == identity))
            return part.Address;
    }
    return address;
}

std::string ParentAddressOf(std::span<const PrefabTemplate::DisplacedPart> displaced, std::string_view address)
{
    if (const auto part = std::ranges::find(displaced, address, &PrefabTemplate::DisplacedPart::Address);
        part != displaced.end())
        return part->ParentAddress;
    const std::size_t dot = address.rfind('.');
    return std::string(dot == std::string_view::npos ? std::string_view() : address.substr(0, dot));
}

} // namespace GameEngine::Scene
