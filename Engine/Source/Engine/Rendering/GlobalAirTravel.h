#pragma once

#include "Mathematics/Vector3F64.h"
#include "Types/Types.h"
#include "Wind/WindQuery.h"

#include <cstddef>
#include <span>

namespace GameEngine::Engine::Renderer
{

struct WindFieldData;

inline constexpr std::size_t kMaxGlobalAirTravelKnots = 64u;

enum class GlobalAirTravelLimit : uint8
{
    Left = 0,
    Exact = 1,
    Right = 2
};

struct GlobalAirTravelKnot
{
    float32 HeightMeters = 0.0f;
    GlobalAirTravelLimit Limit = GlobalAirTravelLimit::Exact;
    bool Active = false;
    Mathematics::Vector3F64 LocalTravelMeters;
};

namespace WindDetails
{

Wind::WindSample GlobalLocalMeanSample(const WindFieldData& data, float32 heightMeters,
                                       GlobalAirTravelLimit limit = GlobalAirTravelLimit::Exact);
void AdvanceGlobalAirTravel(const WindFieldData* previous, float64 stepSeconds, WindFieldData& next);
Mathematics::Vector3F64 SampleGlobalTravelLocal(std::span<const GlobalAirTravelKnot> knots, float32 heightMeters,
                                                GlobalAirTravelLimit limit = GlobalAirTravelLimit::Exact);

} // namespace WindDetails

} // namespace GameEngine::Engine::Renderer
