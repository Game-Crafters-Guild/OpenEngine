#pragma once

#include "ComponentRelayoutFixture.h"

#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ModuleRegistration.h"
#include "Scene/SceneSchemaRegistry.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine::TestUtils
{
// The load number `generation` of a game module, with components of one field, "Value". Its registrations go when it is
// destroyed, after the worlds that hold its components. ECS::kManagedModuleId as the id makes them C# components.
class ScopedGameModule
{
  public:
    explicit ScopedGameModule(std::string_view id = "ScopedGameModule", std::uint64_t generation = 1)
        : m_Id(id), m_Generation(generation)
    {
    }
    ~ScopedGameModule()
    {
        Scene::SceneSchemaRegistry::PurgeModuleSchemas(m_Id, m_Generation);
        ECS::ComponentRegistry::PurgeModuleComponents(m_Id, m_Generation);
        ECS::ComponentFieldRegistry::PurgeModuleFieldTables(m_Id, m_Generation);
    }
    ScopedGameModule(const ScopedGameModule&) = delete;
    ScopedGameModule& operator=(const ScopedGameModule&) = delete;

    ECS::Test::RelayoutComponent AddComponent(std::string fullName) const
    {
        const ECS::ActiveRegistrationModuleScope module(m_Id, m_Generation);
        return ECS::Test::RelayoutComponent(std::move(fullName), {{"Value"}});
    }

    void AddSchema(std::unique_ptr<Scene::ISceneComponentSchema> schema) const
    {
        const ECS::ActiveRegistrationModuleScope module(m_Id, m_Generation);
        Scene::SceneSchemaRegistry::Register(std::move(schema));
    }

  private:
    std::string m_Id;
    std::uint64_t m_Generation = 1;
};
} // namespace GameEngine::TestUtils
