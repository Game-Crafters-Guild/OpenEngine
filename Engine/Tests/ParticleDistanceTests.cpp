// Curves over a distance: what they read near an emitter and near the entities in its target slots, what an empty slot
// reads as, and that a stack without such a curve does no work for them.

#include "Mathematics/Matrix4x4.h"
#include "Memory/AllocationCountScope.h"
#include "ParticleRuntimeTestSupport.h"
#include "Particles/ParticleParameterAccess.h"
#include "Particles/ParticleStack/ParticleStackAuthoring.h"
#include "Particles/ParticleStack/ParticleStackBinary.h"
#include "Particles/Processors/ParticleAttractProcessor.h"

#include <glm/gtc/matrix_transform.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <string>
#include <vector>

namespace ParticleDistanceTestTypes
{
/// Parameters of a processor that counts its own work.
struct CountParameters
{
    float Unused = 0.0f;
};
} // namespace ParticleDistanceTestTypes

GE_REFLECT(ParticleDistanceTestTypes::CountParameters, Unused);

using namespace GameEngine;
using namespace GameEngine::Particles;
using namespace GameEngine::Testing;
using Mathematics::Matrix4x4;
using Mathematics::Vector3;

namespace
{
constexpr float kRange = 20.0f;

constexpr std::array kDistances = {ParticleDriver::DistanceToEmitter, ParticleDriver::DistanceToTarget1,
                                   ParticleDriver::DistanceToTarget2, ParticleDriver::DistanceToTarget3,
                                   ParticleDriver::DistanceToTarget4};

bool IsDistance(ParticleDriver driver)
{
    return std::find(kDistances.begin(), kDistances.end(), driver) != kDistances.end();
}

// Sets the size to a curve from `start` to `end` over `input`.
ParticleProcessorInstance SizeOver(const ParticleValueInput& input, float start = 0.0f, float end = 1.0f)
{
    ParticlePropertyParameters size{.Target = ParticleAttribute::Size, .Operation = ParticleOperation::Set, .Input = input};
    size.Value[0] = ParticleValue::MakeCurve({{0.0f, start}, {1.0f, end}});
    return Processor(ParticlePropertyProcessor(), size, ParticleStage::Update);
}

// The size that `curve` gives a particle at rest at `place` in the emitter's space.
float SizeAt(const Vector3& place, const ParticleProcessorInstance& curve, const ParticleSimulationInput& input)
{
    auto document = Resting(place);
    Append(document, curve);
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 4);
    AdvanceFrames(runtime, input, 2);
    EXPECT_EQ(runtime.Count(), 1u);
    return runtime.Count() == 1 ? runtime.Channels().Sizes()[0] : -1.0f;
}

// The distance that `driver` reads for a particle at rest at `place` in the emitter's space.
float DistanceAt(const Vector3& place, ParticleDriver driver, const ParticleSimulationInput& input)
{
    return kRange * SizeAt(place, SizeOver({.Driver = driver, .Maximum = kRange}), input);
}

// What the counting processor saw since it was reset.
struct SeenWork
{
    int Runs = 0;
    int RunsWithTargets = 0;
};
SeenWork g_Seen;

constexpr ParticleParameterField kCountFields[] = {
    {.Name = "Unused", .Label = "Unused", .Kind = ParticleParameterKind::Float},
};

const ParticleProcessorDescriptor& CountingProcessor()
{
    static const ParticleProcessorDescriptor* registered = []
    {
        ParticleProcessorDescriptor descriptor;
        descriptor.Id = "test.countWork";
        descriptor.DisplayName = "Count Work";
        descriptor.Stages = StageBit(ParticleStage::Update);
        descriptor.Execute = [](ParticleProcessorContext& context)
        {
            ++g_Seen.Runs;
            g_Seen.RunsWithTargets += context.Emitter.Targets.empty() ? 0 : 1;
        };
        BindParticleParameters<ParticleDistanceTestTypes::CountParameters>(descriptor, kCountFields);
        ParticleProcessorRegistry::Register(descriptor);
        return ParticleProcessorRegistry::Find("test.countWork");
    }();
    return *registered;
}
} // namespace

TEST(ParticleDistance, EachInputReadsTheUnitsToItsOwnPlace)
{
    const Matrix4x4 emitter = At({1, 0, 0});
    const std::array targets{TargetAt(At({2, 0, 0})), TargetAt(At({4, 3, 0})), TargetAt(At({0, 0, 10})),
                             TargetAt(At({1, -7, 0}))};
    auto input = Input();
    input.Transform = &emitter;
    input.Targets = targets;
    // The particle rests at (1, 0, 0) plus this.
    const Vector3 place{0, 0, 2};
    const std::array expected{2.0f, std::sqrt(5.0f), std::sqrt(22.0f), std::sqrt(65.0f), std::sqrt(53.0f)};
    for (size_t index = 0; index < kDistances.size(); ++index)
    {
        SCOPED_TRACE(index);
        EXPECT_NEAR(DistanceAt(place, kDistances[index], input), expected[index], 1e-4f);
    }
}

TEST(ParticleDistance, LocalSpaceUnderAScaleReadsTheSameWorldUnits)
{
    const glm::mat4 turned = glm::rotate(glm::translate(glm::mat4(1.0f), glm::vec3(5, 1, -2)), 0.7f, glm::vec3(0, 0, 1));
    const Matrix4x4 emitter(glm::scale(turned, glm::vec3(2.0f, 0.5f, 3.0f)));
    // The scale of the target has no part in the distance to it.
    const std::array targets{TargetAt(Matrix4x4(glm::scale(glm::translate(glm::mat4(1.0f), glm::vec3(9, 4, 0)), glm::vec3(8.0f))))};
    const Vector3 place{1.0f, 2.0f, -0.5f};
    const glm::vec3 world = glm::scale(turned, glm::vec3(2.0f, 0.5f, 3.0f)) * glm::vec4(place.x, place.y, place.z, 1.0f);
    auto input = Input();
    input.Transform = &emitter;
    input.Targets = targets;
    for (const bool local : {false, true})
    {
        SCOPED_TRACE(local ? "local space" : "world space");
        input.LocalSpace = local;
        EXPECT_NEAR(DistanceAt(place, ParticleDriver::DistanceToTarget1, input), glm::distance(world, glm::vec3(9, 4, 0)), 1e-3f);
        EXPECT_NEAR(DistanceAt(place, ParticleDriver::DistanceToEmitter, input), glm::distance(world, glm::vec3(5, 1, -2)), 1e-3f);
    }
}

TEST(ParticleDistance, AScaleOfZeroInLocalSpaceReadsTheWorldUnits)
{
    const Matrix4x4 flat(glm::scale(glm::translate(glm::mat4(1.0f), glm::vec3(1, 0, 0)), glm::vec3(0, 1, 1)));
    const std::array targets{TargetAt(At({6, 1, 0}))};
    auto input = Input();
    input.Transform = &flat;
    input.Targets = targets;
    input.LocalSpace = true;
    // The emitter shows the particle at (1, 1, 0).
    EXPECT_NEAR(DistanceAt({3, 1, 0}, ParticleDriver::DistanceToTarget1, input), 5.0f, 1e-4f);
    EXPECT_NEAR(DistanceAt({3, 1, 0}, ParticleDriver::DistanceToEmitter, input), 1.0f, 1e-4f);
}

TEST(ParticleDistance, ATickReadsTheDistanceBeforeTheParticleMoves)
{
    auto document = Resting({});
    Append(document, Processor(ParticlePropertyProcessor(), SetVector(ParticleAttribute::Velocity, {6, 0, 0}), ParticleStage::Birth));
    Append(document, SizeOver({.Driver = ParticleDriver::DistanceToTarget1, .Maximum = kRange}));
    const std::array targets{TargetAt(At({10, 0, 0}))};
    auto input = Input();
    input.Targets = targets;
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 4);
    AdvanceFrames(runtime, input, 2);
    for (int frame = 0; frame < 30; ++frame)
    {
        ASSERT_EQ(runtime.Count(), 1u);
        const float before = runtime.Channels().Positions()[0].x;
        runtime.Advance(input, kFrame);
        ASSERT_GT(runtime.Channels().Positions()[0].x, before + 0.05f);
        EXPECT_NEAR(kRange * runtime.Channels().Sizes()[0], 10.0f - before, 1e-4f);
    }
}

TEST(ParticleDistance, ASlotWithNoEntityReadsTheEndOfTheCurveInEveryWrap)
{
    constexpr float kNear = 3.0f;
    constexpr float kFar = 7.0f;
    const std::array onlyTheFirst{TargetAt(At({}))};
    const std::array secondEmpty{TargetAt(At({})), ParticleTargetInput{}};
    for (const ParticleWrap wrap : {ParticleWrap::Clamp, ParticleWrap::Repeat, ParticleWrap::Mirror})
    {
        SCOPED_TRACE(static_cast<int>(wrap));
        const auto curve = SizeOver({.Driver = ParticleDriver::DistanceToTarget2, .Minimum = 1.0f, .Maximum = 5.0f, .Wrap = wrap}, kNear, kFar);
        for (const std::span<const ParticleTargetInput> targets :
             {std::span<const ParticleTargetInput>{}, std::span<const ParticleTargetInput>{onlyTheFirst},
              std::span<const ParticleTargetInput>{secondEmpty}})
        {
            auto input = Input();
            input.Targets = targets;
            EXPECT_EQ(SizeAt({}, curve, input), kFar);
        }
    }
}

TEST(ParticleDistance, ADistanceBeyondTheRangeFollowsTheWrap)
{
    const std::array targets{TargetAt(At({5, 0, 0}))};
    auto input = Input();
    input.Targets = targets;
    struct Case
    {
        ParticleWrap Wrap;
        float Read;
    };
    for (const Case& test : {Case{ParticleWrap::Clamp, 1.0f}, Case{ParticleWrap::Repeat, 0.25f}, Case{ParticleWrap::Mirror, 0.75f}})
    {
        SCOPED_TRACE(static_cast<int>(test.Wrap));
        EXPECT_NEAR(SizeAt({}, SizeOver({.Driver = ParticleDriver::DistanceToTarget1, .Maximum = 4.0f, .Wrap = test.Wrap}), input),
                    test.Read, 1e-5f);
    }
}

TEST(ParticleDistance, AnEmitterIn2DMeasuresOnItsPlane)
{
    const std::array targets{TargetAt(At({3, 4, 12}))};
    auto input = Input();
    input.Targets = targets;
    EXPECT_NEAR(DistanceAt({}, ParticleDriver::DistanceToTarget1, input), 13.0f, 1e-4f);
    input.Planar = true;
    EXPECT_NEAR(DistanceAt({}, ParticleDriver::DistanceToTarget1, input), 5.0f, 1e-4f);

    // In Local Space the plane turns with the emitter: a quarter turn about X puts it on the world's X and Z.
    const Matrix4x4 turned(glm::rotate(glm::mat4(1.0f), glm::radians(90.0f), glm::vec3(1, 0, 0)));
    input.Transform = &turned;
    input.LocalSpace = true;
    EXPECT_NEAR(DistanceAt({}, ParticleDriver::DistanceToTarget1, input), std::sqrt(9.0f + 144.0f), 1e-4f);
}

TEST(ParticleDistance, AnEmitterIn2DThatMovesAcrossItsPlaneStaysAsNear)
{
    auto document = Resting({3, 0, 0});
    Append(document, SizeOver({.Driver = ParticleDriver::DistanceToEmitter, .Maximum = kRange}));
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 4);
    auto input = Input();
    input.Planar = true;
    AdvanceFrames(runtime, input, 2);
    const Matrix4x4 across = At({0, 0, 4});
    input.Transform = &across;
    AdvanceFrames(runtime, input, 2);
    ASSERT_EQ(runtime.Count(), 1u);
    EXPECT_NEAR(kRange * runtime.Channels().Sizes()[0], 3.0f, 1e-4f);
}

TEST(ParticleDistance, ACurveInUseNamesItsSlotInEveryProcessor)
{
    int processors = 0;
    ParticleProcessorRegistry::ForEach([&processors](const ParticleProcessorDescriptor& descriptor)
                                       {
        const auto hasInput = [](const ParticleParameterField& field)
        { return field.Kind == ParticleParameterKind::ValueInput; };
        if (std::none_of(descriptor.Parameters.begin(), descriptor.Parameters.end(), hasInput))
            return;
        SCOPED_TRACE(std::string(descriptor.Id));
        ++processors;
        auto processor = MakeProcessorInstance(descriptor);
        ParticleValue* value = nullptr;
        ForEachParticleParameter(descriptor, [&](const ParticleParameter& parameter)
                                 {
            void* parameters = processor.Parameters.data();
            if (parameter.Kind() == ParticleParameterKind::ValueInput)
                ParticleParameterPointer<ParticleValueInput>(parameters, *parameter.Field)->Driver = ParticleDriver::DistanceToTarget3;
            if (parameter.Kind() == ParticleParameterKind::Value && !value)
                value = ParticleParameterPointer<ParticleValue>(parameters, *parameter.Field); });
        ASSERT_NE(value, nullptr);
        const auto slotsOf = [](const ParticleProcessorInstance& instance)
        {
            auto document = EmptyStack(1.0f);
            Append(document, instance);
            return Compile(document)->TargetSlots;
        };
        *value = 1.0f;
        EXPECT_EQ(slotsOf(processor), 0u) << "no value is a curve";
        *value = ParticleValue::MakeCurve({{0.0f, 1.0f}, {1.0f, 2.0f}});
        EXPECT_EQ(slotsOf(processor), 0b100u);
        processor.Enabled = false;
        EXPECT_EQ(slotsOf(processor), 0u) << "switched off"; });
    EXPECT_GE(processors, 9);
}

TEST(ParticleDistance, TheSlotsOfAnAnchorAndOfADistanceAddUp)
{
    auto document = EmptyStack(1.0f);
    ParticleAttractParameters attract{.Anchor = ParticleAnchor::Target4, .Input = {.Driver = ParticleDriver::DistanceToTarget1}};
    attract.Strength = ParticleValue::MakeCurve({{0.0f, 1.0f}, {1.0f, 2.0f}});
    Append(document, Processor(ParticleAttractProcessor(), attract));
    Append(document, SizeOver({.Driver = ParticleDriver::DistanceToEmitter}));
    EXPECT_EQ(Compile(document)->TargetSlots, 0b1001u);
}

TEST(ParticleDistance, AStackWithoutADistancePlacesNoTarget)
{
    // Every target slot of the emitter has an entity, and the stack has a curve over each of the other inputs.
    const std::array targets{TargetAt(At({1, 0, 0})), TargetAt(At({2, 0, 0})), TargetAt(At({3, 0, 0})), TargetAt(At({4, 0, 0}))};
    auto withTargets = Input();
    withTargets.Targets = targets;
    auto document = Resting({1, 2, 3}, 8);
    Append(document, MakeProcessorInstance(CountingProcessor()));
    int others = 0;
    for (const auto& option : ParticleDriverOptions())
        if (const auto driver = static_cast<ParticleDriver>(option.Value); !IsDistance(driver))
        {
            Append(document, SizeOver({.Driver = driver}));
            ++others;
        }
    ASSERT_EQ(others, 11);

    constexpr int kTicks = 30;
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 8);
    g_Seen = {};
    AdvanceFrames(runtime, withTargets, kTicks);
    const int runs = g_Seen.Runs;
    EXPECT_GE(runs, kTicks - 1);
    EXPECT_EQ(g_Seen.RunsWithTargets, 0);

    // One curve over a distance has the targets placed in every tick, and runs the other processors no more often.
    Append(document, SizeOver({.Driver = ParticleDriver::DistanceToTarget2}));
    ParticleRuntime measuring;
    measuring.Bind(Compile(document), 8);
    g_Seen = {};
    AdvanceFrames(measuring, withTargets, kTicks);
    EXPECT_EQ(g_Seen.Runs, runs);
    EXPECT_EQ(g_Seen.RunsWithTargets, runs);
}

TEST(ParticleDistance, SteadyFramesAllocateNothing)
{
    auto document = Resting({1, 0, 0}, 64);
    for (const ParticleDriver driver : kDistances)
        Append(document, SizeOver({.Driver = driver, .Maximum = kRange}));
    std::array targets{TargetAt(At({3, 0, 0})), ParticleTargetInput{}};
    auto input = Input();
    input.Targets = targets;
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 64);
    AdvanceFrames(runtime, input, 30);
    ASSERT_EQ(runtime.Count(), 64u);
    const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    for (int frame = 0; frame < 60; ++frame)
    {
        targets[0].Transform = At({3, 0.01f * static_cast<float>(frame), 0});
        targets[1].IsSet = frame % 20 < 10;
        runtime.Advance(input, kFrame);
    }
    EXPECT_EQ(allocations.Count(), 0u);
}

TEST(ParticleStack, TheSavedNamesAndNumbersOfTheInputsAreRead)
{
    struct Saved
    {
        const char* Name;
        ParticleDriver Driver;
        // The number that a cooked stack holds.
        int Number;
    };
    for (const Saved& saved : {Saved{"normalizedAge", ParticleDriver::NormalizedAge, 0},
                               Saved{"age", ParticleDriver::Age, 1},
                               Saved{"phaseAge", ParticleDriver::PhaseAge, 2},
                               Saved{"random", ParticleDriver::Random, 3},
                               Saved{"speed", ParticleDriver::Speed, 4},
                               Saved{"size", ParticleDriver::Size, 5},
                               Saved{"emitterSpeed", ParticleDriver::EmitterSpeed, 6},
                               Saved{"custom0", ParticleDriver::Custom0, 7},
                               Saved{"custom1", ParticleDriver::Custom1, 8},
                               Saved{"custom2", ParticleDriver::Custom2, 9},
                               Saved{"custom3", ParticleDriver::Custom3, 10},
                               Saved{"distanceToEmitter", ParticleDriver::DistanceToEmitter, 11},
                               Saved{"distanceToTarget1", ParticleDriver::DistanceToTarget1, 12},
                               Saved{"distanceToTarget2", ParticleDriver::DistanceToTarget2, 13},
                               Saved{"distanceToTarget3", ParticleDriver::DistanceToTarget3, 14},
                               Saved{"distanceToTarget4", ParticleDriver::DistanceToTarget4, 15}})
    {
        SCOPED_TRACE(saved.Name);
        const std::string json =
            std::string(R"({"version":1,"entryPhase":1,"lifetime":5,"phases":[{"id":1,"label":"Spawn","processors":[)") +
            R"({"type":"property","id":2,"stage":"update","parameters":{"target":"size","input":{"driver":")" + saved.Name +
            R"(","minimum":0,"maximum":0.5}}}]}]})";
        StackDocument document;
        std::vector<StackDiagnostic> diagnostics;
        ASSERT_TRUE(ParseParticleStack(json, document, diagnostics)) << Describe(diagnostics);
        const auto& input = FindProcessor(document, 2)->Params<ParticlePropertyParameters>().Input;
        EXPECT_EQ(input.Driver, saved.Driver);
        EXPECT_EQ(static_cast<int>(input.Driver), saved.Number);
        EXPECT_NE(SerializeParticleStack(document, -1).find(std::string("\"driver\":\"") + saved.Name + "\""), std::string::npos);

        std::vector<uint8> cooked;
        std::string error;
        ASSERT_TRUE(WriteParticleStackBinary(document, cooked, error)) << error;
        StackDocument read;
        ASSERT_TRUE(ReadParticleStackBinary(cooked, read, diagnostics)) << Describe(diagnostics);
        EXPECT_EQ(FindProcessor(read, 2)->Params<ParticlePropertyParameters>().Input.Driver, saved.Driver);
    }
}
