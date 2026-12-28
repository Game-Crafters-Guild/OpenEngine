#include "Particles/Processors/ParticleNoiseProcessor.h"

#include "Mathematics/Float8.h"
#include "Mathematics/Uint32x8.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/WorldPosition.h"
#include "Noise/Gradient/GradientCurl3DRow.h"
#include "Processors/ParticleBuiltInProcessors.h"
#include "Processors/ParticleProcessorOptions.h"
#include "Processors/ParticleValueSamples.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>

GE_REFLECT(GameEngine::Particles::ParticleNoiseParameters, Mode, Algorithm, Octaves, OctaveMultiplier, OctaveScale,
           Axes, Rotation, SizeModulation, Input, Strength, Wavelength, Scroll);

namespace GameEngine::Particles
{
namespace
{
using Mathematics::Float8;
using Mathematics::Vector3;
using Parameters = ParticleNoiseParameters;

constexpr uint32 kMaximumOctaves = 4;
constexpr float kMaximumSize = 10000.0f;
constexpr uint32 kRotationStream = 3;
constexpr uint32 kFieldOffsetStream = 4;
// The analytic field repeats every 2 pi field units along each axis and in time.
constexpr double kAnalyticPeriod = 6.283185307179586;
// The gradient field repeats every this many lattice cells along each axis (GradientCurl3D's wrap).
constexpr double kGradientPeriod = 256.0;
// Shortest wavelength a sample uses, so the field's frequency stays finite.
constexpr float kMinimumWavelength = 0.001f;
// Where Execute's sampled values sit: Strength, Wavelength and Scroll, in that order.
constexpr uint32 kStrengthValue = 0;
constexpr uint32 kWavelengthValue = 1;
constexpr uint32 kScrollValue = 2;
// The field is sampled for this many particles at a time.
constexpr size_t kRowLanes = Float8::kLaneCount;

constexpr std::array<ParticleEnumOption, 2> kModes = {{
    {"force", "Force", static_cast<uint32>(ParticleNoiseMode::Force), "particle-choice-move"},
    {"displacement", "Displacement", static_cast<uint32>(ParticleNoiseMode::Displacement), "particle-choice-move"},
}};

constexpr std::array<ParticleEnumOption, 2> kAlgorithms = {{
    {"analytic", "Analytic", static_cast<uint32>(ParticleNoiseAlgorithm::Analytic)},
    {"gradient", "Gradient", static_cast<uint32>(ParticleNoiseAlgorithm::Gradient)},
}};

bool HasOctaves(const void* parameters)
{
    return static_cast<const Parameters*>(parameters)->Octaves > 1;
}

bool UsesCurves(const void* parameters)
{
    const auto& settings = *static_cast<const Parameters*>(parameters);
    return settings.Strength.UsesCurve() || settings.Wavelength.UsesCurve() || settings.Scroll.UsesCurve();
}

constexpr ParticleParameterField kFields[] = {
    {.Name = "Mode", .Label = "Motion", .Tooltip = "Force bends velocity; displacement moves position directly", .Kind = ParticleParameterKind::Enum, .Options = kModes},
    {.Name = "Algorithm", .Label = "Field", .Tooltip = "Analytic costs less; gradient noise shows no repeating pattern", .Kind = ParticleParameterKind::Enum, .Options = kAlgorithms},
    {.Name = "Octaves", .Label = "Octaves", .Tooltip = "Layers of the field, each at a shorter wavelength", .Kind = ParticleParameterKind::UInt, .Minimum = 1.0f, .Maximum = static_cast<float>(kMaximumOctaves)},
    {.Name = "OctaveMultiplier", .Label = "Octave Strength", .Tooltip = "Strength of each octave relative to the last", .Kind = ParticleParameterKind::Float, .Minimum = 0.0f, .Maximum = 1.0f, .Visible = HasOctaves},
    {.Name = "OctaveScale", .Label = "Octave Frequency", .Tooltip = "Frequency of each octave relative to the last", .Kind = ParticleParameterKind::Float, .Minimum = 1.0f, .Maximum = 8.0f, .Visible = HasOctaves},
    {.Name = "Axes", .Label = "Axis Weights", .Tooltip = "How much of the field applies along each axis", .Kind = ParticleParameterKind::Vector3, .ComponentLabels = kParticleVectorLabels},
    {.Name = "Rotation", .Label = "Rotation", .Tooltip = "Spin the field adds, in radians per second", .Kind = ParticleParameterKind::Float},
    {.Name = "SizeModulation", .Label = "Size Modulation", .Tooltip = "Relative size change around the birth size", .Kind = ParticleParameterKind::Float},
    {.Name = "Input", .Label = "Curve Input", .Tooltip = "What the curves are evaluated at", .Kind = ParticleParameterKind::ValueInput, .Visible = UsesCurves},
    {.Name = "Strength", .Label = "Strength", .Tooltip = "Force or displacement per second", .Kind = ParticleParameterKind::Value},
    {.Name = "Wavelength", .Label = "Wavelength", .Tooltip = "World distance over which the field varies", .Kind = ParticleParameterKind::Value},
    {.Name = "Scroll", .Label = "Scroll Speed", .Tooltip = "How fast the field changes over time", .Kind = ParticleParameterKind::Value},
};

// Closed-form curl of A = (sin(y+t)cos(z-t), sin(z+t)cos(x-t), sin(x+t)cos(y-t)) at a point in field
// units: spatially coherent and divergence-free.
Vector3 AnalyticCurl(const Vector3& point, float time)
{
    const float x = point.x;
    const float y = point.y;
    const float z = point.z;
    return {-std::sin(x + time) * std::sin(y - time) - std::cos(z + time) * std::cos(x - time),
            -std::sin(y + time) * std::sin(z - time) - std::cos(x + time) * std::cos(y - time),
            -std::sin(z + time) * std::sin(x - time) - std::cos(y + time) * std::cos(z - time)};
}

// Where one emitter's processor samples the analytic field, in field units: a seeded offset within one
// period, so emitters at one place, or two noise processors in one stack, do not push alike.
Vector3 AnalyticFieldOffset(uint32 seed, uint32 processorId)
{
    const auto component = [seed, processorId](uint32 axis)
    { return ParticleRandom(seed, axis, processorId, kFieldOffsetStream) * static_cast<float>(kAnalyticPeriod); };
    return {component(0), component(1), component(2)};
}

// The field's time argument: the emitter's clock times the scroll speed. The analytic field is periodic
// in time, so its argument is wrapped in double precision and stays exact however long the emitter runs.
// Used once per tick for a scroll every particle shares.
float FieldTime(bool gradient, double elapsed, float scroll)
{
    const double time = elapsed * static_cast<double>(scroll);
    return static_cast<float>(gradient ? time : std::fmod(time, kAnalyticPeriod));
}

// The emitter's clock split once per tick into whole analytic periods and the remainder, so a particle
// with a scroll of its own wraps its field time in float.
struct FieldClock
{
    double Elapsed = 0.0;
    float Periods = 0.0f;
    float Remainder = 0.0f;
};

FieldClock SplitFieldClock(double elapsed)
{
    const double periods = std::floor(elapsed / kAnalyticPeriod);
    return {elapsed, static_cast<float>(periods), static_cast<float>(elapsed - periods * kAnalyticPeriod)};
}

// FieldTime for one particle's scroll. (periods * P + remainder) * scroll equals
// P * fract(periods * scroll) + remainder * scroll up to whole periods, which the analytic field does not
// see. Periods stay exact in float for 2^24 of them (about three years of emitter time); the product
// rounds by at most half a float step of periods * scroll, 0.0015 radians after a day at a scroll of 0.3.
float ParticleFieldTime(bool gradient, const FieldClock& clock, float scroll)
{
    if (gradient)
        return static_cast<float>(clock.Elapsed * static_cast<double>(scroll));
    const float turns = clock.Periods * scroll;
    return static_cast<float>(kAnalyticPeriod) * (turns - std::floor(turns)) + clock.Remainder * scroll;
}

// One axis of the anchor in field units, reduced by the field's period in double: the field sees the
// same point, and the result stays small and exact at any distance. The zero anchor gives +0.
double AnchorFieldCoordinate(double anchor, float frequency, double period)
{
    const double coordinate = anchor * static_cast<double>(frequency);
    return coordinate - std::floor(coordinate / period) * period;
}

// Where one octave of the field lies for every particle that samples it at one wavelength.
struct FieldOctave
{
    // Field units per meter.
    float Frequency = 1.0f;
    // What an analytic sample adds to its point: the emitter's offset and the anchor.
    Vector3 AnalyticOffset{};
    // What a gradient sample adds to its point: the anchor in whole lattice cells and the rest of a cell.
    Mathematics::Vector3Int AnchorCells{};
    Vector3 AnchorCellFraction{};
};

// The octave of `wavelength` for positions relative to `anchor` (zero for an emitter that simulates locally). The
// anchor enters in double, so the field is one function of the world point.
FieldOctave MakeFieldOctave(bool gradient, const Mathematics::WorldPosition& anchor, float wavelength,
                            const Vector3& analyticOffset)
{
    FieldOctave field;
    const float frequency = 1.0f / std::max(std::fabs(wavelength), kMinimumWavelength);
    field.Frequency = frequency;
    if (!gradient)
    {
        const Vector3 anchorPhase{static_cast<float>(AnchorFieldCoordinate(anchor.X, frequency, kAnalyticPeriod)),
                                  static_cast<float>(AnchorFieldCoordinate(anchor.Y, frequency, kAnalyticPeriod)),
                                  static_cast<float>(AnchorFieldCoordinate(anchor.Z, frequency, kAnalyticPeriod))};
        field.AnalyticOffset = analyticOffset + anchorPhase;
        return field;
    }
    const Mathematics::Vector3F64 cells(AnchorFieldCoordinate(anchor.X, frequency, kGradientPeriod),
                                        AnchorFieldCoordinate(anchor.Y, frequency, kGradientPeriod),
                                        AnchorFieldCoordinate(anchor.Z, frequency, kGradientPeriod));
    field.AnchorCells = Mathematics::Vector3Int(static_cast<int32>(std::floor(cells.X)), static_cast<int32>(std::floor(cells.Y)),
                                                static_cast<int32>(std::floor(cells.Z)));
    field.AnchorCellFraction = Vector3{static_cast<float>(cells.X - field.AnchorCells.x),
                                       static_cast<float>(cells.Y - field.AnchorCells.y),
                                       static_cast<float>(cells.Z - field.AnchorCells.z)};
    return field;
}

using FieldOctaves = std::array<FieldOctave, kMaximumOctaves>;

// One octave of the gradient field for the particles of a row, one lane for each particle.
struct GradientOctaveRow
{
    Float8 Frequency;
    Noise::Float8Vector3 AnchorCellFraction;
    Noise::Uint32x8Vector3 AnchorCells;
};

using GradientOctaveRows = std::array<GradientOctaveRow, kMaximumOctaves>;

// Octave `octave` of the field that each lane samples.
GradientOctaveRow MakeGradientOctaveRow(const std::array<FieldOctaves, kRowLanes>& lanes, uint32 octave)
{
    alignas(32) std::array<float, kRowLanes> values;
    alignas(32) std::array<uint32, kRowLanes> cells;
    GradientOctaveRow row;
    for (size_t lane = 0; lane < kRowLanes; ++lane)
        values[lane] = lanes[lane][octave].Frequency;
    row.Frequency = Float8::Load(values);
    for (size_t axis = 0; axis < 3; ++axis)
    {
        for (size_t lane = 0; lane < kRowLanes; ++lane)
        {
            values[lane] = lanes[lane][octave].AnchorCellFraction[axis];
            cells[lane] = static_cast<uint32>(lanes[lane][octave].AnchorCells[axis]);
        }
        row.AnchorCellFraction[axis] = Float8::Load(values);
        row.AnchorCells[axis] = Mathematics::Uint32x8::Load(cells);
    }
    return row;
}

// The field that one batch of particles samples. Both fields are sampled in field units, so neither grows stronger
// as the wavelength shrinks. The octaves are summed by weight; TotalWeight() is the sum of the weights.
class NoiseField
{
public:
    NoiseField(const ParticleProcessorContext& context, const Parameters& parameters,
               const ParticleValueSamples& samples)
        : m_Parameters(parameters)
        , m_Samples(samples)
        , m_Gradient(parameters.Algorithm == ParticleNoiseAlgorithm::Gradient)
        , m_Octaves(std::clamp(parameters.Octaves, 1u, kMaximumOctaves))
        , m_Seed(context.Emitter.Seed ^ context.ProcessorId)
        , m_Anchor(context.Emitter.LocalSpace ? Mathematics::WorldPosition{} : context.Emitter.SimulationOrigin)
        , m_AnalyticOffset(AnalyticFieldOffset(context.Emitter.Seed, context.ProcessorId))
        , m_SharedScroll(samples.IsUniform[kScrollValue])
        , m_SharedWavelength(samples.IsUniform[kWavelengthValue])
    {
        // Both fields scroll with the emitter's clock, so every particle sees one moving field and particles
        // born at one point at different times are pushed different ways.
        if (m_SharedScroll)
            m_SharedTime = FieldTime(m_Gradient, context.Emitter.Elapsed, samples.Uniform[kScrollValue]);
        else
            m_Clock = SplitFieldClock(context.Emitter.Elapsed);
        // A wavelength that every particle shares puts the octaves in one place for the whole batch.
        if (m_SharedWavelength)
        {
            m_SharedOctaves = MakeOctaves(samples.Uniform[kWavelengthValue]);
            if (m_Gradient)
                m_SharedGradientOctaves = MakeGradientOctaves(0, 0);
        }
        float weight = 1.0f;
        for (uint32 octave = 0; octave < m_Octaves; ++octave)
        {
            m_TotalWeight += weight;
            weight *= parameters.OctaveMultiplier;
        }
    }

    float TotalWeight() const
    {
        return m_TotalWeight;
    }

    // The field at each particle of `row` (at most kRowLanes), which starts at index `first` of the batch.
    void SampleRow(std::span<const Vector3> positions, std::span<const uint32> row, size_t first,
                   std::array<Vector3, kRowLanes>& outCurls) const
    {
        if (!m_Gradient)
        {
            for (size_t lane = 0; lane < row.size(); ++lane)
                outCurls[lane] = SampleAnalytic(positions[row[lane]], first + lane);
            return;
        }
        if (m_SharedWavelength)
            SumGradientOctaves(m_SharedGradientOctaves, positions, row, first, outCurls);
        else
            SumGradientOctaves(MakeGradientOctaves(first, row.size()), positions, row, first, outCurls);
    }

private:
    float Time(size_t particle) const
    {
        return m_SharedScroll ? m_SharedTime
                              : ParticleFieldTime(m_Gradient, m_Clock, m_Samples.Get(kScrollValue, particle));
    }

    // The octaves of the field that starts at `wavelength`, each OctaveScale times as fine as the one before it.
    FieldOctaves MakeOctaves(float wavelength) const
    {
        FieldOctaves octaves;
        for (uint32 octave = 0; octave < m_Octaves; ++octave)
        {
            octaves[octave] = MakeFieldOctave(m_Gradient, m_Anchor, wavelength, m_AnalyticOffset);
            wavelength /= m_Parameters.OctaveScale;
        }
        return octaves;
    }

    // The octaves of the `count` particles from `first`. A lane past them has the shared octaves or empty ones.
    GradientOctaveRows MakeGradientOctaves(size_t first, size_t count) const
    {
        std::array<FieldOctaves, kRowLanes> lanes;
        lanes.fill(m_SharedOctaves);
        for (size_t lane = 0; lane < count; ++lane)
            lanes[lane] = MakeOctaves(m_Samples.Get(kWavelengthValue, first + lane));
        GradientOctaveRows rows;
        for (uint32 octave = 0; octave < m_Octaves; ++octave)
            rows[octave] = MakeGradientOctaveRow(lanes, octave);
        return rows;
    }

    Vector3 SampleAnalytic(const Vector3& position, size_t particle) const
    {
        if (m_SharedWavelength)
            return SumAnalyticOctaves(m_SharedOctaves, position, Time(particle));
        return SumAnalyticOctaves(MakeOctaves(m_Samples.Get(kWavelengthValue, particle)), position, Time(particle));
    }

    Vector3 SumAnalyticOctaves(const FieldOctaves& octaves, const Vector3& position, float time) const
    {
        Vector3 curl{};
        float weight = 1.0f;
        for (uint32 octave = 0; octave < m_Octaves; ++octave)
        {
            const Vector3 point = position * octaves[octave].Frequency;
            curl = curl + AnalyticCurl(point + octaves[octave].AnalyticOffset, time) * weight;
            weight *= m_Parameters.OctaveMultiplier;
        }
        return curl;
    }

    // Eight lanes at a time. A lane past the row samples the zero point and is not written.
    void SumGradientOctaves(const GradientOctaveRows& octaves, std::span<const Vector3> positions,
                            std::span<const uint32> row, size_t first, std::array<Vector3, kRowLanes>& outCurls) const
    {
        alignas(32) std::array<std::array<float, kRowLanes>, 3> planes{};
        alignas(32) std::array<float, kRowLanes> times{};
        for (size_t lane = 0; lane < row.size(); ++lane)
        {
            const Vector3& position = positions[row[lane]];
            for (size_t axis = 0; axis < 3; ++axis)
                planes[axis][lane] = position[axis];
            times[lane] = Time(first + lane);
        }
        const Noise::Float8Vector3 position = {Float8::Load(planes[0]), Float8::Load(planes[1]), Float8::Load(planes[2])};
        const Float8 time = Float8::Load(times);
        Noise::Float8Vector3 curl;
        float weight = 1.0f;
        for (uint32 index = 0; index < m_Octaves; ++index)
        {
            const GradientOctaveRow& octave = octaves[index];
            Noise::Float8Vector3 point;
            for (size_t axis = 0; axis < 3; ++axis)
                point[axis] = position[axis] * octave.Frequency + time + octave.AnchorCellFraction[axis];
            const Noise::Float8Vector3 sample = Noise::GradientCurl3DRow(point, octave.AnchorCells, m_Seed);
            for (size_t axis = 0; axis < 3; ++axis)
                curl[axis] = curl[axis] + sample[axis] * Float8::Broadcast(weight);
            weight *= m_Parameters.OctaveMultiplier;
        }
        for (size_t axis = 0; axis < 3; ++axis)
            curl[axis].Store(planes[axis]);
        for (size_t lane = 0; lane < row.size(); ++lane)
            outCurls[lane] = {planes[0][lane], planes[1][lane], planes[2][lane]};
    }

    const Parameters& m_Parameters;
    const ParticleValueSamples& m_Samples;
    bool m_Gradient;
    uint32 m_Octaves;
    uint32 m_Seed;
    Mathematics::WorldPosition m_Anchor;
    Vector3 m_AnalyticOffset;
    bool m_SharedScroll;
    bool m_SharedWavelength;
    float m_SharedTime = 0.0f;
    float m_TotalWeight = 0.0f;
    FieldClock m_Clock;
    FieldOctaves m_SharedOctaves;
    GradientOctaveRows m_SharedGradientOctaves;
};

ParticleChannelMask Channels(const void* parameters)
{
    const auto& settings = *static_cast<const Parameters*>(parameters);
    ParticleChannelMask mask = ChannelBit(ParticleChannel::Position) |
                               ChannelBit(settings.Mode == ParticleNoiseMode::Displacement ? ParticleChannel::Position
                                                                                       : ParticleChannel::Velocity);
    if (settings.SizeModulation != 0.0f)
        mask |= ChannelBits(ParticleChannel::Size, ParticleChannel::BirthSize);
    if (settings.Rotation != 0.0f)
        mask |= ChannelBits(ParticleChannel::Rotation, ParticleChannel::SpawnIndex);
    return mask;
}

void Execute(ParticleProcessorContext& context)
{
    const auto& parameters = context.Params<Parameters>();
    const ParticleValue values[] = {parameters.Strength, parameters.Wavelength, parameters.Scroll};
    const auto samples = SampleParticleValues(context, parameters.Input, values);
    auto positions = context.Channels.Positions();
    auto velocities = context.Channels.Velocities();
    const auto spawns = context.Channels.SpawnIndices();
    const bool displace = parameters.Mode == ParticleNoiseMode::Displacement;
    const bool modulateSize = parameters.SizeModulation != 0.0f;
    const bool rotate = parameters.Rotation != 0.0f;
    auto sizes = modulateSize ? context.Channels.Sizes() : std::span<float>{};
    const auto birthSizes = modulateSize ? context.Channels.Get<float>(ParticleChannel::BirthSize) : std::span<float>{};
    auto rotations = rotate ? context.Channels.Rotations() : std::span<float>{};
    const NoiseField field(context, parameters, samples);
    const float total = field.TotalWeight();
    std::array<Vector3, kRowLanes> curls;
    for (size_t k = 0; k < context.Particles.size(); ++k)
    {
        const size_t lane = k % kRowLanes;
        if (lane == 0)
            field.SampleRow(positions, context.Particles.subspan(k, std::min(kRowLanes, context.Particles.size() - k)), k,
                            curls);
        const uint32 i = context.Particles[k];
        const Vector3& curl = curls[lane];
        const float amount = samples.Get(kStrengthValue, k) * context.DeltaTime / total;
        const Vector3 delta{curl.x * parameters.Axes.x * amount, curl.y * parameters.Axes.y * amount, curl.z * parameters.Axes.z * amount};
        if (displace)
            positions[i] = positions[i] + delta;
        else
            velocities[i] = velocities[i] + delta;
        const float normalized = curl.x / total * 0.5f;
        if (modulateSize)
            sizes[i] = std::clamp(birthSizes[i] * (1.0f + normalized * parameters.SizeModulation), 0.0f, kMaximumSize);
        if (rotate)
            rotations[i] += normalized * parameters.Rotation *
                            (ParticleRandom(context.Emitter.Seed, spawns[i], context.ProcessorId, kRotationStream) *
                                 2.0f -
                             1.0f) *
                            context.DeltaTime;
    }
}
} // namespace

ParticleProcessorDescriptor MakeNoiseProcessorDescriptor()
{
    ParticleProcessorDescriptor descriptor;
    descriptor.Id = "noise";
    descriptor.DisplayName = "Noise";
    descriptor.Description = "Turbulence from a divergence-free curl field";
    descriptor.IconClass = "particle-choice-noise";
    descriptor.Category = "Forces";
    descriptor.Stages = StageBit(ParticleStage::Update);
    descriptor.DefaultStage = ParticleStage::Update;
    descriptor.ParameterChannels = Channels;
    descriptor.Execute = Execute;
    BindParticleParameters<Parameters>(descriptor, kFields);
    return descriptor;
}

const ParticleProcessorDescriptor& ParticleNoiseProcessor()
{
    return FindBuiltInParticleProcessor("noise");
}

} // namespace GameEngine::Particles
