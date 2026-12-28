#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::UI {

/// The families that a sheet's font-family declarations name, in source order, each once (case ignored),
/// without quotes and without generic families (Platform::FindGenericFontKind). A var() value names none.
std::vector<std::string> FindNamedFontFamilies(const std::string& cssText);

/// The font families that one inline `style` attribute value names, by the same rules.
std::vector<std::string> FindNamedFontFamiliesInInlineStyle(std::string_view inlineStyle);

} // namespace GameEngine::UI
