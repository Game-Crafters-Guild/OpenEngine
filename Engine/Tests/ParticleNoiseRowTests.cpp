// The noise processor samples its field for eight particles at a time. These tests give it batches that do not fill
// their last row and compare it with the field at one particle.

#include "Noise/Gradient/GradientCurl3D.h"
#include "Particles/ParticleChannels.h"
#include "Particles/ParticleProcessor/ParticleProcessorRegistry.h"
#include "Particles/Processors/ParticleNoiseProcessor.h"

#include <gtest/gtest.h>

#include <cstring>
#include <numeric>
#include <span>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Particles;
using Mathematics::Vector3;

namespace
{
constexpr uint32 kProcessorId = 7;
// One full row of eight and a partial one.
constexpr uint32 kRowCloud = 13;
constexpr float kRowTick = 1.0f / 60.0f;

// Particles at scattered positions with the channels that every noise option writes.
ParticleChannels MakeCloud()
{
    ParticleChannels channels;
    channels.Configure(ChannelBits(ParticleChannel::Position, ParticleChannel::Velocity, ParticleChannel::Size,
                                   ParticleChannel::BirthSize, ParticleChannel::Rotation, ParticleChannel::SpawnIndex),
                       kRowCloud);
    channels.Append(kRowCloud);
    for (uint32 index = 0; index < kRowCloud; ++index)
    {
        const float offset = static_cast<float>(index);
        channels.Positions()[index] = {1.37f * offset - 6.0f, 0.71f * offset, 4.0f - 2.13f * offset};
        channels.Velocities()[index] = {0.5f, -0.25f * offset, 1.0f};
        channels.Sizes()[index] = 0.5f;
        channels.Get<float>(ParticleChannel::BirthSize)[index] = 0.4f + 0.01f * offset;
        channels.SpawnIndices()[index] = 100 + index * 3;
    }
    return channels;
}

// Runs the noise processor once over `batch`.
void RunNoise(ParticleChannels& channels, std::span<const uint32> batch, const ParticleEmitterFrame& emitter,
              const ParticleNoiseParameters& parameters)
{
    ParticleScratch scratch;
    scratch.Configure(kRowCloud);
    ParticleProcessorContext context{.Channels = channels,
                                     .Particles = batch,
                                     .Emitter = emitter,
                                     .DeltaTime = kRowTick,
                                     .ProcessorId = kProcessorId,
                                     .Parameters = &parameters,
                                     .Scratch = scratch};
    ParticleNoiseProcessor().Execute(context);
}

std::vector<uint32> EveryParticle()
{
    std::vector<uint32> batch(kRowCloud);
    std::iota(batch.begin(), batch.end(), 0u);
    return batch;
}

template <typename T>
bool SameBits(std::span<const T> a, std::span<const T> b)
{
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size_bytes()) == 0;
}
} // namespace

// Two octaves of the gradient field, by the scalar noise function, are what moves each particle: the emitter's anchor
// is 10, -2 and 0.5 cells of the first octave and twice that of the second.
TEST(ParticleNoiseRows, GradientNoiseMovesEachParticleByTheFieldAtItsPosition)
{
    ParticleNoiseParameters noise{.Mode = ParticleNoiseMode::Displacement,
                                  .Algorithm = ParticleNoiseAlgorithm::Gradient,
                                  .Octaves = 2,
                                  .OctaveMultiplier = 0.5f,
                                  .OctaveScale = 2.0f};
    noise.Strength = ParticleValue{3.0f};
    noise.Wavelength = ParticleValue{4.0f};
    noise.Scroll = ParticleValue{0.5f};
    ParticleEmitterFrame emitter;
    emitter.SimulationOrigin = {40.0, -8.0, 2.0};
    emitter.Elapsed = 1.5;
    emitter.Seed = 42;
    ParticleChannels channels = MakeCloud();
    const std::vector<Vector3> start(channels.Positions().begin(), channels.Positions().end());

    RunNoise(channels, EveryParticle(), emitter, noise);

    constexpr uint32 kFieldSeed = 42u ^ kProcessorId;
    constexpr float kTime = 0.75f;
    const Vector3 time{kTime, kTime, kTime};
    for (uint32 index = 0; index < kRowCloud; ++index)
    {
        const Vector3 first =
            Noise::GradientCurl3D(start[index] * 0.25f + time + Vector3{0.0f, 0.0f, 0.5f}, {10, 254, 0}, kFieldSeed);
        const Vector3 second = Noise::GradientCurl3D(start[index] * 0.5f + time, {20, 252, 1}, kFieldSeed);
        const Vector3 expected = start[index] + (first + second * 0.5f) * (3.0f * kRowTick / 1.5f);
        ASSERT_GT((expected - start[index]).Length(), 1e-4f) << "positive control: the field moves particle " << index;
        for (size_t axis = 0; axis < 3; ++axis)
            EXPECT_EQ(channels.Positions()[index][axis], expected[axis]) << "particle " << index << ", axis " << axis;
    }
}

// Each particle picks its own strength, wavelength and scroll, so a lane that read its neighbor's value would show.
TEST(ParticleNoiseRows, TheBatchOfAParticleDoesNotChangeItsNoise)
{
    ParticleEmitterFrame emitter;
    emitter.SimulationOrigin = {300032.0, 512.0, -5120.0};
    emitter.Elapsed = 100.25;
    emitter.Seed = 9;
    for (const auto algorithm : {ParticleNoiseAlgorithm::Analytic, ParticleNoiseAlgorithm::Gradient})
    {
        ParticleNoiseParameters noise{.Algorithm = algorithm, .Octaves = 3, .Rotation = 2.0f, .SizeModulation = 0.5f};
        noise.Strength = ParticleValue{1.0f, 5.0f};
        noise.Wavelength = ParticleValue{0.7f, 6.0f};
        noise.Scroll = ParticleValue{0.1f, 2.0f};
        const ParticleChannels start = MakeCloud();
        ParticleChannels together = MakeCloud();
        RunNoise(together, EveryParticle(), emitter, noise);
        ParticleChannels alone = MakeCloud();
        for (const uint32 index : EveryParticle())
            RunNoise(alone, std::span(&index, 1), emitter, noise);

        const std::span<const Vector3> velocities = std::as_const(together).Velocities();
        EXPECT_FALSE(SameBits(velocities, start.Velocities())) << "positive control: the noise pushes the cloud";
        EXPECT_TRUE(SameBits(velocities, std::as_const(alone).Velocities())) << static_cast<int>(algorithm);
        EXPECT_TRUE(SameBits(std::as_const(together).Sizes(), std::as_const(alone).Sizes()))
            << static_cast<int>(algorithm);
        EXPECT_TRUE(SameBits(std::as_const(together).Rotations(), std::as_const(alone).Rotations()))
            << static_cast<int>(algorithm);
    }
}
