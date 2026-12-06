#pragma once

#include <functional>
#include <string_view>

namespace GameEngine::Editor
{
/// How the editor shows a registered Settings category (EditorSettingsRegistry::ShowCategory).
using SettingsCategoryOpener = std::function<void(std::string_view categoryId)>;

/// Host side only, not in the package SDK: the editor sets the opener, an empty one clears it.
void SetSettingsCategoryOpener(SettingsCategoryOpener opener);
} // namespace GameEngine::Editor
