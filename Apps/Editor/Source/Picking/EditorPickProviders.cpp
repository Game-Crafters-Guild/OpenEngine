#include "Picking/EditorPickProviders.h"

#include "ECS/Component/ComponentRegistry.h"

namespace GameEngine::Editor::Picking
{

EditorPickProviderRegistry& EditorPickProviderRegistry::Get()
{
    static EditorPickProviderRegistry s_Instance;
    return s_Instance;
}

void EditorPickProviderRegistry::Register(ECS::ComponentTypeId typeId, EditorPickProvider provider)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_Providers.InsertOrAssign(typeId, Entry{std::move(provider), ECS::GetActiveRegistrationModule()});
}

std::vector<EditorPickProvider> EditorPickProviderRegistry::Snapshot() const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    std::vector<EditorPickProvider> out;
    out.reserve(m_Providers.Size());
    for (const auto& [typeId, entry] : m_Providers)
        out.push_back(entry.Provider);
    return out;
}

std::size_t EditorPickProviderRegistry::PurgeModuleRegistrations(std::string_view moduleId,
                                                                 std::uint64_t generation)
{
    if (moduleId.empty())
        return 0;
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_Providers.EraseIf([moduleId, generation](ECS::ComponentTypeId, const Entry& entry)
                               { return entry.Module.Matches(moduleId, generation); });
}

void EditorPickProviderRegistry::AppendModulePins(std::string_view moduleId,
                                                  std::vector<std::string>& outPins) const
{
    if (moduleId.empty())
        return;
    std::lock_guard<std::mutex> lock(m_Mutex);
    for (const auto& [typeId, entry] : m_Providers)
    {
        if (entry.Module.ModuleId != moduleId)
            continue;
        if (const auto* info = ECS::ComponentRegistry::GetComponentInfo(typeId))
            outPins.push_back("pick provider '" + info->Name + "'");
        else
            outPins.push_back("pick provider 'id " + std::to_string(typeId) + "'");
    }
}

} // namespace GameEngine::Editor::Picking
