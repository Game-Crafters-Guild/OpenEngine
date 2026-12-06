#include "Engine/Rendering/FarRepresentation/FarMatchCheck.h"
#include "Engine/Rendering/FarRepresentation/FarMatchPreset.h"

#include "Mathematics/Angle.h"
#include "Mathematics/Geometry.h"

#include <cmath>

namespace GameEngine::Engine::Renderer
{

namespace
{

// The ground ring: 16 azimuths from +Z toward +X, at an eye 4 degrees below the sphere's center.
constexpr uint32 kRingDirections = 16u;
constexpr float kRingElevationDegrees = -4.0f;
// The thresholds of the presets: the lowest tolerant overlap (M1), the largest luminance difference (M3), the lowest
// thin-parts share and the largest diffuse light share difference (M4, in shares of full light). The user page and the
// list's notices quote them. The tests of FarMatchCheckTests.cpp give the thin-parts values from known inputs.
constexpr FarMatchThresholds kStrictThresholds{0.93f, 0.02f, 0.85f, 0.06f};
constexpr FarMatchThresholds kDefaultThresholds{0.90f, 0.03f, 0.75f, 0.10f};
constexpr FarMatchThresholds kLooseThresholds{0.85f, 0.05f, 0.60f, 0.15f};
// The saved tokens of the presets (rendering.lodFarMatch).
constexpr std::string_view kStrictToken = "strict";
constexpr std::string_view kDefaultToken = "default";
constexpr std::string_view kLooseToken = "loose";
// The names of the presets on a settings page.
constexpr std::string_view kStrictName = "Strict";
constexpr std::string_view kDefaultName = "Default";
constexpr std::string_view kLooseName = "Loose";
// Lower and upper triangle centers of a grid cell, in cell units from the cell's first frame.
constexpr float kLowerTriangleCenter = 1.0f / 3.0f;
constexpr float kUpperTriangleCenter = 2.0f / 3.0f;

// The direction at grid point (gridX, gridY) of a frameCount grid, where frame (c, r) stands at (c, r).
Mathematics::Vector3 GridDirection(float gridX, float gridY, uint32 frameCount)
{
    const float count = static_cast<float>(frameCount);
    return Mathematics::OctahedralDecode(Mathematics::Vector2((gridX + 0.5f) / count, (gridY + 0.5f) / count))
        .Normalize();
}

// Whether every scored direction of size `index` of `record` passes the gates of `thresholds`: M1, M3 and the thin
// parts, and M4 at the anchor.
bool PassesFarMatch(const FarMatchRecord& record, std::size_t index, const FarMatchThresholds& thresholds)
{
    const FarMatchSizeRecord& size = record.Sizes[index];
    if (size.SizePx == record.SwitchSizePx && std::fabs(record.NormalResponse) > thresholds.NormalResponse)
        return false;
    return size.TolerantOverlap >= thresholds.TolerantOverlap && std::fabs(size.Luminance) <= thresholds.Luminance &&
           size.ThinPartsKept >= thresholds.ThinPartsKept;
}

Vector<Mathematics::Vector3> BuildDirections()
{
    Vector<Mathematics::Vector3> directions;
    directions.reserve(kFarMatchDirectionCount);
    const uint32 cells = kFarFormFrameCount - 1u;
    for (uint32 cellY = 0; cellY < cells; cellY += 2u)
        for (uint32 cellX = 0; cellX < cells; cellX += 2u)
        {
            const float center = ((cellX + cellY) / 2u) % 2u == 0u ? kLowerTriangleCenter : kUpperTriangleCenter;
            directions.push_back(GridDirection(static_cast<float>(cellX) + center, static_cast<float>(cellY) + center,
                                               kFarFormFrameCount));
        }
    const float elevation = Mathematics::ToRadians(kRingElevationDegrees);
    for (uint32 index = 0; index < kRingDirections; ++index)
    {
        const float azimuth =
            Mathematics::ToRadians(360.0f * static_cast<float>(index) / static_cast<float>(kRingDirections));
        directions.emplace_back(std::sin(azimuth) * std::cos(elevation), std::sin(elevation),
                                std::cos(azimuth) * std::cos(elevation));
    }
    directions.emplace_back(0.0f, 1.0f, 0.0f);
    directions.emplace_back(0.0f, -1.0f, 0.0f);
    return directions;
}

} // namespace

const Vector<Mathematics::Vector3>& FarMatchDirections()
{
    static const Vector<Mathematics::Vector3> s_Directions = BuildDirections();
    return s_Directions;
}

FarMatchThresholds FarMatchThresholdsOf(FarMatchPreset preset)
{
    switch (preset)
    {
    case FarMatchPreset::Strict: return kStrictThresholds;
    case FarMatchPreset::Default: return kDefaultThresholds;
    case FarMatchPreset::Loose: return kLooseThresholds;
    }
    return kDefaultThresholds;
}

std::string_view ToString(FarMatchPreset preset)
{
    switch (preset)
    {
    case FarMatchPreset::Strict: return kStrictToken;
    case FarMatchPreset::Default: return kDefaultToken;
    case FarMatchPreset::Loose: return kLooseToken;
    }
    return kDefaultToken;
}

std::string_view DisplayName(FarMatchPreset preset)
{
    switch (preset)
    {
    case FarMatchPreset::Strict: return kStrictName;
    case FarMatchPreset::Default: return kDefaultName;
    case FarMatchPreset::Loose: return kLooseName;
    }
    return kDefaultName;
}

bool TryParseFarMatchPreset(std::string_view token, FarMatchPreset& preset)
{
    for (const FarMatchPreset candidate : kFarMatchPresets)
        if (token == ToString(candidate))
        {
            preset = candidate;
            return true;
        }
    return false;
}

FarMatch EvaluateFarMatch(const FarMatchRecord& record, const FarMatchThresholds& thresholds)
{
    FarMatch match;
    match.SizePx = record.SwitchSizePx;
    // From the smallest size up, the first that fails ends the run of sizes that pass.
    for (std::size_t index = record.Sizes.size(); index-- > 0;)
    {
        if (PassesFarMatch(record, index, thresholds))
            continue;
        match.FailedSize = static_cast<uint32>(index);
        if (index + 1 == record.Sizes.size())
        {
            match.Result = FarMatch::Kind::NoSize;
            match.SizePx = 0.0f;
        }
        else if (record.Sizes[index + 1].SizePx < record.SwitchSizePx)
        {
            match.Result = FarMatch::Kind::Limited;
            match.SizePx = record.Sizes[index + 1].SizePx;
        }
        return match;
    }
    if (!record.Sizes.empty() && record.Sizes.front().SizePx < record.SwitchSizePx)
    {
        match.Result = FarMatch::Kind::AboveLadder;
        match.SizePx = record.Sizes.front().SizePx;
    }
    return match;
}

} // namespace GameEngine::Engine::Renderer
