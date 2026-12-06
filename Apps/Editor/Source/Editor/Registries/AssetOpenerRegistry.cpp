#include "Editor/Registries/AssetOpenerRegistry.h"

#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <string>
#include <utility>

namespace GameEngine::Editor
{

AssetOpenerRegistry& AssetOpenerRegistry::Get()
{
    static AssetOpenerRegistry s_Instance;
    return s_Instance;
}

void AssetOpenerRegistry::Register(AssetOpenerDescriptor descriptor)
{
    if (descriptor.OpenerId.empty() || !descriptor.HandlesExtension || !descriptor.Open)
    {
        Logger::Log::Error("AssetOpenerRegistry: the opener '{}' is not added. Give it an OpenerId, a "
                           "HandlesExtension and an Open function.",
                           descriptor.OpenerId);
        return;
    }
    const auto existing = std::find_if(m_Openers.begin(), m_Openers.end(), [&descriptor](const Entry& entry)
                                       { return entry.Descriptor.OpenerId == descriptor.OpenerId; });
    if (existing != m_Openers.end())
    {
        existing->Descriptor = std::move(descriptor);
        existing->Module = ECS::GetActiveRegistrationModule();
    }
    else
    {
        m_Openers.push_back(Entry{std::move(descriptor), ECS::GetActiveRegistrationModule()});
    }
}

bool AssetOpenerRegistry::Open(const std::filesystem::path& path) const
{
    if (path.empty())
        return false;
    const std::string extension = LowerCaseExtension(path);
    for (const Entry& entry : m_Openers)
    {
        if (entry.Descriptor.HandlesExtension(extension))
            return entry.Descriptor.Open(path);
    }
    return false;
}

std::size_t AssetOpenerRegistry::PurgeModuleRegistrations(std::string_view moduleId, std::uint64_t generation)
{
    if (moduleId.empty())
        return 0;
    return std::erase_if(m_Openers, [moduleId, generation](const Entry& entry)
                         { return entry.Module.Matches(moduleId, generation); });
}

void AssetOpenerRegistry::AppendModulePins(std::string_view moduleId, std::vector<std::string>& outPins) const
{
    if (moduleId.empty())
        return;
    for (const Entry& entry : m_Openers)
    {
        if (entry.Module.ModuleId == moduleId)
            outPins.push_back("asset opener '" + entry.Descriptor.OpenerId + "'");
    }
}

} // namespace GameEngine::Editor
