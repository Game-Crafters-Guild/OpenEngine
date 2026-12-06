#include "Editor/Registries/EditorModuleRegistries.h"

#include "Editor/Entities/EditorComponentTraits.h"
#include "Editor/Registries/AssetOpenerRegistry.h"
#include "Editor/Registries/BuildExporterRegistry.h"
#include "Editor/Registries/DebugRequestGateRegistry.h"
#include "Editor/Registries/EditorMenuRegistry.h"
#include "Editor/Registries/EditorPanelRegistry.h"
#include "Editor/Registries/EditorPluginRegistry.h"
#include "Editor/Registries/MarkupActionRegistry.h"
#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "InspectorRegistry.h"
#include "Logger/Logger.h"
#include "Picking/EditorPickProviders.h"
#include "Types/StringUtils.h"

#include <string>
#include <vector>

namespace GameEngine::Editor
{

std::size_t EditorModuleRegistries::PurgeModuleRegistrations(std::string_view moduleId, std::uint64_t generation)
{
    if (moduleId.empty())
        return 0;

    std::size_t purged = 0;
    purged += EditorPluginRegistry::Get().PurgeModulePlugins(moduleId, generation);
    purged += EditorPanelRegistry::Get().PurgeModuleRegistrations(moduleId, generation);
    purged += EditorComponentTraitsRegistry::Get().PurgeModuleRegistrations(moduleId, generation);
    purged += Picking::EditorPickProviderRegistry::Get().PurgeModuleRegistrations(moduleId, generation);
    purged += EditorVcsProviderRegistry::Get().PurgeModuleRegistrations(moduleId, generation);
    purged += InspectorRegistry::Get().PurgeModuleRegistrations(moduleId, generation);
    purged += DebugRequestGateRegistry::Get().PurgeModuleRegistrations(moduleId, generation);
    purged += MarkupActionRegistry::Get().PurgeModuleRegistrations(moduleId, generation);
    purged += EditorMenuRegistry::Get().PurgeModuleRegistrations(moduleId, generation);
    purged += EditorSettingsRegistry::Get().PurgeModuleRegistrations(moduleId, generation);
    purged += BuildExporterRegistry::Get().PurgeModuleRegistrations(moduleId, generation);
    purged += AssetOpenerRegistry::Get().PurgeModuleRegistrations(moduleId, generation);

    if (purged > 0)
    {
        Logger::Log::Warning("[Editor] Purged {} editor registration(s) for aborted module '{}' (generation {})",
                             purged, moduleId, generation);
    }
    return purged;
}

std::string EditorModuleRegistries::DescribeModulePins(std::string_view moduleId)
{
    std::vector<std::string> pins;
    EditorPluginRegistry::Get().AppendModulePins(moduleId, pins);
    EditorPanelRegistry::Get().AppendModulePins(moduleId, pins);
    EditorComponentTraitsRegistry::Get().AppendModulePins(moduleId, pins);
    Picking::EditorPickProviderRegistry::Get().AppendModulePins(moduleId, pins);
    EditorVcsProviderRegistry::Get().AppendModulePins(moduleId, pins);
    InspectorRegistry::Get().AppendModulePins(moduleId, pins);
    DebugRequestGateRegistry::Get().AppendModulePins(moduleId, pins);
    MarkupActionRegistry::Get().AppendModulePins(moduleId, pins);
    EditorMenuRegistry::Get().AppendModulePins(moduleId, pins);
    EditorSettingsRegistry::Get().AppendModulePins(moduleId, pins);
    BuildExporterRegistry::Get().AppendModulePins(moduleId, pins);
    AssetOpenerRegistry::Get().AppendModulePins(moduleId, pins);

    if (pins.empty())
        return "no stamped editor-registry entries (module code may still be referenced by live UI)";
    return Join(pins, ", ");
}

} // namespace GameEngine::Editor
