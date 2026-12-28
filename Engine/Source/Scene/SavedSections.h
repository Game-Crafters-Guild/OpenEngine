#pragma once

// What a scene save checks before it replaces the file on disk: the file must open again, with each object where it
// is now. Private to the scene IO sources.

#include "ECS/Entity.h"
#include "Types/Types.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Scene
{

// A subscene that a save writes as a [subscene] section. The tags of its objects start with `id` and a dot, and the
// objects stay in the subscene's own file.
struct SavedSubscene
{
    ECS::EntityHandle h{};
    std::string id;         // SceneEntityTag of the subscene's root
    std::string parentId;   // of the subscene that this one is under; empty at the top
    std::string sourcePath; // as authored
    std::string sourceGuid; // optional
    bool hasOffset = false;
    float ox = 0, oy = 0, oz = 0;
    bool enabled = true;
};

using SceneTagMap = FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash>;

struct SavedSubscenes
{
    std::vector<SavedSubscene> All; // By id, and after OrderEntitiesForSave in the order of the Hierarchy.
    // Each object that comes with one of them, and the root of that one. A root has itself.
    FastHashMap<ECS::EntityHandle, ECS::EntityHandle, ECS::EntityHandleHash> RootByObject;
};

// An entity of a save beside the others under its parent.
struct SavedSibling
{
    std::uint32_t Group = 0;      // 0 for a root, else 1 + the entity index of the parent
    bool IsOwnInSubscene = false; // an object of the scene's own under a subscene or an object of it
    // Under the root of an instance whose prefab did not load. The place counts the parts that are not there, and it can
    // be a place under one of them, so a save writes it back. An object with no HierarchyOrder gets no line.
    bool KeepsPlace = false;
    std::int64_t Place = 0; // Components::PlaceAmongSiblings: an entity with no HierarchyOrder goes last
    ECS::EntityHandle Entity;
};

// The subscenes of `entities`. A subscene that came with another one is an object of that one.
SavedSubscenes CollectSubscenes(const ECS::World& world, std::span<const ECS::EntityHandle> entities,
                                const SceneTagMap& tagByEntity);

// The id of the parent that the file gets for `entity`; empty for one at the top. The parent that a load did not find
// (FindLostParent) stays in the file.
std::string SavedParentId(const ECS::World& world, ECS::EntityHandle entity, const SceneTagMap& tagByEntity);

// What the file of a scene with subscenes cannot hold. Each text has no period at the end.
struct SubsceneFaults
{
    std::string Refusal;       // why the file would not open again: the object and what to do; empty when it opens
    std::string LostMove;      // the first object that the next open puts back in its old place, and where it is now
    std::string UndoLostMove;  // what the user does about LostMove
    std::size_t LostMoveCount = 0; // the objects that the next open puts back
};

SubsceneFaults FindSubsceneFaults(const ECS::World& world, std::span<const ECS::EntityHandle> entities,
                                  const SavedSubscenes& subscenes, const SceneTagMap& tagByEntity);

enum class SavedSectionKind : uint8
{
    Entity,
    PrefabInstance,
    Subscene
};

// The header of a section that a save writes.
struct SavedSection
{
    ECS::EntityHandle Entity{};
    std::string Id;
    std::string ParentId; // empty for a section with no parent
    SavedSectionKind Kind = SavedSectionKind::Entity;
};

// Why a load would refuse a file with these section headers (ValidateDocument): the object and what to do, with no
// period at the end. nullopt when it would not.
std::optional<std::string> DescribeRefusedSections(const ECS::World& world, std::span<const SavedSection> sections);

} // namespace GameEngine::Scene
