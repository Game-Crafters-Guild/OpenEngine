#pragma once

#include "ECS/Entity.h"
#include "Types/Types.h"

#include <span>
#include <string_view>
#include <vector>

namespace GameEngine::ECS
{
class Archetype;
}

namespace GameEngine::Scene
{
class ISceneComponentSchema;

/// The schemas that one scene save writes components with, read from the registry once: each hand-written schema with
/// its component type, and for each component type the schema that writes it. Keep an instance for one save, one prefab
/// edit or one walk of a world only: a module can register a schema after it.
class SavedComponentSchemas
{
  public:
    /// A hand-written schema and the component type that it writes.
    struct HandWritten
    {
        const ISceneComponentSchema* Schema = nullptr;
        ECS::ComponentTypeId Type = 0;
    };

    /// What a save writes for one component type.
    struct TypeEntry
    {
        /// The schema that writes the type: its hand-written schema, else its reflection schema. Null when nothing
        /// saves the type.
        const ISceneComponentSchema* Schema = nullptr;
        /// True when `Schema` is the type's reflection schema.
        bool Reflected = false;
        /// The tag that switches the type off, when the type switches through one; else 0.
        ECS::ComponentTypeId SwitchTag = 0;
        /// ISceneComponentSchema::LinesFollowComponentBytes of `Schema`.
        bool LinesFollowBytes = false;
    };

    /// What a save writes for each entity of one archetype.
    struct EntitySchemas
    {
        /// The schemas in the order of the saved lines: the hand-written ones by token, then the reflected ones in the
        /// order of the archetype. A hand-written schema is here when the archetype has its type or one of its
        /// GetOtherSourceTypes. The one of HierarchyOrder is always here: a save can write the place of any entity.
        std::vector<const ISceneComponentSchema*> Schemas;
        /// The tokens of the components that are switched off, in the order of the archetype.
        std::vector<std::string_view> SwitchedOff;
    };

    SavedComponentSchemas();

    SavedComponentSchemas(const SavedComponentSchemas&) = delete;
    SavedComponentSchemas& operator=(const SavedComponentSchemas&) = delete;

    /// The hand-written schemas in the order of their tokens: the order of a saved block.
    std::span<const HandWritten> GetHandWritten() const { return m_HandWritten; }

    /// The entry of `typeId`, read from the registry at the first call for the type.
    TypeEntry Find(ECS::ComponentTypeId typeId);

    /// The schemas for the entities of `archetype`, chosen at the first call for it. The next call can move them.
    const EntitySchemas& FindForArchetype(const ECS::Archetype& archetype);

  private:
    std::vector<HandWritten> m_HandWritten;
    FastHashMap<ECS::ComponentTypeId, TypeEntry> m_Types;
    FastHashMap<const ECS::Archetype*, EntitySchemas> m_Archetypes;
};

} // namespace GameEngine::Scene
