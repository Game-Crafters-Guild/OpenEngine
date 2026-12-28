#include "DebugServer/SettingsPageRequest.h"

#include "Editor/Settings/SettingsTreeDataProvider.h"
#include "Types/StringUtils.h"

#include <string>

namespace GameEngine::Editor
{

SettingsPageRequest::SettingsPageRequest(const nlohmann::json& params)
{
    if (!params.contains("category") || params["category"].is_null())
    {
        m_Error = "open_settings: missing 'category'; the pages: " +
                  GameEngine::Join(SettingsTreeDataProvider::ListPageIds(), ", ");
        return;
    }
    if (!params["category"].is_string())
    {
        m_Error = "open_settings: 'category' must be a string; the pages: " +
                  GameEngine::Join(SettingsTreeDataProvider::ListPageIds(), ", ");
        return;
    }

    const std::string category = params["category"].get<std::string>();
    const std::optional<SettingsCategory> resolved = SettingsTreeDataProvider::ResolvePageId(category);
    if (!resolved)
    {
        m_Error = "open_settings: no settings page '" + category + "'; the pages: " +
                  GameEngine::Join(SettingsTreeDataProvider::ListPageIds(), ", ");
        return;
    }

    m_Category = resolved;
    m_PageId = category;
}

} // namespace GameEngine::Editor
