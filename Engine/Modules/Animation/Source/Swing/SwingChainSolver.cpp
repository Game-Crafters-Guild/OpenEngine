#include "Animation/Swing/SwingChainSolver.h"

#include "Animation/QuaternionMath.h"

#include "Mathematics/Angle.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Quaternion.h"

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

namespace GameEngine
{
namespace Animation
{

namespace
{

using Mathematics::Matrix4x4;
using Mathematics::Vector3;

constexpr float kSubstepSeconds = SwingChainSolver::kStepSeconds / static_cast<float>(SwingChainSolver::kSubsteps);
// A sum of frame times this close to a whole step takes the step, so float rounding does not lose one.
constexpr float kStepToleranceSeconds = 1.0e-6f;
// A particle that moves less than this in one fixed step is at rest, meters.
constexpr float kRestMeters = 1.0e-4f;
// A change of wind larger than this wakes a sleeping chain, meters per second.
constexpr float kWakeWindMetersPerSecond = 0.01f;
// Acceleration of a particle for each meter per second of wind, per second (an estimate).
constexpr float kWindDragPerSecond = 2.0f;
const Vector3 kDown(0.0f, -1.0f, 0.0f);

Vector3 FramePosition(const Matrix4x4& frame)
{
    return frame.TransformPoint(Vector3());
}

Vector3 FrameDirection(const Matrix4x4& frame, const Vector3& direction)
{
    return frame.TransformPoint(direction) - frame.TransformPoint(Vector3());
}

// A unit direction at right angles to `direction`.
Vector3 AnyPerpendicular(const Vector3& direction)
{
    return Vector3::Cross(direction, Vector3(0.0f, 0.0f, 1.0f)).NormalizeOr(Vector3(1.0f, 0.0f, 0.0f));
}

// `direction` turned back into the cone around `animatedDirection` whose half angle has the given cosine.
Vector3 ClampToCone(const Vector3& direction, const Vector3& animatedDirection, float cosineOfLargestSwing)
{
    const float cosine = Vector3::Dot(animatedDirection, direction);
    if (cosine >= cosineOfLargestSwing)
        return direction;
    const Vector3 across = (direction - animatedDirection * cosine).NormalizeOr(AnyPerpendicular(animatedDirection));
    const float sine = std::sqrt(std::max(0.0f, 1.0f - cosineOfLargestSwing * cosineOfLargestSwing));
    return animatedDirection * cosineOfLargestSwing + across * sine;
}

// `value` in [lowest, highest]; `fallback` when `value` is not finite.
float FiniteIn(float value, float fallback, float lowest, float highest)
{
    return std::clamp(std::isfinite(value) ? value : fallback, lowest, highest);
}

// `settings` with each value in its range. A value that is not finite takes the default of SwingSettings. A period
// shorter than one fixed step is not stable in the substeps, so it swings as one fixed step.
SwingSettings InRange(const SwingSettings& settings)
{
    const SwingSettings defaults;
    const float most = std::numeric_limits<float>::max();
    SwingSettings values;
    values.SwingPeriodSeconds =
        FiniteIn(settings.SwingPeriodSeconds, defaults.SwingPeriodSeconds, SwingChainSolver::kStepSeconds, most);
    values.SettlingHalfLifeSeconds =
        FiniteIn(settings.SettlingHalfLifeSeconds, defaults.SettlingHalfLifeSeconds, 0.0f, most);
    values.LargestSwingDegrees = FiniteIn(settings.LargestSwingDegrees, defaults.LargestSwingDegrees, 0.0f, 180.0f);
    values.GravityShare = FiniteIn(settings.GravityShare, defaults.GravityShare, 0.0f, 1.0f);
    values.SideStiffness = FiniteIn(settings.SideStiffness, defaults.SideStiffness, 0.0f, 1.0f);
    values.SideSlack = FiniteIn(settings.SideSlack, defaults.SideSlack, 0.0f, most);
    values.ThicknessMillimeters = FiniteIn(settings.ThicknessMillimeters, defaults.ThicknessMillimeters, 0.0f, most);
    values.Weight = FiniteIn(settings.Weight, defaults.Weight, 0.0f, 1.0f);
    return values;
}

} // namespace

SwingSettings SwingSettingsForKind(SwingKind kind)
{
    SwingSettings settings;
    switch (kind)
    {
    case SwingKind::Panel:
        settings.SwingPeriodSeconds = 0.9f;
        settings.SettlingHalfLifeSeconds = 0.15f;
        settings.LargestSwingDegrees = 80.0f;
        settings.SideStiffness = 0.5f;
        settings.SideSlack = 0.10f;
        settings.ThicknessMillimeters = 30.0f;
        break;
    case SwingKind::Hood:
        settings.SwingPeriodSeconds = 0.5f;
        settings.SettlingHalfLifeSeconds = 0.10f;
        settings.LargestSwingDegrees = 30.0f;
        settings.SideStiffness = 0.6f;
        settings.SideSlack = 0.15f;
        settings.ThicknessMillimeters = 25.0f;
        break;
    case SwingKind::Strip:
        settings.SwingPeriodSeconds = 0.6f;
        settings.SettlingHalfLifeSeconds = 0.10f;
        settings.LargestSwingDegrees = 70.0f;
        settings.ThicknessMillimeters = 15.0f;
        break;
    case SwingKind::Braid:
    case SwingKind::Tail:
        settings.SwingPeriodSeconds = 0.6f;
        settings.SettlingHalfLifeSeconds = 0.12f;
        settings.LargestSwingDegrees = 70.0f;
        settings.ThicknessMillimeters = 15.0f;
        break;
    }
    return settings;
}

void SwingChainSolver::Bind(std::span<const Matrix4x4> bindFrames, std::span<const SwingJointRun> chains,
                            std::span<const SwingSideLink> sideLinks, std::span<const BodyShape> shapes,
                            float resetDistance, float unitsPerMeter)
{
    m_UnitsPerMeter = unitsPerMeter;
    m_ResetDistance = resetDistance;
    m_RestDistance = kRestMeters * unitsPerMeter;
    m_WakeWind = kWakeWindMetersPerSecond * unitsPerMeter;
    m_Chains.clear();
    m_AimingJoint.clear();
    m_TargetJoint.clear();
    m_TipOffset.clear();
    m_LengthMeters.clear();
    m_BindInverse.clear();
    for (const SwingJointRun& chain : chains)
    {
        ChainState state;
        state.FirstParticle = static_cast<uint32_t>(m_AimingJoint.size());
        state.ParticleCount = static_cast<uint32_t>(chain.Joints.size());
        ApplySettings(chain.Settings, state);
        m_Chains.push_back(state);
        for (size_t index = 0; index < chain.Joints.size(); ++index)
        {
            const bool isLast = index + 1 == chain.Joints.size();
            const Matrix4x4& frame = bindFrames[chain.Joints[index]];
            const Vector3 tail = isLast ? frame.TransformPoint(chain.TipOffset)
                                        : FramePosition(bindFrames[chain.Joints[index + 1]]);
            m_AimingJoint.push_back(chain.Joints[index]);
            m_TargetJoint.push_back(isLast ? kNoSwingJoint : chain.Joints[index + 1]);
            m_TipOffset.push_back(isLast ? chain.TipOffset : Vector3());
            m_LengthMeters.push_back((tail - FramePosition(frame)).Length());
            m_BindInverse.push_back(Mathematics::Inverse(frame));
        }
    }

    const size_t particleCount = m_AimingJoint.size();
    m_AnimatedHead.resize(particleCount);
    m_AnimatedTail.resize(particleCount);
    m_PoseGravity.resize(particleCount);
    m_Position.resize(particleCount);
    m_LastSubstepPosition.resize(particleCount);
    m_StepStartPosition.resize(particleCount);
    m_SleepTail.resize(particleCount);
    // The solver keeps the shapes in the units of the space.
    m_Shapes.assign(shapes.begin(), shapes.end());
    for (BodyShape& shape : m_Shapes)
    {
        shape.Start = shape.Start * unitsPerMeter;
        shape.End = shape.End * unitsPerMeter;
        shape.RadiusMeters *= unitsPerMeter;
        if (shape.Kind == BodyShapeKind::Plane)
            shape.Normal = shape.Normal.NormalizeOr(Vector3(0.0f, 1.0f, 0.0f));
    }
    m_ShapeStart.resize(shapes.size());
    m_ShapeEnd.resize(shapes.size());
    m_ShapeNormal.resize(shapes.size());
    ReadTargets(SwingStepInput{}, bindFrames);
    m_BindClearance.resize(particleCount * shapes.size());
    for (size_t particle = 0; particle < particleCount; ++particle)
        for (size_t index = 0; index < m_Shapes.size(); ++index)
            m_BindClearance[particle * m_Shapes.size() + index] = Clearance(index, m_AnimatedTail[particle]);
    m_PushLimit.resize(particleCount * shapes.size());
    m_SleepShapePoints.resize(m_Chains.size() * shapes.size() * 2);
    for (const ChainState& chain : m_Chains)
        FindPushLimits(chain);

    // A link of stiffness 0 is kept, so that an edit of the settings can give it a pull.
    m_SideLinks.clear();
    for (const SwingSideLink& link : sideLinks)
    {
        const SwingSettings settings = InRange(chains[link.First].Settings);
        const ChainState& first = m_Chains[link.First];
        const ChainState& second = m_Chains[link.Second];
        const uint32_t depth = std::min(first.ParticleCount, second.ParticleCount);
        for (uint32_t level = 0; level < depth; ++level)
        {
            SideLinkState state;
            state.FirstChain = link.First;
            state.SecondChain = link.Second;
            state.First = first.FirstParticle + level;
            state.Second = second.FirstParticle + level;
            state.RestMeters = (m_AnimatedTail[state.Second] - m_AnimatedTail[state.First]).Length();
            state.LimitMeters = state.RestMeters * (1.0f + settings.SideSlack);
            state.Stiffness = settings.SideStiffness;
            m_SideLinks.push_back(state);
        }
    }
    ResetToTargets();
}

void SwingChainSolver::Reset(std::span<const Matrix4x4> frames)
{
    ReadTargets(SwingStepInput{}, frames);
    ResetToTargets();
}

void SwingChainSolver::ApplySettings(const SwingSettings& authored, ChainState& state) const
{
    const SwingSettings settings = InRange(authored);
    const float angularFrequency = 2.0f * std::numbers::pi_v<float> / settings.SwingPeriodSeconds;
    state.Spring = angularFrequency * angularFrequency;
    state.SpeedKeptPerSubstep = std::pow(0.5f, kSubstepSeconds / settings.SettlingHalfLifeSeconds);
    state.CosineOfLargestSwing = std::cos(Mathematics::ToRadians(settings.LargestSwingDegrees));
    state.GravityShare = settings.GravityShare;
    state.Thickness = settings.ThicknessMillimeters * 0.001f * m_UnitsPerMeter;
    state.Weight = settings.Weight;
}

void SwingChainSolver::SetChainSettings(size_t chain, const SwingSettings& settings)
{
    if (chain >= m_Chains.size())
        return;
    ApplySettings(settings, m_Chains[chain]);
    FindPushLimits(m_Chains[chain]);
    // A sleeping chain wakes, so that a new rest under the new settings is found.
    m_Chains[chain].Asleep = false;
    m_Chains[chain].QuietSteps = 0;
    for (SideLinkState& link : m_SideLinks)
    {
        if (link.FirstChain != chain)
            continue;
        link.LimitMeters = link.RestMeters * (1.0f + InRange(settings).SideSlack);
        link.Stiffness = InRange(settings).SideStiffness;
    }
}

bool SwingChainSolver::TakeChain(size_t chain, const SwingChainSolver& from, size_t fromChain)
{
    if (chain >= m_Chains.size() || fromChain >= from.m_Chains.size() ||
        m_Chains[chain].ParticleCount != from.m_Chains[fromChain].ParticleCount)
        return false;
    ChainState& state = m_Chains[chain];
    const ChainState& fromState = from.m_Chains[fromChain];
    const auto copyParticles = [&](const std::vector<Vector3>& source, std::vector<Vector3>& target) {
        std::copy_n(source.begin() + fromState.FirstParticle, state.ParticleCount, target.begin() + state.FirstParticle);
    };
    copyParticles(from.m_Position, m_Position);
    copyParticles(from.m_LastSubstepPosition, m_LastSubstepPosition);
    copyParticles(from.m_StepStartPosition, m_StepStartPosition);
    copyParticles(from.m_SleepTail, m_SleepTail);
    state.QuietSteps = fromState.QuietSteps;
    state.Asleep = fromState.Asleep;
    state.SleepWind = fromState.SleepWind;
    // The shapes of the two binds can differ; a chain that cannot compare them wakes.
    if (m_Shapes.size() == from.m_Shapes.size())
        std::copy_n(from.m_SleepShapePoints.begin() + fromChain * m_Shapes.size() * 2, m_Shapes.size() * 2,
                    m_SleepShapePoints.begin() + chain * m_Shapes.size() * 2);
    else
        state.Asleep = false;
    m_AccumulatedSeconds = from.m_AccumulatedSeconds;
    return true;
}

bool SwingChainSolver::Step(const SwingStepInput& input, std::span<Matrix4x4> frames)
{
    if (m_Chains.empty())
        return false;
    ReadTargets(input, frames);
    const bool characterMoved = !(input.LastCharacterFrame == Matrix4x4::Identity());
    const bool teleported = FramePosition(input.LastCharacterFrame).Length() > m_ResetDistance;
    if (teleported)
        ResetToTargets();
    else if (characterMoved)
        MoveWithCharacter(input.LastCharacterFrame);
    const bool anyAwake = WakeChains(input.Wind, characterMoved);

    m_AccumulatedSeconds += input.Seconds;
    uint32_t steps = 0;
    while (m_AccumulatedSeconds >= kStepSeconds - kStepToleranceSeconds && steps < kMostStepsPerCall)
    {
        FixedStep(input.Wind);
        m_AccumulatedSeconds -= kStepSeconds;
        ++steps;
    }
    // Only a whole step that the cap left is dropped; a shorter remainder carries to the next call.
    if (m_AccumulatedSeconds >= kStepSeconds - kStepToleranceSeconds)
        m_AccumulatedSeconds = 0.0f;
    WriteFrames(Math::Clamp01(m_AccumulatedSeconds / kStepSeconds), frames);
    return teleported || (input.Seconds > 0.0f && anyAwake);
}

void SwingChainSolver::ReadTargets(const SwingStepInput& input, std::span<const Matrix4x4> frames)
{
    for (const ChainState& chain : m_Chains)
    {
        for (uint32_t particle = chain.FirstParticle; particle < chain.FirstParticle + chain.ParticleCount; ++particle)
        {
            const Matrix4x4& frame = frames[m_AimingJoint[particle]];
            const uint32_t target = m_TargetJoint[particle];
            m_AnimatedHead[particle] = FramePosition(frame);
            m_AnimatedTail[particle] =
                target == kNoSwingJoint ? frame.TransformPoint(m_TipOffset[particle]) : FramePosition(frames[target]);
            // The pose holds the gravity of the character upright (along PoseDown), turned as the joint turned since
            // the bind. A character that lies down feels the difference.
            const Vector3 uprightGravity = input.PoseDown * input.Gravity.Length();
            const Vector3 heldGravity = FrameDirection(frame, FrameDirection(m_BindInverse[particle], uprightGravity));
            m_PoseGravity[particle] = (input.Gravity - heldGravity) * chain.GravityShare;
        }
    }
    for (size_t index = 0; index < m_Shapes.size(); ++index)
    {
        const BodyShape& shape = m_Shapes[index];
        if (shape.Joint == kNoSwingJoint)
        {
            m_ShapeStart[index] = shape.Start;
            m_ShapeEnd[index] = shape.End;
            m_ShapeNormal[index] = shape.Normal;
            continue;
        }
        const Matrix4x4& frame = frames[shape.Joint];
        m_ShapeStart[index] = frame.TransformPoint(shape.Start);
        m_ShapeEnd[index] = frame.TransformPoint(shape.End);
        m_ShapeNormal[index] = FrameDirection(frame, shape.Normal).NormalizeOr(shape.Normal);
    }
}

void SwingChainSolver::ResetToTargets()
{
    m_Position = m_AnimatedTail;
    m_LastSubstepPosition = m_AnimatedTail;
    m_StepStartPosition = m_AnimatedTail;
    m_AccumulatedSeconds = 0.0f;
    for (ChainState& chain : m_Chains)
    {
        chain.QuietSteps = 0;
        chain.Asleep = false;
    }
}

void SwingChainSolver::MoveWithCharacter(const Matrix4x4& lastCharacterFrame)
{
    for (size_t particle = 0; particle < m_Position.size(); ++particle)
    {
        m_Position[particle] = lastCharacterFrame.TransformPoint(m_Position[particle]);
        m_LastSubstepPosition[particle] = lastCharacterFrame.TransformPoint(m_LastSubstepPosition[particle]);
        m_StepStartPosition[particle] = lastCharacterFrame.TransformPoint(m_StepStartPosition[particle]);
    }
}

bool SwingChainSolver::WakeChains(const Vector3& wind, bool characterMoved)
{
    for (size_t index = 0; index < m_Chains.size(); ++index)
    {
        ChainState& chain = m_Chains[index];
        if (!chain.Asleep)
            continue;
        bool wake = characterMoved || (wind - chain.SleepWind).Length() > m_WakeWind || ShapesMovedAround(index);
        for (uint32_t particle = chain.FirstParticle; particle < chain.FirstParticle + chain.ParticleCount; ++particle)
            wake = wake || (m_AnimatedTail[particle] - m_SleepTail[particle]).Length() > m_RestDistance;
        if (wake)
        {
            chain.Asleep = false;
            chain.QuietSteps = 0;
        }
    }
    // A side link carries motion, so both of its chains wake together.
    for (const SideLinkState& link : m_SideLinks)
    {
        ChainState& first = m_Chains[link.FirstChain];
        ChainState& second = m_Chains[link.SecondChain];
        if (first.Asleep != second.Asleep)
        {
            first.Asleep = false;
            second.Asleep = false;
        }
    }
    return std::any_of(m_Chains.begin(), m_Chains.end(), [](const ChainState& chain) { return !chain.Asleep; });
}

bool SwingChainSolver::ShapesMovedAround(size_t chain) const
{
    // A shape that moves with the animated chain, as on a still character that walks, does not wake it.
    const Vector3 head = m_AnimatedHead[m_Chains[chain].FirstParticle];
    const Vector3* kept = m_SleepShapePoints.data() + chain * m_Shapes.size() * 2;
    for (size_t index = 0; index < m_Shapes.size(); ++index)
    {
        const Vector3 second = m_Shapes[index].Kind == BodyShapeKind::Plane
                                   ? m_ShapeStart[index] + m_ShapeNormal[index] * m_UnitsPerMeter
                                   : m_ShapeEnd[index];
        if ((m_ShapeStart[index] - head - kept[index * 2]).Length() > m_RestDistance ||
            (second - head - kept[index * 2 + 1]).Length() > m_RestDistance)
            return true;
    }
    return false;
}

void SwingChainSolver::KeepShapesAround(size_t chain)
{
    const Vector3 head = m_AnimatedHead[m_Chains[chain].FirstParticle];
    Vector3* kept = m_SleepShapePoints.data() + chain * m_Shapes.size() * 2;
    for (size_t index = 0; index < m_Shapes.size(); ++index)
    {
        const Vector3 second = m_Shapes[index].Kind == BodyShapeKind::Plane
                                   ? m_ShapeStart[index] + m_ShapeNormal[index] * m_UnitsPerMeter
                                   : m_ShapeEnd[index];
        kept[index * 2] = m_ShapeStart[index] - head;
        kept[index * 2 + 1] = second - head;
    }
}

void SwingChainSolver::FixedStep(const Vector3& wind)
{
    for (const ChainState& chain : m_Chains)
    {
        if (chain.Asleep)
            continue;
        std::copy_n(m_Position.begin() + chain.FirstParticle, chain.ParticleCount,
                    m_StepStartPosition.begin() + chain.FirstParticle);
    }
    for (uint32_t substep = 0; substep < kSubsteps; ++substep)
    {
        for (const ChainState& chain : m_Chains)
        {
            if (!chain.Asleep)
                Integrate(chain, wind);
        }
        SolveSideLinks();
        for (const ChainState& chain : m_Chains)
        {
            if (!chain.Asleep)
                SolveChain(chain);
        }
    }
    for (size_t chain = 0; chain < m_Chains.size(); ++chain)
    {
        if (!m_Chains[chain].Asleep)
            CountQuietStep(chain, wind);
    }
}

void SwingChainSolver::Integrate(const ChainState& chain, const Vector3& wind)
{
    const Vector3 windAcceleration = wind * kWindDragPerSecond;
    for (uint32_t particle = chain.FirstParticle; particle < chain.FirstParticle + chain.ParticleCount; ++particle)
    {
        const Vector3 acceleration = (m_AnimatedTail[particle] - m_Position[particle]) * chain.Spring +
                                     m_PoseGravity[particle] + windAcceleration;
        const Vector3 keptMove = (m_Position[particle] - m_LastSubstepPosition[particle]) * chain.SpeedKeptPerSubstep;
        m_LastSubstepPosition[particle] = m_Position[particle];
        m_Position[particle] = m_Position[particle] + keptMove + acceleration * (kSubstepSeconds * kSubstepSeconds);
    }
}

void SwingChainSolver::SolveSideLinks()
{
    for (const SideLinkState& link : m_SideLinks)
    {
        if (link.Stiffness <= 0.0f || m_Chains[link.FirstChain].Asleep)
            continue;
        const Vector3 between = m_Position[link.Second] - m_Position[link.First];
        const float lengthMeters = between.Length();
        if (lengthMeters <= link.LimitMeters)
            continue;
        const Vector3 correction = between * (0.5f * link.Stiffness * (lengthMeters - link.LimitMeters) / lengthMeters);
        m_Position[link.First] = m_Position[link.First] + correction;
        m_Position[link.Second] = m_Position[link.Second] - correction;
    }
}

void SwingChainSolver::SolveChain(const ChainState& chain)
{
    Vector3 head = m_AnimatedHead[chain.FirstParticle];
    for (uint32_t particle = chain.FirstParticle; particle < chain.FirstParticle + chain.ParticleCount; ++particle)
    {
        PushOutOfShapes(particle, chain.Thickness);
        const Vector3 animatedDirection =
            (m_AnimatedTail[particle] - m_AnimatedHead[particle]).NormalizeOr(kDown);
        const Vector3 direction = ClampToCone((m_Position[particle] - head).NormalizeOr(animatedDirection),
                                              animatedDirection, chain.CosineOfLargestSwing);
        m_Position[particle] = head + direction * m_LengthMeters[particle];
        head = m_Position[particle];
    }
}

void SwingChainSolver::FindPushLimits(const ChainState& chain)
{
    // A shape pushes a particle out no farther than its place in the bind pose lies, so a shape that overlaps the
    // bind pose does not move a chain at rest, and a shape that moves past the bind pose pushes the chain.
    for (uint32_t particle = chain.FirstParticle; particle < chain.FirstParticle + chain.ParticleCount; ++particle)
    {
        for (size_t index = 0; index < m_Shapes.size(); ++index)
        {
            const size_t slot = particle * m_Shapes.size() + index;
            m_PushLimit[slot] = m_Shapes[index].Kind == BodyShapeKind::Plane
                                    ? std::min(0.0f, m_BindClearance[slot] - chain.Thickness)
                                    : std::min(m_Shapes[index].RadiusMeters + chain.Thickness, m_BindClearance[slot]);
        }
    }
}

float SwingChainSolver::Clearance(size_t shape, const Vector3& point) const
{
    if (m_Shapes[shape].Kind == BodyShapeKind::Plane)
        return Vector3::Dot(point - m_ShapeStart[shape], m_ShapeNormal[shape]);
    return (point - NearestOnShape(shape, point)).Length();
}

void SwingChainSolver::PushOutOfShapes(uint32_t particle, float thickness)
{
    // The limits come from the bind pose (FindPushLimits).
    Vector3& position = m_Position[particle];
    const float* limits = m_PushLimit.data() + particle * m_Shapes.size();
    for (size_t index = 0; index < m_Shapes.size(); ++index)
    {
        if (m_Shapes[index].Kind == BodyShapeKind::Plane)
        {
            const Vector3 normal = m_ShapeNormal[index];
            const float height = Vector3::Dot(position - m_ShapeStart[index], normal) - thickness;
            if (height < limits[index])
                position = position - normal * (height - limits[index]);
            continue;
        }
        const Vector3 nearest = NearestOnShape(index, position);
        const float radius = limits[index];
        const Vector3 outward = position - nearest;
        if (outward.Length() < radius)
            position = nearest + outward.NormalizeOr(Vector3(0.0f, 1.0f, 0.0f)) * radius;
    }
}

Vector3 SwingChainSolver::NearestOnShape(size_t shape, const Vector3& point) const
{
    if (m_Shapes[shape].Kind == BodyShapeKind::Capsule)
        return Mathematics::ClosestPointOnSegment(point, m_ShapeStart[shape], m_ShapeEnd[shape]);
    return m_ShapeStart[shape];
}

void SwingChainSolver::CountQuietStep(size_t index, const Vector3& wind)
{
    ChainState& chain = m_Chains[index];
    const uint32_t end = chain.FirstParticle + chain.ParticleCount;
    for (uint32_t particle = chain.FirstParticle; particle < end; ++particle)
    {
        if ((m_Position[particle] - m_StepStartPosition[particle]).Length() >= m_RestDistance)
        {
            chain.QuietSteps = 0;
            return;
        }
    }
    if (++chain.QuietSteps < kQuietStepsToSleep)
        return;
    chain.Asleep = true;
    chain.SleepWind = wind;
    KeepShapesAround(index);
    std::copy(m_AnimatedTail.begin() + chain.FirstParticle, m_AnimatedTail.begin() + end,
              m_SleepTail.begin() + chain.FirstParticle);
    std::copy(m_Position.begin() + chain.FirstParticle, m_Position.begin() + end,
              m_StepStartPosition.begin() + chain.FirstParticle);
}

void SwingChainSolver::WriteFrames(float blend, std::span<Matrix4x4> frames) const
{
    for (const ChainState& chain : m_Chains)
    {
        // The drawn state is up to one step old, so the heads can have moved since it. Each drawn link takes the
        // direction of the drawn state, then its own length and cone around the animated direction now.
        Vector3 drawnHead = m_AnimatedHead[chain.FirstParticle];
        Vector3 lastDrawn = drawnHead;
        for (uint32_t particle = chain.FirstParticle; particle < chain.FirstParticle + chain.ParticleCount; ++particle)
        {
            const Vector3 drawn =
                m_StepStartPosition[particle] + (m_Position[particle] - m_StepStartPosition[particle]) * blend;
            const Vector3 animatedHead = m_AnimatedHead[particle];
            const Vector3 animatedDirection = (m_AnimatedTail[particle] - animatedHead).NormalizeOr(kDown);
            const Vector3 drawnDirection = ClampToCone((drawn - lastDrawn).NormalizeOr(animatedDirection),
                                                       animatedDirection, chain.CosineOfLargestSwing);
            Mathematics::Quaternion turn = RotationBetweenDirections(animatedDirection, drawnDirection);
            Vector3 linkDirection = drawnDirection;
            // A weight below 1 draws that share of each joint's turn; the links keep their lengths.
            if (chain.Weight < 1.0f)
            {
                turn = Mathematics::Quaternion::Slerp(Mathematics::Quaternion::Identity(), turn, chain.Weight);
                linkDirection = turn.Rotate(animatedDirection);
            }
            Matrix4x4& frame = frames[m_AimingJoint[particle]];
            frame = Matrix4x4::Translation(drawnHead) * Matrix4x4(glm::mat4_cast(turn.GetGLM())) *
                    Matrix4x4::Translation(Vector3() - animatedHead) * frame;
            drawnHead = drawnHead + linkDirection * m_LengthMeters[particle];
            lastDrawn = drawn;
        }
    }
}

} // namespace Animation
} // namespace GameEngine
