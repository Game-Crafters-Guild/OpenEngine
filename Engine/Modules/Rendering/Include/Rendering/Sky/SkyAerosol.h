#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace GameEngine {
namespace Rendering {

/// Atmosphere aerosol presets, stored by name in scene files so reordering cannot change saved data.
enum class SkyAerosolPreset : uint8_t
{
    Pristine = 0,   ///< Hillaire 2020 pristine air (AOD 0.0053, neutral wavelength exponent).
    CrispDay = 1,   ///< Crisp clear day (AOD 0.06, fine-mode aerosol; default).
    TypicalDay = 2, ///< Global mean clear day (AOD 0.15, mixed continental aerosol).
    Hazy = 3,       ///< Continental haze (AOD 0.30, coarser aerosol).
    Custom = 4,     ///< Authored AerosolOpticalDepth with continuous Angstrom interpolation.
};

inline constexpr uint8_t kSkyAerosolPresetCount = 5;
/// The four named atmospheric presets shown as choices in the editor dropdown (Custom is a state).
inline constexpr uint8_t kSkyAerosolNamedPresetCount = 4;

/// Canonical serialization names for SkyAerosolPreset, indexed by enum value.
inline constexpr std::string_view kSkyAerosolPresetNames[kSkyAerosolPresetCount] = {
    "Pristine",
    "CrispDay",
    "TypicalDay",
    "Hazy",
    "Custom",
};

/// Human-readable labels for SkyAerosolPreset, indexed by enum value.
inline constexpr std::string_view kSkyAerosolPresetLabels[kSkyAerosolPresetCount] = {
    "Pristine",
    "Crisp day",
    "Typical day",
    "Hazy",
    "Custom",
};

/// Canonical scene-file token for `preset`. Out-of-range values fall back to CrispDay.
constexpr std::string_view SkyAerosolPresetName(SkyAerosolPreset preset)
{
    const uint8_t index = static_cast<uint8_t>(preset);
    if (index < kSkyAerosolPresetCount)
        return kSkyAerosolPresetNames[index];
    return kSkyAerosolPresetNames[static_cast<uint8_t>(SkyAerosolPreset::CrispDay)];
}

/// Editor display label for `preset`. Out-of-range values fall back to Crisp day.
constexpr std::string_view SkyAerosolPresetLabel(SkyAerosolPreset preset)
{
    const uint8_t index = static_cast<uint8_t>(preset);
    if (index < kSkyAerosolPresetCount)
        return kSkyAerosolPresetLabels[index];
    return kSkyAerosolPresetLabels[static_cast<uint8_t>(SkyAerosolPreset::CrispDay)];
}

/// Short plain-word description shown beside each named preset in the inspector dropdown.
constexpr std::string_view SkyAerosolPresetDescription(SkyAerosolPreset preset)
{
    switch (preset)
    {
    case SkyAerosolPreset::Pristine:
        return "Deep blue sky, hard shadows";
    case SkyAerosolPreset::CrispDay:
        return "Blue sky, clear shadows";
    case SkyAerosolPreset::TypicalDay:
        return "Paler sky, softer contrast";
    case SkyAerosolPreset::Hazy:
        return "Milky sky, faint shadows";
    case SkyAerosolPreset::Custom:
        return {};
    }
    return {};
}

/// Physical aerosol parameters that drive the atmosphere's Mie scattering and absorption.
struct SkyAerosol
{
    /// Safe physical bounds for vertical aerosol optical depth at 550 nm (dimensionless).
    static constexpr float kMinOpticalDepth = 0.005f;
    static constexpr float kMaxOpticalDepth = 1.0f;
    /// Single-scattering albedo (scattering / extinction), matching Hillaire 2020 table 1.
    static constexpr float kSingleScatteringAlbedo = 0.9f;
    /// Exponential aerosol scale height at sea level on Earth, in meters.
    static constexpr float kMieScaleHeightMeters = 1200.0f;

    // Preset anchors: vertical aerosol optical depth at 550 nm and Angstrom exponent alpha.
    static constexpr float kPristineOpticalDepth = 0.005328f;
    static constexpr float kPristineAngstromExponent = 0.0f;
    static constexpr float kCrispDayOpticalDepth = 0.06f;
    static constexpr float kCrispDayAngstromExponent = 1.6f;
    static constexpr float kTypicalDayOpticalDepth = 0.15f;
    static constexpr float kTypicalDayAngstromExponent = 1.3f;
    static constexpr float kHazyOpticalDepth = 0.30f;
    static constexpr float kHazyAngstromExponent = 1.0f;

    /// Vertical aerosol optical depth at 550 nm (dimensionless).
    float OpticalDepth550 = kCrispDayOpticalDepth;
    /// Angstrom wavelength exponent alpha: extinction scales as (lambda / 550 nm)^(-alpha).
    float AngstromExponent = kCrispDayAngstromExponent;
    /// Single-scattering albedo omega_0 = scattering / extinction.
    float SingleScatteringAlbedo = kSingleScatteringAlbedo;

    static constexpr SkyAerosol Pristine()
    {
        return SkyAerosol{kPristineOpticalDepth, kPristineAngstromExponent, kSingleScatteringAlbedo};
    }
    static constexpr SkyAerosol CrispDay()
    {
        return SkyAerosol{kCrispDayOpticalDepth, kCrispDayAngstromExponent, kSingleScatteringAlbedo};
    }
    static constexpr SkyAerosol TypicalDay()
    {
        return SkyAerosol{kTypicalDayOpticalDepth, kTypicalDayAngstromExponent, kSingleScatteringAlbedo};
    }
    static constexpr SkyAerosol Hazy()
    {
        return SkyAerosol{kHazyOpticalDepth, kHazyAngstromExponent, kSingleScatteringAlbedo};
    }

    bool operator==(const SkyAerosol& other) const = default;
};

/// Clamps `opticalDepth` to [kMinOpticalDepth, kMaxOpticalDepth]; non-finite values fall back to CrispDay.
inline float SanitisedAerosolOpticalDepth(float opticalDepth)
{
    return std::isfinite(opticalDepth)
               ? std::clamp(opticalDepth, SkyAerosol::kMinOpticalDepth, SkyAerosol::kMaxOpticalDepth)
               : SkyAerosol::kCrispDayOpticalDepth;
}

/// Optical depth at 550 nm for a named preset; Custom and out-of-range values return CrispDay's value.
constexpr float SkyAerosolOpticalDepthForPreset(SkyAerosolPreset preset)
{
    switch (preset)
    {
    case SkyAerosolPreset::Pristine:
        return SkyAerosol::kPristineOpticalDepth;
    case SkyAerosolPreset::CrispDay:
        return SkyAerosol::kCrispDayOpticalDepth;
    case SkyAerosolPreset::TypicalDay:
        return SkyAerosol::kTypicalDayOpticalDepth;
    case SkyAerosolPreset::Hazy:
        return SkyAerosol::kHazyOpticalDepth;
    case SkyAerosolPreset::Custom:
        return SkyAerosol::kCrispDayOpticalDepth;
    }
    return SkyAerosol::kCrispDayOpticalDepth;
}

/// Piecewise-linear Angstrom exponent alpha through the four preset anchors
/// (0.005328, 0.0), (0.06, 1.6), (0.15, 1.3), (0.30, 1.0), clamped outside that span so nudging
/// AOD off any preset is continuous with zero spectral jump.
inline float AngstromExponentForOpticalDepth(float opticalDepth)
{
    const float aod = SanitisedAerosolOpticalDepth(opticalDepth);
    if (aod <= SkyAerosol::kPristineOpticalDepth)
        return SkyAerosol::kPristineAngstromExponent;
    if (aod < SkyAerosol::kCrispDayOpticalDepth)
    {
        const float t = (aod - SkyAerosol::kPristineOpticalDepth) /
                        (SkyAerosol::kCrispDayOpticalDepth - SkyAerosol::kPristineOpticalDepth);
        return SkyAerosol::kPristineAngstromExponent +
               t * (SkyAerosol::kCrispDayAngstromExponent - SkyAerosol::kPristineAngstromExponent);
    }
    if (aod == SkyAerosol::kCrispDayOpticalDepth)
        return SkyAerosol::kCrispDayAngstromExponent;
    if (aod < SkyAerosol::kTypicalDayOpticalDepth)
    {
        const float t = (aod - SkyAerosol::kCrispDayOpticalDepth) /
                        (SkyAerosol::kTypicalDayOpticalDepth - SkyAerosol::kCrispDayOpticalDepth);
        return SkyAerosol::kCrispDayAngstromExponent +
               t * (SkyAerosol::kTypicalDayAngstromExponent - SkyAerosol::kCrispDayAngstromExponent);
    }
    if (aod == SkyAerosol::kTypicalDayOpticalDepth)
        return SkyAerosol::kTypicalDayAngstromExponent;
    if (aod < SkyAerosol::kHazyOpticalDepth)
    {
        const float t = (aod - SkyAerosol::kTypicalDayOpticalDepth) /
                        (SkyAerosol::kHazyOpticalDepth - SkyAerosol::kTypicalDayOpticalDepth);
        return SkyAerosol::kTypicalDayAngstromExponent +
               t * (SkyAerosol::kHazyAngstromExponent - SkyAerosol::kTypicalDayAngstromExponent);
    }
    return SkyAerosol::kHazyAngstromExponent;
}

/// Resolves the physical aerosol parameters from an authored preset and custom optical depth.
inline SkyAerosol ResolveSkyAerosol(SkyAerosolPreset preset, float customOpticalDepth)
{
    switch (preset)
    {
    case SkyAerosolPreset::Pristine:
        return SkyAerosol::Pristine();
    case SkyAerosolPreset::CrispDay:
        return SkyAerosol::CrispDay();
    case SkyAerosolPreset::TypicalDay:
        return SkyAerosol::TypicalDay();
    case SkyAerosolPreset::Hazy:
        return SkyAerosol::Hazy();
    case SkyAerosolPreset::Custom:
    {
        const float aod = SanitisedAerosolOpticalDepth(customOpticalDepth);
        return SkyAerosol{aod, AngstromExponentForOpticalDepth(aod), SkyAerosol::kSingleScatteringAlbedo};
    }
    }
    return SkyAerosol::CrispDay();
}

} // namespace Rendering
} // namespace GameEngine
