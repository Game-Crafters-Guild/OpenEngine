#pragma once

#include "Animation/Swing/SwingSettings.h"

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"

#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine
{
namespace Animation
{

/// Swings the chains of one character. Each joint of a chain aims at one particle; each particle has a spring to
/// its animated place, damping, gravity against the pose and wind, and keeps its length, a cone, its side links and
/// a distance from the body shapes. Particles live in the space of the character.
/// Frames are joint frames in the space of the character. Bind allocates; Reset and Step do not.
class SwingChainSolver
{
public:
    /// The fixed step of the simulation, seconds, and its substeps.
    static constexpr float kStepSeconds = 1.0f / 60.0f;
    static constexpr uint32_t kSubsteps = 4;
    /// The most fixed steps that one call takes: at 15 calls a second and more no time is lost, and a slower call
    /// drops whole steps, so the swing slows down.
    static constexpr uint32_t kMostStepsPerCall = 4;
    /// The fixed steps without motion after which a chain sleeps.
    static constexpr uint32_t kQuietStepsToSleep = 30;

    /// Sizes all state and puts each particle at rest in the pose of bindFrames. Every joint index of chains and
    /// shapes must be in bindFrames. A move of the character longer than resetDistance in one call resets the chains.
    /// Frames and resetDistance are in the units of the space; the settings and shapes in meters, which the solver
    /// turns into units once here and in SetChainSettings.
    void Bind(std::span<const Mathematics::Matrix4x4> bindFrames, std::span<const SwingJointRun> chains,
              std::span<const SwingSideLink> sideLinks, std::span<const BodyShape> shapes, float resetDistance,
              float unitsPerMeter);

    /// Puts each particle at rest in the animated pose of frames.
    void Reset(std::span<const Mathematics::Matrix4x4> frames);

    /// Gives chain `chain` of the bind new settings, and its side links the new side values. The particles keep their
    /// places and speeds, so an edit does not stop the swing. Each value out of its range takes the nearest end; a value
    /// that is not finite takes the default of SwingSettings.
    void SetChainSettings(size_t chain, const SwingSettings& settings);
    /// Gives chain `chain` the particles, speeds and sleep state of chain `fromChain` of `from`, and takes the time
    /// that `from` holds toward its next step. Both binds must be of one character, so a rebind keeps the swing.
    /// Returns false and changes nothing when the chains differ in particle count.
    bool TakeChain(size_t chain, const SwingChainSolver& from, size_t fromChain);

    /// Advances the chains by input.Seconds in fixed steps and writes the swung frames of the chain joints into
    /// frames, which hold the animated frames on entry. No other frame changes. Returns true when a drawn chain
    /// joint can have moved since the last call.
    bool Step(const SwingStepInput& input, std::span<Mathematics::Matrix4x4> frames);

private:
    struct ChainState
    {
        uint32_t FirstParticle = 0;
        uint32_t ParticleCount = 0;
        float Spring = 0.0f;
        float SpeedKeptPerSubstep = 1.0f;
        float CosineOfLargestSwing = -1.0f;
        float GravityShare = 0.0f;
        // Units of the space.
        float Thickness = 0.0f;
        float Weight = 1.0f;
        uint32_t QuietSteps = 0;
        bool Asleep = false;
        Mathematics::Vector3 SleepWind;
    };

    struct SideLinkState
    {
        uint32_t FirstChain = 0;
        uint32_t SecondChain = 0;
        uint32_t First = 0;
        uint32_t Second = 0;
        float RestMeters = 0.0f;
        float LimitMeters = 0.0f;
        float Stiffness = 0.0f;
    };

    // Sets the values of `state` that come from `authored`, each first put in its range.
    void ApplySettings(const SwingSettings& authored, ChainState& state) const;

    void ReadTargets(const SwingStepInput& input, std::span<const Mathematics::Matrix4x4> frames);
    void ResetToTargets();
    void MoveWithCharacter(const Mathematics::Matrix4x4& lastCharacterFrame);
    bool WakeChains(const Mathematics::Vector3& wind, bool characterMoved);
    bool ShapesMovedAround(size_t chain) const;
    void KeepShapesAround(size_t chain);
    void FixedStep(const Mathematics::Vector3& wind);
    void Integrate(const ChainState& chain, const Mathematics::Vector3& wind);
    void SolveSideLinks();
    void SolveChain(const ChainState& chain);
    void FindPushLimits(const ChainState& chain);
    float Clearance(size_t shape, const Mathematics::Vector3& point) const;
    void PushOutOfShapes(uint32_t particle, float thickness);
    Mathematics::Vector3 NearestOnShape(size_t shape, const Mathematics::Vector3& point) const;
    void CountQuietStep(size_t chain, const Mathematics::Vector3& wind);
    void WriteFrames(float blend, std::span<Mathematics::Matrix4x4> frames) const;

    std::vector<ChainState> m_Chains;
    std::vector<SideLinkState> m_SideLinks;
    std::vector<BodyShape> m_Shapes;

    // Per particle: the joint that aims at it, the joint at its animated place (kNoSwingJoint for a tip particle),
    // and the tip offset in the aiming joint's space.
    std::vector<uint32_t> m_AimingJoint;
    std::vector<uint32_t> m_TargetJoint;
    std::vector<Mathematics::Vector3> m_TipOffset;
    std::vector<float> m_LengthMeters;
    std::vector<Mathematics::Matrix4x4> m_BindInverse;

    // Per particle, read from the frames at each call.
    std::vector<Mathematics::Vector3> m_AnimatedHead;
    std::vector<Mathematics::Vector3> m_AnimatedTail;
    std::vector<Mathematics::Vector3> m_PoseGravity;

    // Per particle: the place now, the place one substep before, the place at the start of the last fixed step,
    // and the animated place when its chain fell asleep.
    std::vector<Mathematics::Vector3> m_Position;
    std::vector<Mathematics::Vector3> m_LastSubstepPosition;
    std::vector<Mathematics::Vector3> m_StepStartPosition;
    std::vector<Mathematics::Vector3> m_SleepTail;

    // Per shape, in the space of the character at this call.
    std::vector<Mathematics::Vector3> m_ShapeStart;
    std::vector<Mathematics::Vector3> m_ShapeEnd;
    std::vector<Mathematics::Vector3> m_ShapeNormal;
    // Per chain and shape, when the chain fell asleep: two points of the shape (a plane's point and a point one meter
    // along its normal) relative to the animated head of the chain.
    std::vector<Mathematics::Vector3> m_SleepShapePoints;
    // Per particle and shape, from the bind pose: the distance of the particle from a capsule or sphere, or its
    // height over a plane; and from it and the thickness, the push radius of a capsule or sphere, or the lowest
    // height over a plane.
    std::vector<float> m_BindClearance;
    std::vector<float> m_PushLimit;

    // In the units of the space: the reset move, the move that is at rest and the change of wind that wakes a chain.
    float m_UnitsPerMeter = 1.0f;
    float m_ResetDistance = 0.0f;
    float m_RestDistance = 0.0f;
    float m_WakeWind = 0.0f;
    float m_AccumulatedSeconds = 0.0f;
};

} // namespace Animation
} // namespace GameEngine
