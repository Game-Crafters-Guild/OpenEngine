#pragma once

// Native hot-reload component-layout migration (C12 module reload, S8 carry).
//
// A native module reload can change a placed component's byte layout (field
// added / removed / moved / retyped, size change). The migrator brackets the
// load: SnapshotLayouts runs BEFORE the new DLL overwrites the reflection
// registries and captures every reflected user component's field table,
// default bytes and size as an OwnedFieldTable, because the registry's default
// tables are non-owning views into the registrant module's rdata and the C12
// unload may UNMAP that image inside the load this snapshot brackets. MigrateChangedLayouts
// runs after the load and re-packs placed instances of every component whose
// layout changed: same-named fields carry over (name+type+size match), new
// fields take their defaults, removed fields drop — the same by-name carry the
// C# blob-schema path applies (ECSABI's RegisterBlobComponentWithSchema).
//
// A refused load, or a project switch that retires the module, takes components out
// of the registries until a later load. Their placed rows, and the column size in a
// world that was cleared since, keep the layout from before it. So does the snapshot.
//
// Components with default bytes but NO field table (typed plugin components
// without GE_REFLECT / scanner coverage) cannot carry fields: a size change
// resets every placed instance to defaults, loudly. A SAME-SIZE relayout of
// such a component is undetectable and reinterprets in place — field
// reflection is what buys detection + carry.

#include "ECS/Component/ComponentMigration.h"
#include "ECS/Component/OwnedFieldTable.h"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace GameEngine {
namespace ECS {

class World;

/// Gives every live world the layout of `change`, as World::MigrateComponentLayoutAcrossWorlds does.
using LayoutMigration = bool (*)(World& target, const ComponentLayoutChange& change);

class ComponentLayoutReloadMigrator
{
public:
    // Before-load hook: snapshot each reflected user component's field table +
    // current byte size. The set is ComponentFactory::DefaultByteTypes() —
    // exactly the components the migration can re-seed (typed plugin
    // components opt in via RegisterDefaultBytes; engine components are out).
    // A component that is not registered now keeps its last snapshot.
    void SnapshotLayouts();

    // After-load hook: migrate placed instances of every snapshotted component
    // whose layout changed — in `world` AND every other live world holding the
    // component (World::MigrateComponentLayoutAcrossWorlds; one snapshot
    // serves all worlds since it captures the registries, not a world).
    // Idempotent — every registered component leaves the snapshot, migrated or
    // unchanged, so a re-fired after-hook (the optimistic-load double fire) can
    // never re-remap already-migrated bytes. Returns the migrated component type
    // ids (the editor rebuilds inspectors watching them).
    // `migrate` runs once for each changed layout, for a host that has a step of its own around the migration
    // (Scene::MigrateLayoutKeepingValues); null migrates and does nothing else.
    std::vector<ComponentTypeId> MigrateChangedLayouts(World& world, LayoutMigration migrate = nullptr);

private:
    struct LayoutSnapshot
    {
        OwnedFieldTable Table;
        std::vector<std::uint8_t> Defaults;
        std::size_t Size = 0;
    };
    std::unordered_map<ComponentTypeId, LayoutSnapshot> m_PreReloadLayouts;
};

} // namespace ECS
} // namespace GameEngine
