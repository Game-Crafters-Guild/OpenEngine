#pragma once

// A runtime component of named four-byte fields, floats unless a test names another type. A test changes its layout
// the way a hot reload does: new field table and defaults between the two halves of ComponentLayoutReloadMigrator.
// Registries are process-wide, so each test gives its component a name of its own.

#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentLayoutReloadMigrator.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Entity.h"
#include "ECS/ModuleRegistration.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::ECS::Test
{
class RelayoutComponent
{
  public:
    struct Field
    {
        std::string_view Name;
        float Default = 0.0f; // its bytes are the default of a field of another type
        FieldTypeId Type = FieldTypeId::Float;
    };
    using Fields = std::vector<Field>;

    RelayoutComponent(std::string name, const Fields& fields)
        : m_Name(std::move(name)), m_Id(ComponentRegistry::RegisterBlobComponent(m_Name, fields.size() * sizeof(float)))
    {
        Register(fields);
    }

    // A component of a game module: only such a one gets another layout in a session, and only its lines wait for a
    // field.
    static RelayoutComponent OfAModule(std::string name, const Fields& fields)
    {
        const ActiveRegistrationModuleScope module("RelayoutTest", 1);
        return RelayoutComponent(std::move(name), fields);
    }

    ComponentTypeId Id() const { return m_Id; }

    void Relayout(World& world, const Fields& fields, LayoutMigration migrate = nullptr)
    {
        ComponentLayoutReloadMigrator migrator;
        migrator.SnapshotLayouts();
        Register(fields);
        migrator.MigrateChangedLayouts(world, migrate);
    }

    static std::vector<std::uint8_t> Bytes(const std::vector<float>& values)
    {
        std::vector<std::uint8_t> bytes(values.size() * sizeof(float));
        std::memcpy(bytes.data(), values.data(), bytes.size());
        return bytes;
    }

    // Writes `values` in field order, adding the component when `entity` does not have it.
    bool Set(World& world, EntityHandle entity, const std::vector<float>& values) const
    {
        return world.ApplyComponentBytesImmediate(entity, m_Id, Bytes(values));
    }

    // The values in field order; empty when `entity` does not have the component.
    std::vector<float> Get(const World& world, EntityHandle entity) const
    {
        std::vector<std::uint8_t> bytes;
        if (!world.CaptureComponentBytes(entity, m_Id, bytes))
            return {};
        std::vector<float> values(bytes.size() / sizeof(float));
        std::memcpy(values.data(), bytes.data(), bytes.size());
        return values;
    }

  private:
    void Register(const Fields& fields)
    {
        std::vector<FieldInfo> table;
        std::vector<float> defaults;
        for (const Field& field : fields)
        {
            const auto offset = static_cast<std::uint32_t>(table.size() * sizeof(float));
            table.push_back({field.Name, offset, sizeof(float), field.Type});
            defaults.push_back(field.Default);
        }
        ComponentFieldRegistry::RegisterOwned(m_Id, table, m_Name);
        ComponentFactory::RegisterDefaultBytes(m_Id, defaults.data(), defaults.size() * sizeof(float), false);
    }

    std::string m_Name;
    ComponentTypeId m_Id = 0;
};
} // namespace GameEngine::ECS::Test
