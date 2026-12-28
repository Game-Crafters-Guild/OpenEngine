#pragma once

#include "ECS/ModuleRegistration.h"
#include "Editor/Registries/EditorModuleRegistries.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace GameEngine::EditorTesting
{

// Activates a test registration module for its lifetime and purges its editor
// registry entries on destruction, also when an ASSERT leaves the test early.
class ScopedTestModule
{
  public:
    ScopedTestModule(std::string_view moduleId, std::uint64_t generation)
        : m_ModuleId(moduleId)
        , m_Generation(generation)
    {
        GameEngine::ECS::SetActiveRegistrationModule(m_ModuleId, m_Generation);
    }

    ~ScopedTestModule()
    {
        GameEngine::ECS::ClearActiveRegistrationModule();
        GameEngine::Editor::EditorModuleRegistries::PurgeModuleRegistrations(m_ModuleId, m_Generation);
    }

    ScopedTestModule(const ScopedTestModule&) = delete;
    ScopedTestModule& operator=(const ScopedTestModule&) = delete;

  private:
    std::string m_ModuleId;
    std::uint64_t m_Generation = 0;
};

} // namespace GameEngine::EditorTesting
