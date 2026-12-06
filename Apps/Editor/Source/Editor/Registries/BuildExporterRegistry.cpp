#include "Editor/Registries/BuildExporterRegistry.h"

#include "Logger/Logger.h"

#include <algorithm>
#include <utility>

namespace GameEngine::Editor
{

BuildExporterRegistry& BuildExporterRegistry::Get()
{
    static BuildExporterRegistry s_Instance;
    return s_Instance;
}

void BuildExporterRegistry::Register(BuildExporterDescriptor descriptor)
{
    if (descriptor.ExporterId.empty() || !descriptor.HandlesPlatform || !descriptor.Run)
    {
        Logger::Log::Error("BuildExporterRegistry: rejecting exporter registration '{}' — "
                           "ExporterId, HandlesPlatform and Run are required",
                           descriptor.ExporterId.empty() ? descriptor.DisplayName
                                                         : descriptor.ExporterId);
        return;
    }

    const auto sameId = [&descriptor](const Entry& existing)
    {
        return existing.Descriptor.ExporterId == descriptor.ExporterId;
    };
    const auto existing = std::find_if(m_Exporters.begin(), m_Exporters.end(), sameId);
    if (existing != m_Exporters.end())
    {
        Logger::Log::Info("BuildExporterRegistry: exporter '{}' re-registered; replacing forward",
                          descriptor.ExporterId);
        existing->Descriptor = std::move(descriptor);
        existing->Module = ECS::GetActiveRegistrationModule();
        return;
    }

    m_Exporters.push_back(Entry{std::move(descriptor), ECS::GetActiveRegistrationModule()});
}

bool BuildExporterRegistry::TryFindForPlatform(std::string_view platformName,
                                               BuildExporterDescriptor& outDescriptor) const
{
    for (const Entry& entry : m_Exporters)
    {
        if (entry.Descriptor.HandlesPlatform(platformName))
        {
            outDescriptor = entry.Descriptor;
            return true;
        }
    }
    return false;
}

std::size_t BuildExporterRegistry::PurgeModuleRegistrations(std::string_view moduleId, std::uint64_t generation)
{
    if (moduleId.empty())
        return 0;
    return std::erase_if(m_Exporters, [moduleId, generation](const Entry& entry)
                         { return entry.Module.Matches(moduleId, generation); });
}

void BuildExporterRegistry::AppendModulePins(std::string_view moduleId, std::vector<std::string>& outPins) const
{
    if (moduleId.empty())
        return;
    for (const Entry& entry : m_Exporters)
    {
        if (entry.Module.ModuleId == moduleId)
            outPins.push_back("build exporter '" + entry.Descriptor.ExporterId + "'");
    }
}

} // namespace GameEngine::Editor
