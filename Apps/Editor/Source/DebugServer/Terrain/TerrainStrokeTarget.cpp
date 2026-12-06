#include "DebugServer/Terrain/TerrainStrokeTarget.h"

#include "Components/Terrain/Terrain.h"
#include "TerrainECS/Planet/PlanetPageRequester.h"
#include "TerrainECS/TerrainService.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace GameEngine::Editor
{

namespace
{
using json = nlohmann::json;

// Shortest vector that still names a direction. Below it a normalize is NaN, and NaN passes
// every downstream comparison guard.
constexpr float kMinDirectionLength = 1e-6f;

// Whether `value` is a finite number inside the float range.
bool IsFiniteInFloatRange(double value)
{
    return std::isfinite(value) && std::abs(value) <= static_cast<double>(std::numeric_limits<float>::max());
}

// Parse a [x,y,z] number array parameter in double. Absent -> false with err untouched; present
// but malformed -> false with err set (the caller distinguishes the two via err).
bool TryReadVec3(const json& params, const char* key, Mathematics::WorldPosition& out, std::string& err)
{
    if (!params.contains(key))
        return false;
    const json& a = params[key];
    if (!a.is_array() || a.size() != 3 || !a[0].is_number() || !a[1].is_number() || !a[2].is_number())
    {
        err = std::string(key) + " must be a [x,y,z] number array";
        return false;
    }
    const Mathematics::WorldPosition v{a[0].get<double>(), a[1].get<double>(), a[2].get<double>()};
    // A non-finite component, or one past the float range that the planet and the brush narrow to,
    // reaches the sculpt as a NaN target: it clears every `length < epsilon` test. No terrain of
    // either shape has such a point, so the rejection covers every key and both domains.
    if (!IsFiniteInFloatRange(v.X) || !IsFiniteInFloatRange(v.Y) || !IsFiniteInFloatRange(v.Z))
    {
        err = std::string(key) + " is not finite in the float range — it names no surface point";
        return false;
    }
    out = v;
    return true;
}

} // namespace

Mathematics::Vector3 SlerpDir(const Mathematics::Vector3& a, const Mathematics::Vector3& b, float t)
{
    const float dot = std::clamp(Mathematics::Vector3::Dot(a, b), -1.0f, 1.0f);
    const float angle = std::acos(dot);
    const float s = std::sin(angle);
    if (s < kMinDirectionLength) // coincident or antipodal — nothing sensible to interpolate
        return t < 0.5f ? a : b;
    return (a * (std::sin((1.0f - t) * angle) / s) + b * (std::sin(t * angle) / s)).Normalize();
}

bool ResolveStrokeTarget(const json& params, const char* posKey, const char* dirKey,
                         const std::optional<Mathematics::WorldPosition>& planetCenter,
                         Mathematics::WorldPosition& out, std::string& err)
{
    const bool spherical = planetCenter.has_value();
    Mathematics::WorldPosition v{};
    if (TryReadVec3(params, posKey, v, err))
    {
        // A planet's center names no surface point and normalizes to NaN. Reject it here:
        // downstream every guard is a `length < epsilon` test, all of which a NaN passes, so the
        // stroke would report dabs it never wrote. A planar terrain has no such singularity.
        if (spherical && (v - *planetCenter).Length() < kMinDirectionLength)
        {
            err = std::string(posKey) + " is at the planet center — it names no surface point";
            return false;
        }
        out = v;
        return true;
    }
    if (!err.empty())
        return false;
    if (params.contains(dirKey) && !spherical)
    {
        err = std::string(dirKey) + " is a planet surface direction and means nothing on a planar "
              "terrain — pass " + posKey + " as a world position over the terrain instead";
        return false;
    }
    if (TryReadVec3(params, dirKey, v, err))
    {
        if ((v - Mathematics::WorldPosition{}).Length() < kMinDirectionLength)
        {
            err = std::string(dirKey) + " is the zero vector — it names no surface direction";
            return false;
        }
        out = *planetCenter + v.ExactOffsetFrom(Mathematics::WorldPosition{});
        return true;
    }
    return false;
}

Mathematics::WorldPosition StrokeDabTarget(const Mathematics::WorldPosition& start, const Mathematics::WorldPosition& end,
                                           bool hasEnd, const std::optional<Mathematics::WorldPosition>& planetCenter,
                                           double t)
{
    if (!hasEnd)
        return start;
    if (!planetCenter)
        return start + end.ExactOffsetFrom(start) * t;
    // Each direction is the target from the planet's center, subtracted in double and rounded once.
    const Mathematics::Vector3 startDir = (start - *planetCenter).Normalize();
    const Mathematics::Vector3 endDir = (end - *planetCenter).Normalize();
    return *planetCenter + SlerpDir(startDir, endDir, static_cast<float>(t));
}

std::string DescribePlanetDabRefusal(const TerrainECS::TerrainService& service, ECS::EntityHandle planet,
                                     const Components::Terrain& terrain)
{
    const float32 texel = terrain.SamplesPerMeter > 0.0f ? 1.0f / terrain.SamplesPerMeter : 0.0f;
    return service.PlanetSculptRefusal(planet, TerrainECS::PlanetFaceSamples(terrain.PlanetRadius, texel), texel);
}

} // namespace GameEngine::Editor
