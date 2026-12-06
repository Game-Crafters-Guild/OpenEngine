#pragma once

#include "Types/Types.h"

#include <array>
#include <string_view>

namespace GameEngine::Engine::Renderer
{

/// The presets of the match check's thresholds (FarMatchThresholdsOf). A preset applies to a stored record and
/// needs no bake.
enum class FarMatchPreset : uint8
{
    Strict,
    Default,
    Loose,
};

/// The saved token of `preset`: "strict", "default" or "loose".
std::string_view ToString(FarMatchPreset preset);

/// The name of `preset` as a settings page shows it: "Strict", "Default" or "Loose".
std::string_view DisplayName(FarMatchPreset preset);

/// Every preset, from the strictest to the loosest.
inline constexpr std::array<FarMatchPreset, 3> kFarMatchPresets = {FarMatchPreset::Strict, FarMatchPreset::Default,
                                                                   FarMatchPreset::Loose};

/// The preset of a saved token. False, with `preset` unchanged, for any other text.
bool TryParseFarMatchPreset(std::string_view token, FarMatchPreset& preset);

} // namespace GameEngine::Engine::Renderer
