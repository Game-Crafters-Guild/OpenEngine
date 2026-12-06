#pragma once

#include "Ocean/OceanHeightField.h"
#include "Ocean/OceanQuery.h"
#include "OceanQuerySector.h"
#include "OceanWaveSample.h"

#include "Mathematics/WorldPosition.h"

#include <cmath>
#include <vector>

namespace GameEngine::Ocean
{

// Largest move of a point between two readbacks, in meters, for which the slope term holds: one
// texel of the baked height data. A longer move is a jump, and the difference is no velocity.
constexpr float32 kReadbackLargestStepMeters = OceanHeightField::TexelMeters();

// The part of a readback sample (GPU query, baked height field) that the vertical water
// velocity needs on the next frame. X, Z and Height in world meters, X and Z exact; slopes in meters per meter.
struct OceanReadbackPoint
{
    OceanQuerySource Source = OceanQuerySource::None;
    float64 X = 0.0;
    float64 Z = 0.0;
    float32 Height = 0.0f;
    float32 SlopeX = 0.0f;
    float32 SlopeZ = 0.0f;
};

inline bool IsReadbackSource(OceanQuerySource source)
{
    return source == OceanQuerySource::BakedHeightField || source == OceanQuerySource::GPUQuery ||
           source == OceanQuerySource::CombinedCascade;
}

// X and Z come from PositionWS, the surface point that the height belongs to; it can differ from
// the query point by the horizontal displacement. The slope is -n.xz / n.y of the sample's normal;
// a horizontal normal gives a slope that is not finite.
inline OceanReadbackPoint MakeOceanReadbackPoint(const OceanSurfaceSample& sample)
{
    OceanReadbackPoint point{};
    point.Source = sample.Valid ? sample.Source : OceanQuerySource::None;
    point.X = sample.PositionWS.X;
    point.Z = sample.PositionWS.Z;
    point.Height = static_cast<float32>(sample.PositionWS.Y);
    point.SlopeX = -sample.NormalWS.x / sample.NormalWS.y;
    point.SlopeZ = -sample.NormalWS.z / sample.NormalWS.y;
    return point;
}

// Vertical velocity of the water at a fixed point from two readbacks of one surface, in meters
// per world second: the height change less the mean slope of both ends times the point's move.
// Zero unless both ends are the same readback source, oceanDeltaTime > 0, the point moved no
// farther than kReadbackLargestStepMeters and the result is finite. The move is subtracted in double
// and rounded once, so it is exact at any distance from the origin.
inline float32 ReadbackWaterVerticalVelocity(const OceanReadbackPoint& previous,
                                             const OceanReadbackPoint& current,
                                             float32 oceanDeltaTime, float32 timeRate)
{
    const float32 moveX = static_cast<float32>(current.X - previous.X);
    const float32 moveZ = static_cast<float32>(current.Z - previous.Z);
    if (!IsReadbackSource(current.Source) || previous.Source != current.Source ||
        !(oceanDeltaTime > 0.0f) ||
        !(moveX * moveX + moveZ * moveZ <= kReadbackLargestStepMeters * kReadbackLargestStepMeters))
    {
        return 0.0f;
    }
    const float32 meanSlopeX = 0.5f * (previous.SlopeX + current.SlopeX);
    const float32 meanSlopeZ = 0.5f * (previous.SlopeZ + current.SlopeZ);
    const float32 heightAlongTheMove = meanSlopeX * moveX + meanSlopeZ * moveZ;
    const float32 velocity =
        (current.Height - previous.Height - heightAlongTheMove) / oceanDeltaTime * timeRate;
    return std::isfinite(velocity) ? velocity : 0.0f;
}

// Velocity of the water surface at the fixed query point, in meters per world second. timeRate
// is ocean seconds per world second. waveFactor scales the analytic wave velocity per axis
// (OceanRenderFeature::SampleSurfaceWithWaveFactor). A readback sample gets its vertical part
// from ReadbackWaterVerticalVelocity; it has no horizontal part.
inline Mathematics::Vector3 WaterVelocityAt(const OceanSurfaceSample& sample,
                                            const Mathematics::Vector3& waveFactor,
                                            const OceanParamsGPU& params,
                                            const Mathematics::WorldPosition& point, float32 timeRate)
{
    switch (sample.Source)
    {
    case OceanQuerySource::AnalyticGerstner:
    {
        const OceanQuerySectorPoint split = SplitOceanQueryPoint(point);
        const Mathematics::Vector3 wave = SampleOceanWaveVelocity(
            params, ComputeOceanGerstnerSectorPhases(params, split.SectorOriginX, split.SectorOriginZ), split.LocalX,
            split.LocalZ);
        return Mathematics::Vector3(wave.x * waveFactor.x, wave.y * waveFactor.y, wave.z * waveFactor.z) *
               timeRate;
    }
    case OceanQuerySource::BakedFFTCPU:
        return sample.VelocityWS * timeRate;
    default:
        return Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    }
}

// The readback points of one query batch's last Update with velocity, and its ocean time.
struct OceanReadbackHistory
{
    std::vector<OceanReadbackPoint> Points;
    float32 Time = 0.0f;
};

// Sets the water velocity of each sample at the ocean time params.Time, against the readback
// points in history, then stores this Update's readback points and time in history. A point has
// no stable identity across Updates: a change of the point count, or a point that moved farther
// than kReadbackLargestStepMeters, gives no readback velocity. waveFactors holds one per sample.
inline void FillWaterVelocities(std::vector<OceanSurfaceSample>& surface,
                                const std::vector<Mathematics::Vector3>& waveFactors,
                                const std::vector<Mathematics::WorldPosition>& points,
                                const OceanParamsGPU& params, float32 timeRate,
                                OceanReadbackHistory& history)
{
    const bool havePrevious = history.Points.size() == surface.size();
    const float32 oceanDeltaTime = params.Time - history.Time;
    history.Points.resize(surface.size());
    for (size_t i = 0u; i < surface.size(); ++i)
    {
        const OceanReadbackPoint current = MakeOceanReadbackPoint(surface[i]);
        surface[i].VelocityWS = WaterVelocityAt(surface[i], waveFactors[i], params, points[i], timeRate);
        if (havePrevious && IsReadbackSource(surface[i].Source))
            surface[i].VelocityWS.y =
                ReadbackWaterVerticalVelocity(history.Points[i], current, oceanDeltaTime, timeRate);
        history.Points[i] = current;
    }
    history.Time = params.Time;
}

} // namespace GameEngine::Ocean
