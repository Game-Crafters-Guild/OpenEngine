#pragma once

// The parent of an entity or an instance whose file puts it under a part of another instance or under an object of a
// subscene. When the prefab loses that part, the child goes under the nearest part above and keeps the address that its
// file gives it, so the lines of a scene still reach it. When the subscene loses that object, or the prefab did not
// load, the child also keeps the link (Components::SceneLostParent). Private to the scene IO sources.

#include "ECS/Entity.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/SceneDoc.h"

#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace GameEngine::Components
{
struct SceneLostParent;
}

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{

struct SceneDegradation;
struct SceneReadContext;

// The entities that a file's names stand for: an entity id, an instance id, or an instance id, '.', and an address. The
// same for a subscene and the path of an object in it.
using EntityByFileName = std::unordered_map<std::string, ECS::EntityHandle>;

// An entity or an instance root, and the parent that its section header names.
struct ChildInFile
{
    ECS::EntityHandle Entity;
    std::string_view Id;
    std::string_view ParentName;
    int Line = 0;           // of the header
    std::string ReportedId; // the entity id of its row in the load report
};

// True when `instance` removes the part at `address`, or a part above it. No line of the file can name such a part.
bool RemovesPart(const SceneDoc::PrefabInstanceSection& instance, std::string_view address);

// True when `name` is the id of a subscene of `doc`, or the path of an object in one.
bool NamesObjectOfSubscene(const SceneDoc& doc, std::string_view name);

struct NamedPart
{
    std::string_view Name;
    ECS::EntityHandle Entity;
};

// What `name` stands for in `entities`, whose names all start with `prefix`. When it is not there: the nearest part above
// it, whose name is `name` cut at a '.'. An empty name when the instance is not there either.
NamedPart NearestNamedPart(const EntityByFileName& entities, std::string_view prefix, std::string_view name);

// Puts `child` under its parent, one of `ctx.EntityIdMap`. When the parent is a part that the instance does not have,
// the child goes under the nearest part above it. `degradation` gets a row, and the next save writes the new parent.
// When the parent is an object that the subscene does not have, or a part of an instance whose prefab did not load, the
// child is switched off and keeps the link, because its Transform is relative to the lost parent. A subscene goes under
// another subscene only.
// While the subscenes are not placed, a child of one of their objects goes to `ctx.ChildrenToLink`, for a second call.
void LinkToParent(ECS::World& world, ChildInFile child, const SceneReadContext& ctx, const SceneDoc& doc,
                  const std::filesystem::path& file, SceneDegradation* degradation);

// The kept link of `entity` to a parent that the load did not find, while the entity is as the load left it: under the
// same object, at the same place and switched off. Else null: a person or the game took the entity, and a save writes
// what it has now. An undo of that change makes the link stand again.
const Components::SceneLostParent* FindLostParent(const ECS::World& world, ECS::EntityHandle entity);

// What to tell a person about `entity`, whose parent in the scene file is `parentName`, an object that was not there.
std::string LostParentMessage(const ECS::World& world, ECS::EntityHandle entity, std::string_view parentName);

// Whether a scene file has `entity` switched off. False for one that only its lost parent switches off.
bool IsOffInFile(const ECS::World& world, ECS::EntityHandle entity);

// The parts among `members` (the parts of one placed prefab with their addresses) whose parent is not the part that their
// address names.
std::vector<PrefabTemplate::DisplacedPart> FindDisplacedParts(
    const ECS::World& world, std::span<const std::pair<std::string, ECS::EntityHandle>> members);

// The address of a part from its place: it has the scene identity `identity` and is under the part at `parentAddress` of
// the instance `instanceId`. The identity can have another instance id in front, as in a copy of an instance.
std::string AddressFromPlace(std::span<const PrefabTemplate::DisplacedPart> displaced, std::string_view instanceId,
                             std::string_view parentAddress, std::string_view identity);

// The address of the part above the part at `address`.
std::string ParentAddressOf(std::span<const PrefabTemplate::DisplacedPart> displaced, std::string_view address);

} // namespace GameEngine::Scene
