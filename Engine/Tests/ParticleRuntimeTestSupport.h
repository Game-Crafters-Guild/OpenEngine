#pragma once

// What the tests of the particle runtime share: stacks built in code, a simulation input, and a comparison of two
// simulations. No engine and no ECS world.

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Particles/CompiledParticleStack.h"
#include "Particles/ParticleProcessor/ParticleProcessorRegistry.h"
#include "Particles/ParticleRuntime.h"
#include "Particles/ParticleStack/ParticleStackDocument.h"
#include "Particles/Processors/ParticleEmitBurstProcessor.h"
#include "Particles/Processors/ParticlePropertyProcessor.h"

#include <glm/gtc/matrix_transform.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Testing
{
inline constexpr double kFrame = 1.0 / 60.0;
inline constexpr uint32 kSeed = 42;

inline std::string Describe(const std::vector<Particles::StackDiagnostic>& diagnostics)
{
    std::string text;
    for (const auto& diagnostic : diagnostics)
        text += diagnostic.Path + ": " + diagnostic.Message + "\n";
    return text;
}

template <typename T>
Particles::ParticleProcessorInstance Processor(const Particles::ParticleProcessorDescriptor& descriptor,
                                               const T& parameters, std::optional<Particles::ParticleStage> stage = {})
{
    auto processor = Particles::MakeProcessorInstance(descriptor);
    processor.Params<T>() = parameters;
    if (stage)
        processor.Stage = *stage;
    return processor;
}

inline uint32 Append(Particles::StackDocument& document, Particles::ParticleProcessorInstance processor, uint32 phase = 1)
{
    uint32 id = 0;
    std::string error;
    EXPECT_TRUE(Particles::AddProcessor(document, phase, std::move(processor), id, error)) << error;
    return id;
}

inline Particles::StackDocument EmptyStack(float lifetime)
{
    Particles::StackDocument document;
    document.Lifetime = lifetime;
    document.Phases.emplace_back();
    return document;
}

inline Particles::ParticlePropertyParameters SetVector(Particles::ParticleAttribute target, const Mathematics::Vector3& value)
{
    Particles::ParticlePropertyParameters parameters{.Target = target, .Operation = Particles::ParticleOperation::Set};
    for (uint32 component = 0; component < 3; ++component)
        parameters.Value[component] = value[component];
    return parameters;
}

// `count` particles at rest at `place` in the emitter's space, born in the first tick.
inline Particles::StackDocument Resting(const Mathematics::Vector3& place, uint32 count = 1)
{
    auto document = EmptyStack(20.0f);
    Append(document, Processor(Particles::ParticleEmitBurstProcessor(), Particles::ParticleEmitBurstParameters{.Count = count}));
    auto position = SetVector(Particles::ParticleAttribute::Position, place);
    position.Space = Particles::ParticleSpace::Local;
    Append(document, Processor(Particles::ParticlePropertyProcessor(), position, Particles::ParticleStage::Birth));
    return document;
}

inline Mathematics::Matrix4x4 At(const Mathematics::Vector3& place)
{
    return Mathematics::Matrix4x4(glm::translate(glm::mat4(1.0f), glm::vec3(place.x, place.y, place.z)));
}

inline Particles::ParticleTargetInput TargetAt(const Mathematics::Matrix4x4& transform)
{
    return {.Transform = transform, .IsSet = true};
}

inline std::shared_ptr<const Particles::CompiledParticleStack> Compile(const Particles::StackDocument& document)
{
    std::vector<Particles::StackDiagnostic> diagnostics;
    auto compiled = Particles::CompileParticleStack(std::make_shared<const Particles::StackDocument>(document), diagnostics);
    EXPECT_NE(compiled, nullptr) << Describe(diagnostics);
    return compiled;
}

inline Particles::ParticleSimulationInput Input()
{
    Particles::ParticleSimulationInput input;
    input.Seed = kSeed;
    input.FixedFps = 60;
    return input;
}

inline void AdvanceFrames(Particles::ParticleRuntime& runtime, const Particles::ParticleSimulationInput& input, int frames)
{
    for (int frame = 0; frame < frames; ++frame)
        runtime.Advance(input, kFrame);
}

struct ParticleState
{
    uint32 Spawn = 0;
    float Age = 0.0f;
    Mathematics::Vector3 Position{};
    Mathematics::Vector3 Velocity{};
    float Size = 0.0f;
};

inline std::vector<ParticleState> Snapshot(const Particles::ParticleRuntime& runtime)
{
    const auto& channels = runtime.Channels();
    std::vector<ParticleState> particles(runtime.Count());
    for (uint32 index = 0; index < runtime.Count(); ++index)
        particles[index] = {channels.SpawnIndices()[index], channels.Ages()[index], channels.Positions()[index],
                            channels.Velocities()[index], channels.Sizes()[index]};
    std::sort(particles.begin(), particles.end(),
              [](const ParticleState& a, const ParticleState& b)
              { return a.Spawn < b.Spawn; });
    return particles;
}

inline void ExpectSameParticles(const std::vector<ParticleState>& actual, const std::vector<ParticleState>& expected)
{
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t index = 0; index < actual.size(); ++index)
    {
        EXPECT_EQ(actual[index].Spawn, expected[index].Spawn);
        EXPECT_FLOAT_EQ(actual[index].Age, expected[index].Age);
        EXPECT_FLOAT_EQ(actual[index].Size, expected[index].Size);
        for (uint32 axis = 0; axis < 3; ++axis)
        {
            EXPECT_FLOAT_EQ(actual[index].Position[axis], expected[index].Position[axis]);
            EXPECT_FLOAT_EQ(actual[index].Velocity[axis], expected[index].Velocity[axis]);
        }
    }
}

inline void ExpectSameParticles(const Particles::ParticleRuntime& actual, const Particles::ParticleRuntime& expected)
{
    ExpectSameParticles(Snapshot(actual), Snapshot(expected));
}

} // namespace GameEngine::Testing
