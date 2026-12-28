#include "InspectorRegistry.h"

#include "ECS/Component/ComponentRegistry.h"
#include "EditorContext.h"
#include "PlayMode/PlayModeManager.h"

#include <vector>

namespace GameEngine {

bool IsInPlayMode(const InspectorContext& context)
{
    return context.EditorCtx && context.EditorCtx->PlayMode && context.EditorCtx->PlayMode->IsPlayingOrPaused();
}

InspectorRegistry& InspectorRegistry::Get() {
    static InspectorRegistry s_Instance;
    return s_Instance;
}

std::size_t InspectorRegistry::PurgeModuleRegistrations(std::string_view moduleId, std::uint64_t generation)
{
    if (moduleId.empty())
        return 0;
    std::lock_guard<std::mutex> lock(m_Mutex);
    std::size_t purged = 0;

    for (auto entryIt = m_ComponentInspectorsById.begin(); entryIt != m_ComponentInspectorsById.end();)
    {
        if (entryIt->second.Module.Matches(moduleId, generation))
        {
            entryIt = m_ComponentInspectorsById.erase(entryIt);
            ++purged;
        }
        else
        {
            ++entryIt;
        }
    }
    for (auto typeIt = m_ComponentInspectors.begin(); typeIt != m_ComponentInspectors.end();)
    {
        if (typeIt->second.Module.Matches(moduleId, generation))
            typeIt = m_ComponentInspectors.erase(typeIt);
        else
            ++typeIt;
    }
    for (auto assetIt = m_AssetInspectors.begin(); assetIt != m_AssetInspectors.end();)
    {
        if (assetIt->second.Module.Matches(moduleId, generation))
        {
            assetIt = m_AssetInspectors.erase(assetIt);
            ++purged;
        }
        else
        {
            ++assetIt;
        }
    }
    purged += std::erase_if(m_EntityBanners, [moduleId, generation](const EntityBanner& banner)
                            { return banner.Module.Matches(moduleId, generation); });
    purged += std::erase_if(m_AssetSelectionRows, [moduleId, generation](const AssetSelectionRow& row)
                            { return row.Module.Matches(moduleId, generation); });
    if (m_ComponentOverridesOwner.Matches(moduleId, generation))
    {
        m_ComponentOverrides = nullptr;
        m_ComponentOverridesOwner = {};
        ++purged;
    }
    if (m_OverrideMenuOwner.Matches(moduleId, generation))
    {
        m_OverrideMenu = nullptr;
        m_OverrideMenuOwner = {};
        ++purged;
    }
    purged += m_AssetLoadingSuffixes.EraseIf(
        [moduleId, generation](int, const AssetLoadingSuffixEntry& entry)
        { return entry.Module.Matches(moduleId, generation); });
    return purged;
}

void InspectorRegistry::AppendModulePins(std::string_view moduleId,
                                         std::vector<std::string>& outPins) const
{
    if (moduleId.empty())
        return;
    std::lock_guard<std::mutex> lock(m_Mutex);
    for (const auto& [typeId, entry] : m_ComponentInspectorsById)
    {
        if (entry.Module.ModuleId != moduleId)
            continue;
        if (const auto* info = ECS::ComponentRegistry::GetComponentInfo(typeId))
            outPins.push_back("component inspector '" + info->Name + "'");
        else
            outPins.push_back("component inspector 'id " + std::to_string(typeId) + "'");
    }
    for (const auto& [type, entry] : m_AssetInspectors)
    {
        if (entry.Module.ModuleId == moduleId)
            outPins.push_back("asset inspector '" +
                              std::string(AssetTypeToString(static_cast<AssetType>(type))) + "'");
    }
    for (const EntityBanner& banner : m_EntityBanners)
    {
        if (banner.Module.ModuleId == moduleId)
            outPins.push_back("inspector entity banner '" + banner.Key + "'");
    }
    for (const AssetSelectionRow& row : m_AssetSelectionRows)
    {
        if (row.Module.ModuleId == moduleId)
            outPins.push_back("inspector asset selection row '" + row.Key + "'");
    }
    if (m_ComponentOverridesOwner.ModuleId == moduleId)
        outPins.push_back("inspector component overrides answerer");
    if (m_OverrideMenuOwner.ModuleId == moduleId)
        outPins.push_back("inspector override menu answerer");
    for (const auto& [type, entry] : m_AssetLoadingSuffixes)
    {
        if (entry.Module.ModuleId == moduleId)
            outPins.push_back("asset loading suffix '" +
                              std::string(AssetTypeToString(static_cast<AssetType>(type))) + "'");
    }
}

bool InspectorRegistry::IsComponentInspectorOwnedBy(ECS::ComponentTypeId typeId,
                                                     std::string_view moduleId) const
{
    if (moduleId.empty())
        return false;
    std::lock_guard<std::mutex> lock(m_Mutex);
    const auto it = m_ComponentInspectorsById.find(typeId);
    return it != m_ComponentInspectorsById.end() && it->second.Module.ModuleId == moduleId;
}

bool InspectorRegistry::IsAssetInspectorOwnedBy(AssetType type, std::string_view moduleId) const
{
    if (moduleId.empty())
        return false;
    std::lock_guard<std::mutex> lock(m_Mutex);
    const auto it = m_AssetInspectors.find(static_cast<int>(type));
    return it != m_AssetInspectors.end() && it->second.Module.ModuleId == moduleId;
}

} // namespace GameEngine
