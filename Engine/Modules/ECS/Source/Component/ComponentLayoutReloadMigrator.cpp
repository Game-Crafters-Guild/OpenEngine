#include "ECS/Component/ComponentLayoutReloadMigrator.h"

#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Entity.h" // World definition
#include "Logger/Logger.h"

#include <cstdint>
#include <span>
#include <utility>

namespace GameEngine {
namespace ECS {

void ComponentLayoutReloadMigrator::SnapshotLayouts()
{
    for (ComponentTypeId id : ComponentFactory::DefaultByteTypes())
    {
        // A type without a handler lost its registration to a refused load or with its module: the layout of its
        // placed rows stays the one that the snapshot from before that holds.
        IComponentHandler* handler = ComponentRegistry::GetHandler(id);
        if (!handler)
            continue;
        LayoutSnapshot snapshot{OwnedFieldTable(id), {}, handler->GetComponentSize()};
        ComponentFactory::GetDefaultBytes(id, snapshot.Defaults);
        m_PreReloadLayouts.insert_or_assign(id, std::move(snapshot));
    }
}

std::vector<ComponentTypeId> ComponentLayoutReloadMigrator::MigrateChangedLayouts(World& world,
                                                                                  LayoutMigration migrate)
{
    if (!migrate)
        migrate = &World::MigrateComponentLayoutAcrossWorlds;
    std::vector<ComponentTypeId> migrated;
    for (auto it = m_PreReloadLayouts.begin(); it != m_PreReloadLayouts.end();)
    {
        const ComponentTypeId id = it->first;
        LayoutSnapshot& old = it->second;

        // Component absent since a purge: nothing to migrate TO, and default bytes that are
        // left are no loaded build's. Keep the snapshot — a later load brings the type back.
        std::vector<std::uint8_t> newDefaults;
        if (!ComponentRegistry::GetHandler(id) || !ComponentFactory::GetDefaultBytes(id, newDefaults))
        {
            ++it;
            continue;
        }

        const std::span<const FieldInfo> nf = ComponentFieldRegistry::Get(id);
        std::vector<FieldInfo> newFields(nf.begin(), nf.end());
        const std::size_t newSize = newDefaults.size();
        if (!LayoutsDiffer(old.Table.Fields, old.Size, newFields, newSize))
        {
            // A script reload can migrate this type before the after-hook fires again.
            it = m_PreReloadLayouts.erase(it);
            continue;
        }

        const ComponentRegistry::ComponentInfo* info = ComponentRegistry::GetComponentInfo(id);
        const std::string_view name = info ? std::string_view(info->Name) : std::string_view("<unregistered>");
        if (old.Table.Fields.empty() && newFields.empty())
        {
            Logger::Log::Warning(
                "[NativeScripting] component '{}' has no field reflection; its size changed "
                "{} -> {} bytes across the reload — every placed instance RESET to defaults. "
                "Add GE_REFLECT/scanner coverage to carry fields by name.",
                name, old.Size, newSize);
        }

        migrate(world, ComponentLayoutChange{id, std::move(old.Table.Fields), old.Size, std::move(newFields),
                                             newSize, std::move(newDefaults), std::move(old.Table.Structs),
                                             std::move(old.Defaults)});
        Logger::Log::Info("[NativeScripting] migrated placed component '{}' layout (id {}): {} -> {} bytes",
                          name, id, old.Size, newSize);
        migrated.push_back(id);
        // Idempotency: a re-fired after-hook (optimistic-load double fire) must
        // never remap already-migrated bytes with the stale old offsets.
        it = m_PreReloadLayouts.erase(it);
    }
    return migrated;
}

} // namespace ECS
} // namespace GameEngine
