#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>

namespace GameEngine
{
enum class SettingsCategory : uint64_t;
}

namespace GameEngine::Editor
{

// The `category` parameter of the `open_settings` debug command: resolves any
// page shown in the Settings tree (registered through EditorSettingsRegistry,
// built into SettingsTreeDataProvider, or a registered VCS provider tab) to its
// SettingsCategory, or refuses with the full list of valid page ids.
class SettingsPageRequest
{
  public:
    explicit SettingsPageRequest(const nlohmann::json& params);

    // Empty when `category` matched a Settings page; otherwise a refusal naming
    // the rejected input and every accepted page id.
    const std::string& Error() const { return m_Error; }

    // Resolved SettingsCategory. Present only while Error() is empty.
    std::optional<SettingsCategory> Category() const { return m_Category; }

    // Canonical page id echoed in the reply. Empty when refused.
    const std::string& PageId() const { return m_PageId; }

  private:
    std::optional<SettingsCategory> m_Category;
    std::string m_PageId;
    std::string m_Error;
};

} // namespace GameEngine::Editor
