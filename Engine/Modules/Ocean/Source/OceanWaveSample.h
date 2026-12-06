#pragma once

#include "Mathematics/Vector3.h"
#include "Ocean/OceanTypes.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace GameEngine::Ocean
{

// CPU evaluation of the analytic wave array: the surface in the Gerstner wave mode, and in the FFT mode before
// the first FFT readback. A sampler takes a point relative to the origin of a sector and that sector's phases.

constexpr float32 kGerstnerGravity = 9.81f;            // m/s^2
constexpr float32 kGerstnerMinDirectionLength = 1e-4f; // a shorter direction disables the wave
constexpr float32 kGerstnerMinWavelength = 1e-3f;      // m

/// The 32-bit terms of one Gerstner wave that every sampler evaluates.
struct OceanGerstnerWaveTerms
{
    float32 DirectionX = 1.0f;
    float32 DirectionZ = 0.0f;
    float32 WaveNumber = 0.0f;
    float32 AngularFrequency = 0.0f;
};

/// The terms of `wave`: its unit direction, k = 2 pi / wavelength and the deep-water angular frequency.
/// False for a wave with no direction, which no sampler evaluates.
inline bool ResolveOceanGerstnerWave(const GerstnerWave& wave, OceanGerstnerWaveTerms& outTerms)
{
    float32 directionX = wave.DirectionX;
    float32 directionZ = wave.DirectionZ;
    const float32 directionLength = std::sqrt(directionX * directionX + directionZ * directionZ);
    if (directionLength < kGerstnerMinDirectionLength)
        return false;
    directionX /= directionLength;
    directionZ /= directionLength;

    const float32 waveNumber = 6.2831853f / std::max(wave.Wavelength, kGerstnerMinWavelength);
    const float32 phaseSpeed = std::sqrt(kGerstnerGravity / waveNumber) * wave.Speed;
    outTerms = OceanGerstnerWaveTerms{directionX, directionZ, waveNumber, waveNumber * phaseSpeed};
    return true;
}

/// The phase of each Gerstner wave at a sector origin, reduced to [0, 2 pi) in double and rounded once.
/// A sampler adds it last to the 32-bit phase of its point relative to that origin, so at origin 0 the
/// sample keeps the bits of a 32-bit world point.
struct OceanGerstnerSectorPhases
{
    float32 Phase[kMaxGerstnerWaves]{};
};

/// `radians` reduced to [0, 2 pi) in double and rounded once: +0 at a zero of either sign.
inline float32 OceanReducePhase(float64 radians)
{
    constexpr float64 kTwoPi = 2.0 * std::numbers::pi;
    const float64 reduced = std::fmod(radians, kTwoPi);
    // fmod keeps the sign of a zero phase; adding +0 makes it +0.
    return static_cast<float32>(reduced < 0.0 ? reduced + kTwoPi : reduced + 0.0);
}

/// The phase k * dot(direction, origin) of one wave at the origin (originX, originZ) in world meters, reduced to
/// [0, 2 pi) in double and rounded once: +0 at origin 0. A sampler adds it last to the 32-bit phase of its point
/// relative to that origin.
inline float32 OceanWavePhaseAtOrigin(float32 directionX, float32 directionZ, float32 waveNumber, float64 originX,
                                      float64 originZ)
{
    const float64 along = static_cast<float64>(directionX) * originX + static_cast<float64>(directionZ) * originZ;
    return OceanReducePhase(static_cast<float64>(waveNumber) * along);
}

/// The phases at the sector origin (originX, originZ), in world meters.
inline OceanGerstnerSectorPhases ComputeOceanGerstnerSectorPhases(const OceanParamsGPU& params, float64 originX,
                                                                  float64 originZ)
{
    OceanGerstnerSectorPhases phases{};
    const uint32 count = std::min<uint32>(params.GerstnerWaveCount, kMaxGerstnerWaves);
    for (uint32 i = 0; i < count; ++i)
    {
        OceanGerstnerWaveTerms terms;
        if (!ResolveOceanGerstnerWave(params.Waves[i], terms))
            continue;
        phases.Phase[i] =
            OceanWavePhaseAtOrigin(terms.DirectionX, terms.DirectionZ, terms.WaveNumber, originX, originZ);
    }
    return phases;
}

/// The surface height at (x, z) relative to the sector of `sectorPhases`.
inline float32 SampleOceanHeight(const OceanParamsGPU& params, const OceanGerstnerSectorPhases& sectorPhases,
                                 float32 x, float32 z)
{
    float32 height = params.SeaLevel;
    const uint32 count = std::min<uint32>(params.GerstnerWaveCount, kMaxGerstnerWaves);
    for (uint32 i = 0; i < count; ++i)
    {
        OceanGerstnerWaveTerms terms;
        if (!ResolveOceanGerstnerWave(params.Waves[i], terms))
            continue;
        const float32 phase =
            (terms.WaveNumber * (terms.DirectionX * x + terms.DirectionZ * z) + params.Time * terms.AngularFrequency) +
            sectorPhases.Phase[i];
        height += params.Waves[i].Amplitude * std::sin(phase);
    }
    return height;
}

/// The horizontal displacement at (x, z) relative to the sector of `sectorPhases`.
inline void SampleOceanHorizontalDisplacement(const OceanParamsGPU& params,
                                              const OceanGerstnerSectorPhases& sectorPhases, float32 x, float32 z,
                                              float32& outDisplacementX, float32& outDisplacementZ)
{
    outDisplacementX = 0.0f;
    outDisplacementZ = 0.0f;
    const uint32 count = std::min<uint32>(params.GerstnerWaveCount, kMaxGerstnerWaves);
    for (uint32 i = 0; i < count; ++i)
    {
        OceanGerstnerWaveTerms terms;
        if (!ResolveOceanGerstnerWave(params.Waves[i], terms))
            continue;
        const GerstnerWave& wave = params.Waves[i];
        const float32 phase =
            (terms.WaveNumber * (terms.DirectionX * x + terms.DirectionZ * z) + params.Time * terms.AngularFrequency) +
            sectorPhases.Phase[i];
        const float32 choppiness = wave.Steepness * params.ChoppyScale;
        const float32 horizontal = choppiness * wave.Amplitude * std::cos(phase);
        outDisplacementX += horizontal * terms.DirectionX;
        outDisplacementZ += horizontal * terms.DirectionZ;
    }
}

/// The time derivative of the wave displacement at the fixed point (x, z) relative to the sector of
/// `sectorPhases`, in meters per second of ocean time (params.Time). The closed form of SampleOceanHeight and
/// SampleOceanHorizontalDisplacement.
inline Mathematics::Vector3 SampleOceanWaveVelocity(const OceanParamsGPU& params,
                                                    const OceanGerstnerSectorPhases& sectorPhases, float32 x,
                                                    float32 z)
{
    Mathematics::Vector3 velocity(0.0f, 0.0f, 0.0f);
    const uint32 count = std::min<uint32>(params.GerstnerWaveCount, kMaxGerstnerWaves);
    for (uint32 i = 0; i < count; ++i)
    {
        OceanGerstnerWaveTerms terms;
        if (!ResolveOceanGerstnerWave(params.Waves[i], terms))
            continue;
        const GerstnerWave& wave = params.Waves[i];
        const float32 phase =
            (terms.WaveNumber * (terms.DirectionX * x + terms.DirectionZ * z) + params.Time * terms.AngularFrequency) +
            sectorPhases.Phase[i];
        const float32 choppiness = wave.Steepness * params.ChoppyScale;
        const float32 horizontal = -choppiness * wave.Amplitude * terms.AngularFrequency * std::sin(phase);
        velocity.x += horizontal * terms.DirectionX;
        velocity.y += wave.Amplitude * terms.AngularFrequency * std::cos(phase);
        velocity.z += horizontal * terms.DirectionZ;
    }
    return velocity;
}

// Surface normal via finite differences of the height field. Good enough for
// aligning floating bodies to the wave slope.
inline void SampleOceanHeightAndNormal(const OceanParamsGPU& params, const OceanGerstnerSectorPhases& sectorPhases,
                                       float32 x, float32 z, float32& outHeight, float32& outNormalX,
                                       float32& outNormalY, float32& outNormalZ, float32 epsilon = 0.5f)
{
    const float32 step = std::max(epsilon, 1e-3f);
    const float32 height = SampleOceanHeight(params, sectorPhases, x, z);
    const float32 heightLeft = SampleOceanHeight(params, sectorPhases, x - step, z);
    const float32 heightRight = SampleOceanHeight(params, sectorPhases, x + step, z);
    const float32 heightDown = SampleOceanHeight(params, sectorPhases, x, z - step);
    const float32 heightUp = SampleOceanHeight(params, sectorPhases, x, z + step);

    float32 normalX = (heightLeft - heightRight);
    float32 normalY = 2.0f * step;
    float32 normalZ = (heightDown - heightUp);
    const float32 length = std::sqrt(normalX * normalX + normalY * normalY + normalZ * normalZ);
    if (length > 1e-5f)
    {
        normalX /= length;
        normalY /= length;
        normalZ /= length;
    }
    outHeight = height;
    outNormalX = normalX;
    outNormalY = normalY;
    outNormalZ = normalZ;
}

} // namespace GameEngine::Ocean
