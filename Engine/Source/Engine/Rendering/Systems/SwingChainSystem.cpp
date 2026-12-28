#include "ECSModules/Rendering/Systems/SwingChainSystem.h"
#include "BoneSocketResolutions.h"

#include "Animation/PoseToSkinMatrices.h"
#include "Animation/Swing/SwingChainSolver.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/SwingChain.h"
#include "Components/Animation/SwingShape.h"
#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Engine/Rendering/RenderServices.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include "Mathematics/Matrix3x3.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/WorldPosition.h"

#include <algorithm>
#include <cmath>
#include <glm/glm.hpp>

namespace GameEngine { namespace Engine::Renderer {

using Mathematics::Matrix4x4;
using Mathematics::Vector3;

namespace
{

constexpr float kGravityMetersPerSecondSquared = 9.81f;
// The parent steps from a skeleton holder up to its Animator that the pause looks at.
constexpr uint32 kMostAnimatorSteps = 64;
// A character shorter than this resets its chains at a move of this length.
constexpr float kLeastResetMeters = 0.5f;
// The tip of a last joint that has no length of its own: this far down its own axis, meters.
constexpr float kLeastTipMeters = 1.0e-4f;
const Vector3 kFallbackTip(0.0f, -0.05f, 0.0f);

uint32 WatchedIndexOf(const SkeletonRuntimeState& runtime, uint32 bone)
{
    const auto found = std::lower_bound(runtime.WatchedBones.begin(), runtime.WatchedBones.end(), bone,
                                        [](const WatchedBone& watched, uint32 value) { return watched.Bone < value; });
    if (found == runtime.WatchedBones.end() || found->Bone != bone)
        return Animation::kNoSwingJoint;
    return static_cast<uint32>(found - runtime.WatchedBones.begin());
}

// The settings of the chain's kind, with each override of the component that is 0 or more.
Animation::SwingSettings SettingsOf(const Components::SwingChain& chain)
{
    Animation::SwingSettings settings = Animation::SwingSettingsForKind(chain.Kind);
    if (chain.SwingPeriodSeconds >= 0.0f)
        settings.SwingPeriodSeconds = chain.SwingPeriodSeconds;
    if (chain.SettlingHalfLifeSeconds >= 0.0f)
        settings.SettlingHalfLifeSeconds = chain.SettlingHalfLifeSeconds;
    if (chain.LargestSwingDegrees >= 0.0f)
        settings.LargestSwingDegrees = chain.LargestSwingDegrees;
    if (chain.GravityShare >= 0.0f)
        settings.GravityShare = chain.GravityShare;
    if (chain.ThicknessMillimeters >= 0.0f)
        settings.ThicknessMillimeters = chain.ThicknessMillimeters;
    settings.Weight = chain.Weight;
    return settings;
}

Vector3 PositionOf(const Matrix4x4& frame)
{
    return Vector3(frame[3].x, frame[3].y, frame[3].z);
}

// The tip particle of the last joint in its own space: one more bone length along the bone into the joint.
Vector3 TipOffsetOf(const SkeletonData& skeleton, std::span<const Matrix4x4> restFrames, uint32 lastBone,
                    float unitsPerMeter)
{
    const int32 parent = lastBone < skeleton.Parent.size() ? skeleton.Parent[lastBone] : -1;
    if (parent < 0 || static_cast<uint32>(parent) >= restFrames.size())
        return kFallbackTip * unitsPerMeter;
    const Vector3 joint = PositionOf(restFrames[lastBone]);
    const Vector3 along = joint - PositionOf(restFrames[parent]);
    if (along.Length() < kLeastTipMeters * unitsPerMeter)
        return kFallbackTip * unitsPerMeter;
    const glm::mat4 inverseJoint = glm::inverse(restFrames[lastBone].GetGLM());
    const glm::vec4 tip = inverseJoint * glm::vec4(joint.x + along.x, joint.y + along.y, joint.z + along.z, 1.0f);
    return Vector3(tip.x, tip.y, tip.z);
}

// The direction in mesh space that is down when the model stands as its file places it: the file's -Y, through the
// inverse of the mesh root's basis.
Vector3 PoseDownOf(const SkeletonData& skeleton)
{
    const glm::vec3 down = glm::inverse(glm::mat3(skeleton.MeshRootWorld.GetGLM())) * glm::vec3(0.0f, -1.0f, 0.0f);
    const float length = glm::length(down);
    if (!(length > 0.0f) || !std::isfinite(length))
        return Vector3(0.0f, -1.0f, 0.0f);
    return Vector3(down.x / length, down.y / length, down.z / length);
}

// The units of mesh space in one meter of the model, from the scale of its mesh root. A scale on the entity scales the
// model, so its shapes, thickness and tip grow with it.
float UnitsPerMeterOf(const SkeletonData& skeleton)
{
    const float metersPerUnit = std::cbrt(std::abs(glm::determinant(glm::mat3(skeleton.MeshRootWorld.GetGLM()))));
    if (!(metersPerUnit > 0.0f) || !std::isfinite(metersPerUnit))
        return 1.0f;
    return 1.0f / metersPerUnit;
}

// Sets the values of `shape` that its SwingShape gives; the joint comes from the resolution.
void TakeShapeValues(const Components::SwingShape& component, Animation::BodyShape& shape)
{
    shape.Kind = component.Kind;
    shape.Start = component.Start;
    shape.End = component.End;
    shape.Normal = component.Normal;
    shape.RadiusMeters = component.RadiusMeters;
}

// The height of the character at rest: the extent of its joints along `poseDown`.
float HeightOf(std::span<const Matrix4x4> restFrames, const Vector3& poseDown)
{
    if (restFrames.empty())
        return 0.0f;
    float lowest = Vector3::Dot(PositionOf(restFrames[0]), poseDown);
    float highest = lowest;
    for (const Matrix4x4& frame : restFrames)
    {
        const float depth = Vector3::Dot(PositionOf(frame), poseDown);
        lowest = std::min(lowest, depth);
        highest = std::max(highest, depth);
    }
    return highest - lowest;
}

// The watched index of `bone` or of its nearest ancestor that is a chain joint; kNoSwingJoint when none is.
uint32 ChainJointAtOrAbove(const SkeletonData& skeleton, std::span<const uint32> chainJointOfBone, int32 bone)
{
    while (bone >= 0 && static_cast<uint32>(bone) < chainJointOfBone.size())
    {
        if (chainJointOfBone[bone] != Animation::kNoSwingJoint)
            return chainJointOfBone[bone];
        bone = static_cast<uint32>(bone) < skeleton.Parent.size() ? skeleton.Parent[bone] : -1;
    }
    return Animation::kNoSwingJoint;
}

bool GraphPausedAbove(const ECS::World& world, ECS::EntityHandle entity)
{
    for (uint32 step = 0; step < kMostAnimatorSteps && world.IsValid(entity); ++step)
    {
        if (const auto* animator = world.GetComponent<Components::Animator>(entity))
            return animator->graphPaused;
        const auto* parent = world.GetComponent<Components::Parent>(entity);
        if (!parent)
            return false;
        entity = parent->Entity;
    }
    return false;
}

// A palette row, or a watched joint, that is not a chain joint and follows the chain joint above it.
struct Follower
{
    uint32 Index = 0;
    uint32 ChainJoint = 0;
};

// A chain whose first joint lies below a joint of another chain: its chain joints and that joint.
struct ChildRun
{
    uint32 ParentJoint = 0;
    std::vector<uint32> Joints;
};

// One drawn runtime of a character: its palette rows that the swing changes, as the producer last wrote them.
struct DrawnRuntime
{
    uint32 RuntimeId = 0;
    uint64 RuntimeGeneration = 0;
    // The palette version after the swing's last write: an equal version means no producer wrote since.
    uint64 SwungVersion = 0;
    bool Swung = false;
    std::vector<Matrix4x4> AnimatedRows;
    // A runtime other than the head's: its watched joints at the bind, each one below a chain joint with the watched
    // index of that joint in the head runtime, and its watched frames as a producer last wrote them.
    std::vector<uint32> BoundWatched;
    std::vector<Follower> WatchedBelowChains;
    std::vector<Matrix4x4> AnimatedWatched;
    uint64 SwungWatchedFrame = 0;
    bool WatchedSwung = false;
};

// Records the watched joints of `drawn` that lie below a chain joint, so that a socket on that mesh reads the swing.
void BindOtherWatches(const SkeletonData& skeleton, std::span<const uint32> chainJointOfBone, DrawnRuntime& drawn)
{
    const SkeletonRuntimeState* runtime = SkeletonStore::Instance().GetRuntime(drawn.RuntimeId);
    if (!runtime)
        return;
    for (size_t watched = 0; watched < runtime->WatchedBones.size(); ++watched)
    {
        const uint32 bone = runtime->WatchedBones[watched].Bone;
        drawn.BoundWatched.push_back(bone);
        const uint32 chainJoint = ChainJointAtOrAbove(skeleton, chainJointOfBone, static_cast<int32>(bone));
        if (chainJoint != Animation::kNoSwingJoint)
            drawn.WatchedBelowChains.push_back(Follower{static_cast<uint32>(watched), chainJoint});
    }
    drawn.AnimatedWatched.resize(runtime->WatchedBones.size());
}

// True when the runtime watches exactly the joints `bound`, in that order.
bool WatchesTheBoundJoints(uint32 runtimeId, std::span<const uint32> bound)
{
    const SkeletonRuntimeState* runtime = SkeletonStore::Instance().GetRuntime(runtimeId);
    return runtime && std::equal(runtime->WatchedBones.begin(), runtime->WatchedBones.end(), bound.begin(),
                                 bound.end(), [](const WatchedBone& watched, uint32 bone) { return watched.Bone == bone; });
}

} // namespace

struct SwingChainSystem::Character
{
    uint32 RuntimeId = 0;
    uint64 RuntimeGeneration = 0;
    ECS::EntityHandle Space;
    ECS::EntityHandle Holder;
    // What the bind read: a character whose entries and watched joints are equal keeps its state.
    std::vector<SwingResolution> BoundEntries;
    std::vector<uint32> BoundWatched;
    // Per chain of the solver: its SwingChain entity and the settings that the solver has.
    std::vector<ECS::EntityHandle> RunEntities;
    std::vector<std::vector<uint32>> RunBones;
    // Per shape of the solver: its SwingShape entity and the shape that the solver has.
    std::vector<ECS::EntityHandle> ShapeEntities;
    std::vector<Animation::BodyShape> BoundShapes;
    std::vector<Animation::SwingSettings> RunSettings;
    Animation::SwingChainSolver Solver;
    // Per watched joint, as a producer last wrote it.
    std::vector<Matrix4x4> AnimatedFrames;
    std::vector<Matrix4x4> Frames;
    // Per watched joint: swung * inverse(animated) of a chain joint, the identity for any other joint.
    std::vector<Matrix4x4> Turns;
    std::vector<uint8> IsChainJoint;
    // The chains below a joint of another chain, parents first.
    std::vector<ChildRun> ChildRuns;
    // Per palette row that the swing changes: the row, and the watched index of its chain joint.
    std::vector<Follower> Rows;
    std::vector<Follower> WatchedFollowers;
    std::vector<DrawnRuntime> Runtimes;
    uint64 SwungWatchedFrame = 0;
    bool WatchedSwung = false;
    // The place of the space at the last update; Placed is false before the first.
    Mathematics::WorldPosition LastPosition;
    Mathematics::Matrix3x3 LastBasis;
    bool Placed = false;
    // Inputs of this update, read before the parallel step.
    Matrix4x4 LastCharacterFrame;
    // A move of the character longer than this resets the solver, as the solver's Bind was told.
    float ResetDistance = 0.0f;
    Vector3 Gravity;
    Vector3 PoseDown = Vector3(0.0f, -1.0f, 0.0f);
    float Seconds = 0.0f;
    bool Moved = false;

    void ReadInputs(const ECS::World& world, float32 deltaTime);
    void Step();
    // Takes the animated copies of `old`, a bind of the same runtime, where no producer wrote since its last write.
    void KeepAnimatedCopies(const Character& old);
    void KeepOtherWatchedCopies(const Character& old, DrawnRuntime& drawn);
    // True while the head runtime and every other runtime watch the joints that the bind read.
    bool WatchesAreBound() const;
};

void SwingChainSystem::Character::ReadInputs(const ECS::World& world, float32 deltaTime)
{
    Seconds = GraphPausedAbove(world, Holder) ? 0.0f : deltaTime;
    LastCharacterFrame = Matrix4x4::Identity();
    Gravity = PoseDown * kGravityMetersPerSecondSquared;
    const auto* worldTransform = world.GetComponent<Components::WorldTransform>(Space);
    if (!worldTransform)
        return;
    // In the units of the space: a model in centimeters falls 981 of them a second squared.
    const glm::vec3 down =
        glm::inverse(worldTransform->Basis.GetGLM()) * glm::vec3(0.0f, -kGravityMetersPerSecondSquared, 0.0f);
    if (std::isfinite(down.x) && std::isfinite(down.y) && std::isfinite(down.z))
        Gravity = Vector3(down.x, down.y, down.z);
    // An unmoved space gives the identity exactly, so a still character can sleep.
    const bool moved = Placed && !(worldTransform->Position == LastPosition &&
                                   worldTransform->Basis.GetGLM() == LastBasis.GetGLM());
    if (moved)
    {
        const Matrix4x4 now = Matrix4x4::FromBasis(worldTransform->Basis, Vector3(0.0f, 0.0f, 0.0f));
        const Matrix4x4 last = Matrix4x4::FromBasis(LastBasis, LastPosition - worldTransform->Position);
        LastCharacterFrame = Matrix4x4(glm::inverse(now.GetGLM()) * last.GetGLM());
    }
    LastPosition = worldTransform->Position;
    LastBasis = worldTransform->Basis;
    Placed = true;
}

void SwingChainSystem::Character::Step()
{
    Moved = false;
    auto& store = SkeletonStore::Instance();
    SkeletonRuntimeState* runtime = store.GetRuntime(RuntimeId);
    if (!runtime || store.GetRuntimeGeneration(RuntimeId) != RuntimeGeneration ||
        runtime->WatchedBoneInMesh.size() != AnimatedFrames.size())
        return;

    // A producer that wrote since the swing's last write left a version that is not the swing's own: its pose is the
    // new target. Otherwise the target stays the pose that a producer wrote last.
    bool producerWrote = false;
    if (!WatchedSwung || runtime->WatchedFrame != SwungWatchedFrame)
    {
        std::copy(runtime->WatchedBoneInMesh.begin(), runtime->WatchedBoneInMesh.end(), AnimatedFrames.begin());
        producerWrote = true;
    }
    for (DrawnRuntime& drawn : Runtimes)
    {
        const SkeletonRuntimeState* drawnRuntime = store.GetRuntime(drawn.RuntimeId);
        if (!drawnRuntime || store.GetRuntimeGeneration(drawn.RuntimeId) != drawn.RuntimeGeneration ||
            (drawn.Swung && drawnRuntime->CompactSkinMatrices.GetVersion() == drawn.SwungVersion))
            continue;
        const SkinPalette& palette = drawnRuntime->CompactSkinMatrices;
        for (size_t entry = 0; entry < Rows.size(); ++entry)
        {
            const size_t offset = static_cast<size_t>(Rows[entry].Index) * 16u;
            if (offset + 16u <= palette.size())
                drawn.AnimatedRows[entry] = Matrix4x4::FromColumnMajor(&palette[offset]);
        }
        producerWrote = true;
    }
    for (size_t index = 1; index < Runtimes.size(); ++index)
    {
        DrawnRuntime& drawn = Runtimes[index];
        const SkeletonRuntimeState* drawnRuntime = store.GetRuntime(drawn.RuntimeId);
        if (drawn.WatchedBelowChains.empty() || !drawnRuntime ||
            store.GetRuntimeGeneration(drawn.RuntimeId) != drawn.RuntimeGeneration ||
            drawnRuntime->WatchedBoneInMesh.size() != drawn.AnimatedWatched.size() ||
            (drawn.WatchedSwung && drawnRuntime->WatchedFrame == drawn.SwungWatchedFrame))
            continue;
        std::copy(drawnRuntime->WatchedBoneInMesh.begin(), drawnRuntime->WatchedBoneInMesh.end(),
                  drawn.AnimatedWatched.begin());
        producerWrote = true;
    }

    std::copy(AnimatedFrames.begin(), AnimatedFrames.end(), Frames.begin());
    // A teleport resets every chain to its animated pose, so no chain keeps the last turn of the joint above it.
    if (PositionOf(LastCharacterFrame).Length() > ResetDistance)
        std::fill(Turns.begin(), Turns.end(), Matrix4x4::Identity());
    // A chain below a joint of another chain swings where that joint was drawn in the last update.
    for (const ChildRun& child : ChildRuns)
        for (uint32 joint : child.Joints)
            Frames[joint] = Turns[child.ParentJoint] * AnimatedFrames[joint];
    Animation::SwingStepInput input;
    input.LastCharacterFrame = LastCharacterFrame;
    input.Gravity = Gravity;
    input.PoseDown = PoseDown;
    input.Seconds = Seconds;
    Moved = Solver.Step(input, Frames);
    // With no step that moved and no new pose, the palettes and the watched frames still hold the last write.
    if (!Moved && !producerWrote)
        return;

    // Parents first: the chain takes the change of that joint's turn since the last update, so its first joint is
    // on the joint as drawn now. Turns still hold the last update.
    for (const ChildRun& child : ChildRuns)
    {
        const glm::mat4 turnNow =
            Frames[child.ParentJoint].GetGLM() * glm::inverse(AnimatedFrames[child.ParentJoint].GetGLM());
        const Matrix4x4 change(turnNow * glm::inverse(Turns[child.ParentJoint].GetGLM()));
        for (uint32 joint : child.Joints)
            Frames[joint] = change * Frames[joint];
    }
    for (size_t watched = 0; watched < Frames.size(); ++watched)
    {
        if (IsChainJoint[watched])
            Turns[watched] = Matrix4x4(Frames[watched].GetGLM() * glm::inverse(AnimatedFrames[watched].GetGLM()));
    }
    for (const Follower& follower : WatchedFollowers)
        Frames[follower.Index] = Turns[follower.ChainJoint] * AnimatedFrames[follower.Index];
    std::copy(Frames.begin(), Frames.end(), runtime->WatchedBoneInMesh.begin());
    ++runtime->WatchedFrame;
    SwungWatchedFrame = runtime->WatchedFrame;
    WatchedSwung = true;
    for (size_t index = 1; index < Runtimes.size(); ++index)
    {
        DrawnRuntime& drawn = Runtimes[index];
        SkeletonRuntimeState* drawnRuntime = store.GetRuntime(drawn.RuntimeId);
        if (drawn.WatchedBelowChains.empty() || !drawnRuntime ||
            store.GetRuntimeGeneration(drawn.RuntimeId) != drawn.RuntimeGeneration ||
            drawnRuntime->WatchedBoneInMesh.size() != drawn.AnimatedWatched.size())
            continue;
        for (const Follower& follower : drawn.WatchedBelowChains)
            drawnRuntime->WatchedBoneInMesh[follower.Index] =
                Turns[follower.ChainJoint] * drawn.AnimatedWatched[follower.Index];
        ++drawnRuntime->WatchedFrame;
        drawn.SwungWatchedFrame = drawnRuntime->WatchedFrame;
        drawn.WatchedSwung = true;
    }

    for (DrawnRuntime& drawn : Runtimes)
    {
        if (store.GetRuntimeGeneration(drawn.RuntimeId) != drawn.RuntimeGeneration)
            continue;
        std::vector<float>* rows = store.WriteRuntimePalette(drawn.RuntimeId);
        if (!rows)
            continue;
        for (size_t entry = 0; entry < Rows.size(); ++entry)
        {
            const size_t offset = static_cast<size_t>(Rows[entry].Index) * 16u;
            if (offset + 16u > rows->size())
                continue;
            const Matrix4x4 swung = Turns[Rows[entry].ChainJoint] * drawn.AnimatedRows[entry];
            std::copy_n(swung.Data(), 16u, rows->data() + offset);
        }
        drawn.SwungVersion = store.GetRuntime(drawn.RuntimeId)->CompactSkinMatrices.GetVersion();
        drawn.Swung = true;
    }
}

void SwingChainSystem::Character::KeepAnimatedCopies(const Character& old)
{
    auto& store = SkeletonStore::Instance();
    const SkeletonRuntimeState* runtime = store.GetRuntime(RuntimeId);
    // The resolve pass keeps the swing's last frames for the joints that a new watch list keeps, and sets WatchedFrame
    // to 0 when the list gains a joint. No producer wrote since when WatchedFrame is the swing's own or still 0: each
    // joint of both lists takes its animated copy.
    if (runtime && old.WatchedSwung && (runtime->WatchedFrame == old.SwungWatchedFrame || runtime->WatchedFrame == 0))
    {
        for (size_t watched = 0; watched < BoundWatched.size(); ++watched)
        {
            const auto oldWatched = std::find(old.BoundWatched.begin(), old.BoundWatched.end(), BoundWatched[watched]);
            if (oldWatched == old.BoundWatched.end())
                continue;
            const size_t oldIndex = static_cast<size_t>(oldWatched - old.BoundWatched.begin());
            AnimatedFrames[watched] = old.AnimatedFrames[oldIndex];
            // A chain below another chain keeps the place where the parent joint was drawn last.
            Turns[watched] = old.Turns[oldIndex];
        }
        SwungWatchedFrame = runtime->WatchedFrame;
        WatchedSwung = true;
    }
    for (DrawnRuntime& drawn : Runtimes)
    {
        const auto oldDrawn = std::find_if(old.Runtimes.begin(), old.Runtimes.end(), [&](const DrawnRuntime& candidate) {
            return candidate.RuntimeId == drawn.RuntimeId && candidate.RuntimeGeneration == drawn.RuntimeGeneration;
        });
        const SkeletonRuntimeState* drawnRuntime = store.GetRuntime(drawn.RuntimeId);
        if (oldDrawn == old.Runtimes.end() || !oldDrawn->Swung || !drawnRuntime ||
            drawnRuntime->CompactSkinMatrices.GetVersion() != oldDrawn->SwungVersion)
            continue;
        // A row that the old bind swung takes its kept animated row; any other row in the palette is the producer's.
        const SkinPalette& palette = drawnRuntime->CompactSkinMatrices;
        for (size_t entry = 0; entry < Rows.size(); ++entry)
        {
            const auto oldRow = std::find_if(old.Rows.begin(), old.Rows.end(),
                                             [&](const Follower& row) { return row.Index == Rows[entry].Index; });
            const size_t offset = static_cast<size_t>(Rows[entry].Index) * 16u;
            if (oldRow != old.Rows.end())
                drawn.AnimatedRows[entry] = oldDrawn->AnimatedRows[oldRow - old.Rows.begin()];
            else if (offset + 16u <= palette.size())
                drawn.AnimatedRows[entry] = Matrix4x4::FromColumnMajor(&palette[offset]);
        }
        drawn.SwungVersion = oldDrawn->SwungVersion;
        drawn.Swung = true;
    }
    for (size_t index = 1; index < Runtimes.size(); ++index)
        KeepOtherWatchedCopies(old, Runtimes[index]);
}

// As for the head runtime: where no producer wrote `drawn` since the old bind swung its watched frames, each joint of
// both watch lists takes its animated copy, and a new joint takes the frame that the runtime holds.
void SwingChainSystem::Character::KeepOtherWatchedCopies(const Character& old, DrawnRuntime& drawn)
{
    const SkeletonRuntimeState* runtime = SkeletonStore::Instance().GetRuntime(drawn.RuntimeId);
    const auto oldDrawn = std::find_if(old.Runtimes.begin() + 1, old.Runtimes.end(), [&](const DrawnRuntime& candidate) {
        return candidate.RuntimeId == drawn.RuntimeId && candidate.RuntimeGeneration == drawn.RuntimeGeneration;
    });
    if (oldDrawn == old.Runtimes.end() || !oldDrawn->WatchedSwung || !runtime ||
        runtime->WatchedBoneInMesh.size() != drawn.AnimatedWatched.size() ||
        (runtime->WatchedFrame != oldDrawn->SwungWatchedFrame && runtime->WatchedFrame != 0))
        return;
    std::copy(runtime->WatchedBoneInMesh.begin(), runtime->WatchedBoneInMesh.end(), drawn.AnimatedWatched.begin());
    for (size_t watched = 0; watched < drawn.BoundWatched.size(); ++watched)
    {
        const auto oldWatched =
            std::find(oldDrawn->BoundWatched.begin(), oldDrawn->BoundWatched.end(), drawn.BoundWatched[watched]);
        if (oldWatched != oldDrawn->BoundWatched.end())
            drawn.AnimatedWatched[watched] =
                oldDrawn->AnimatedWatched[static_cast<size_t>(oldWatched - oldDrawn->BoundWatched.begin())];
    }
    drawn.SwungWatchedFrame = runtime->WatchedFrame;
    drawn.WatchedSwung = true;
}

SwingChainSystem::SwingChainSystem(std::shared_ptr<const BoneSocketResolutions> resolutions,
                                   RenderServices* renderServices)
    : m_Resolutions(std::move(resolutions))
    , m_RenderServices(renderServices)
{
}

SwingChainSystem::~SwingChainSystem() = default;

void SwingChainSystem::Bind(ECS::World& world)
{
    std::vector<std::unique_ptr<Character>> previous = std::move(m_Characters);
    m_Characters.clear();
    m_BoundVersion = m_Resolutions->SwingVersion;
    m_Bound = true;
    auto& store = SkeletonStore::Instance();
    const std::vector<SwingResolution>& chains = m_Resolutions->Chains;
    std::vector<Animation::SwingJointRun> runs;
    std::vector<ECS::EntityHandle> runEntities;
    std::vector<std::vector<uint32>> runBones;
    std::vector<ECS::EntityHandle> shapeEntities;
    std::vector<Animation::SwingSideLink> sideLinks;
    std::vector<Animation::BodyShape> shapes;
    std::vector<SwingResolution> entries;
    std::vector<uint32> watchedBones;
    std::vector<uint32> runSideGroup;
    std::vector<uint32> bones;
    std::vector<uint32> allBones;
    std::vector<uint32> chainJointOfBone;
    std::vector<Matrix4x4> restFrames;
    std::vector<Matrix4x4> bindFrames;
    std::vector<float> restWorld;
    Animation::PoseSampleWorkspace workspace;

    // Bound chains come first and one character's chains are one contiguous run of entries.
    size_t first = 0;
    while (first < chains.size() && chains[first].State == Components::SwingBindState::Bound)
    {
        size_t end = first + 1;
        while (end < chains.size() && chains[end].State == Components::SwingBindState::Bound &&
               chains[end].RuntimeId == chains[first].RuntimeId &&
               chains[end].RuntimeGeneration == chains[first].RuntimeGeneration)
            ++end;
        const SwingResolution& head = chains[first];
        const size_t groupFirst = first;
        first = end;

        const SkeletonRuntimeState* runtime = store.GetRuntime(head.RuntimeId);
        const SkeletonData* skeleton = store.Get(head.SkeletonId);
        if (!runtime || !skeleton || runtime->WatchedSkeletonId != head.SkeletonId ||
            runtime->WatchedBoneInMesh.size() != runtime->WatchedBones.size())
            continue;

        entries.assign(chains.begin() + static_cast<std::ptrdiff_t>(groupFirst),
                       chains.begin() + static_cast<std::ptrdiff_t>(end));
        for (const SwingResolution& shape : m_Resolutions->Shapes)
            if (shape.State == Components::SwingBindState::Bound && shape.RuntimeId == head.RuntimeId &&
                shape.RuntimeGeneration == head.RuntimeGeneration)
                entries.push_back(shape);
        watchedBones.clear();
        for (const WatchedBone& watched : runtime->WatchedBones)
            watchedBones.push_back(watched.Bone);
        const auto old = std::find_if(previous.begin(), previous.end(), [&](const std::unique_ptr<Character>& candidate) {
            return candidate && candidate->RuntimeId == head.RuntimeId &&
                   candidate->RuntimeGeneration == head.RuntimeGeneration;
        });
        if (old != previous.end() && (*old)->BoundEntries == entries && (*old)->WatchesAreBound())
        {
            m_Characters.push_back(std::move(*old));
            continue;
        }

        allBones.resize(skeleton->BoneCount);
        for (uint32 bone = 0; bone < skeleton->BoneCount; ++bone)
            allBones[bone] = bone;
        Animation::RestFramesOf(*skeleton, allBones, workspace, restWorld, restFrames);
        const float unitsPerMeter = UnitsPerMeterOf(*skeleton);

        runs.clear();
        runEntities.clear();
        runBones.clear();
        sideLinks.clear();
        runSideGroup.clear();
        chainJointOfBone.assign(skeleton->BoneCount, Animation::kNoSwingJoint);
        for (size_t entry = groupFirst; entry < end; ++entry)
        {
            const SwingResolution& resolution = chains[entry];
            const auto* component = world.GetComponent<Components::SwingChain>(resolution.Entity);
            if (!component || component->Weight <= 0.0f)
                continue;
            // The run from the last joint up to the first, then turned to run from the first.
            bones.clear();
            for (int32 bone = static_cast<int32>(resolution.LastBone);
                 bone >= 0 && static_cast<uint32>(bone) < skeleton->BoneCount; bone = skeleton->Parent[bone])
            {
                bones.push_back(static_cast<uint32>(bone));
                if (static_cast<uint32>(bone) == resolution.FirstBone)
                    break;
            }
            if (bones.empty() || bones.back() != resolution.FirstBone)
                continue;
            std::reverse(bones.begin(), bones.end());
            Animation::SwingJointRun run;
            for (uint32 bone : bones)
                run.Joints.push_back(WatchedIndexOf(*runtime, bone));
            if (std::find(run.Joints.begin(), run.Joints.end(), Animation::kNoSwingJoint) != run.Joints.end())
                continue;
            run.TipOffset = TipOffsetOf(*skeleton, restFrames, bones.back(), unitsPerMeter);
            run.Settings = SettingsOf(*component);
            for (size_t joint = 0; joint < bones.size(); ++joint)
                chainJointOfBone[bones[joint]] = run.Joints[joint];
            // Chains of one side group are next to each other by position: each links to the next one.
            if (resolution.SideGroup != 0 && !runSideGroup.empty() && runSideGroup.back() == resolution.SideGroup)
                sideLinks.push_back(Animation::SwingSideLink{static_cast<uint32>(runs.size() - 1),
                                                             static_cast<uint32>(runs.size())});
            runSideGroup.push_back(resolution.SideGroup);
            runEntities.push_back(resolution.Entity);
            runBones.push_back(bones);
            runs.push_back(std::move(run));
        }
        if (runs.empty())
            continue;

        shapes.clear();
        shapeEntities.clear();
        for (const SwingResolution& resolution : m_Resolutions->Shapes)
        {
            if (resolution.State != Components::SwingBindState::Bound || resolution.RuntimeId != head.RuntimeId ||
                resolution.RuntimeGeneration != head.RuntimeGeneration)
                continue;
            const auto* component = world.GetComponent<Components::SwingShape>(resolution.Entity);
            if (!component)
                continue;
            Animation::BodyShape shape;
            shape.Kind = component->Kind;
            shape.Joint = resolution.FirstBone == SwingResolution::kNoSwingBone
                              ? Animation::kNoSwingJoint
                              : WatchedIndexOf(*runtime, resolution.FirstBone);
            if (resolution.FirstBone != SwingResolution::kNoSwingBone && shape.Joint == Animation::kNoSwingJoint)
                continue;
            TakeShapeValues(*component, shape);
            shapes.push_back(shape);
            shapeEntities.push_back(resolution.Entity);
        }

        auto character = std::make_unique<Character>();
        character->RuntimeId = head.RuntimeId;
        character->RuntimeGeneration = head.RuntimeGeneration;
        character->Space = head.Skinned;
        character->Holder = head.Holder;
        character->PoseDown = PoseDownOf(*skeleton);
        character->BoundEntries = entries;
        character->BoundWatched = watchedBones;
        character->RunEntities = runEntities;
        character->RunBones = runBones;
        character->ShapeEntities = shapeEntities;
        character->BoundShapes = shapes;
        for (const Animation::SwingJointRun& run : runs)
            character->RunSettings.push_back(run.Settings);
        const size_t watchedCount = watchedBones.size();
        character->AnimatedFrames = runtime->WatchedBoneInMesh;
        character->Frames.resize(watchedCount);
        character->Turns.assign(watchedCount, Matrix4x4::Identity());
        character->IsChainJoint.assign(watchedCount, 0);
        for (const Animation::SwingJointRun& run : runs)
            for (uint32 joint : run.Joints)
                character->IsChainJoint[joint] = 1;
        // A run below a joint of another run has more chain joints above its first joint than that run has.
        std::vector<std::pair<uint32, size_t>> runsBelow;
        for (size_t run = 0; run < runs.size(); ++run)
        {
            const int32 parent = skeleton->Parent[runBones[run].front()];
            uint32 jointsAbove = 0;
            for (int32 bone = parent; bone >= 0 && static_cast<uint32>(bone) < skeleton->BoneCount;
                 bone = skeleton->Parent[bone])
                jointsAbove += chainJointOfBone[bone] != Animation::kNoSwingJoint ? 1u : 0u;
            if (jointsAbove > 0)
                runsBelow.emplace_back(jointsAbove, run);
        }
        std::sort(runsBelow.begin(), runsBelow.end());
        for (const auto& [jointsAbove, run] : runsBelow)
            character->ChildRuns.push_back(ChildRun{
                ChainJointAtOrAbove(*skeleton, chainJointOfBone, skeleton->Parent[runBones[run].front()]),
                runs[run].Joints});
        for (uint32 watched = 0; watched < watchedCount; ++watched)
        {
            if (character->IsChainJoint[watched])
                continue;
            const uint32 bone = watchedBones[watched];
            const int32 parent = bone < skeleton->Parent.size() ? skeleton->Parent[bone] : -1;
            const uint32 chainJoint = ChainJointAtOrAbove(*skeleton, chainJointOfBone, parent);
            if (chainJoint != Animation::kNoSwingJoint)
                character->WatchedFollowers.push_back(Follower{watched, chainJoint});
        }
        const uint32 rowCount = (skeleton->SkinJointCount > 0 && skeleton->JointNodes.size() == skeleton->SkinJointCount)
                                    ? skeleton->SkinJointCount
                                    : skeleton->BoneCount;
        for (uint32 row = 0; row < rowCount; ++row)
        {
            const uint32 node = row < skeleton->JointNodes.size() ? skeleton->JointNodes[row] : row;
            const uint32 chainJoint = ChainJointAtOrAbove(*skeleton, chainJointOfBone, static_cast<int32>(node));
            if (chainJoint != Animation::kNoSwingJoint)
                character->Rows.push_back(Follower{row, chainJoint});
        }
        // The runtime of the resolution, then every other runtime of the same skeleton under the character.
        character->Runtimes.push_back(DrawnRuntime{head.RuntimeId, head.RuntimeGeneration});
        for (const SwingOtherRuntime& other : head.OtherRuntimes)
            character->Runtimes.push_back(DrawnRuntime{other.RuntimeId, other.RuntimeGeneration});
        for (DrawnRuntime& drawn : character->Runtimes)
            drawn.AnimatedRows.resize(character->Rows.size());
        for (size_t index = 1; index < character->Runtimes.size(); ++index)
            BindOtherWatches(*skeleton, chainJointOfBone, character->Runtimes[index]);
        if (old != previous.end())
            character->KeepAnimatedCopies(**old);
        // The bind pose holds the gravity of the character upright; the chains then start from the animated pose.
        Animation::BindFramesOf(*skeleton, watchedBones, workspace, restWorld, bindFrames);
        const float resetDistance =
            std::max(HeightOf(restFrames, character->PoseDown), kLeastResetMeters * unitsPerMeter);
        character->ResetDistance = resetDistance;
        character->Solver.Bind(bindFrames, runs, sideLinks, shapes, resetDistance, unitsPerMeter);
        character->Solver.Reset(character->AnimatedFrames);
        // A chain on the same joints as one of the last bind keeps its swing.
        if (old != previous.end())
            for (size_t run = 0; run < runBones.size(); ++run)
            {
                const auto& oldBones = (*old)->RunBones;
                const auto same = std::find(oldBones.begin(), oldBones.end(), runBones[run]);
                if (same != oldBones.end())
                    character->Solver.TakeChain(run, (*old)->Solver, static_cast<size_t>(same - oldBones.begin()));
            }
        m_Characters.push_back(std::move(character));
    }
}

bool SwingChainSystem::Character::WatchesAreBound() const
{
    if (!WatchesTheBoundJoints(RuntimeId, BoundWatched))
        return false;
    for (size_t index = 1; index < Runtimes.size(); ++index)
        if (!WatchesTheBoundJoints(Runtimes[index].RuntimeId, Runtimes[index].BoundWatched))
            return false;
    return true;
}

bool SwingChainSystem::WatchesChanged() const
{
    return std::any_of(m_Characters.begin(), m_Characters.end(),
                       [](const std::unique_ptr<Character>& character) { return !character->WatchesAreBound(); });
}

void SwingChainSystem::ApplyChainEdits(const ECS::World& world)
{
    for (const std::unique_ptr<Character>& character : m_Characters)
    {
        bool weightChanged = false;
        for (size_t run = 0; run < character->RunEntities.size() && !weightChanged; ++run)
        {
            const auto* component = world.GetComponent<Components::SwingChain>(character->RunEntities[run]);
            if (!component || component->Weight <= 0.0f)
            {
                weightChanged = true;
                continue;
            }
            const Animation::SwingSettings settings = SettingsOf(*component);
            if (settings == character->RunSettings[run])
                continue;
            character->RunSettings[run] = settings;
            character->Solver.SetChainSettings(run, settings);
        }
        if (weightChanged)
        {
            // An empty entry list does not match the next bind, so the next bind builds this character again.
            character->BoundEntries.clear();
            m_Bound = false;
        }
    }
    // A bound chain that swings in no character has a weight of 0, or had one at the last bind.
    for (const SwingResolution& chain : m_Resolutions->Chains)
    {
        if (chain.State != Components::SwingBindState::Bound)
            break;
        const auto* component = world.GetComponent<Components::SwingChain>(chain.Entity);
        if (!component || component->Weight <= 0.0f)
            continue;
        const bool swings = std::any_of(m_Characters.begin(), m_Characters.end(), [&](const auto& character) {
            return std::find(character->RunEntities.begin(), character->RunEntities.end(), chain.Entity) !=
                   character->RunEntities.end();
        });
        if (swings)
            continue;
        m_Bound = false;
        for (const std::unique_ptr<Character>& character : m_Characters)
            if (character->RuntimeId == chain.RuntimeId && character->RuntimeGeneration == chain.RuntimeGeneration)
                character->BoundEntries.clear();
    }
}

void SwingChainSystem::ApplyShapeEdits(const ECS::World& world)
{
    for (const std::unique_ptr<Character>& character : m_Characters)
    {
        for (size_t index = 0; index < character->ShapeEntities.size(); ++index)
        {
            const auto* component = world.GetComponent<Components::SwingShape>(character->ShapeEntities[index]);
            if (!component)
                continue;
            Animation::BodyShape edited = character->BoundShapes[index];
            TakeShapeValues(*component, edited);
            const Animation::BodyShape& bound = character->BoundShapes[index];
            if (edited.Kind == bound.Kind && Mathematics::SameVector(edited.Start, bound.Start) &&
                Mathematics::SameVector(edited.End, bound.End) && Mathematics::SameVector(edited.Normal, bound.Normal) &&
                edited.RadiusMeters == bound.RadiusMeters)
                continue;
            // The next bind builds this character again and keeps the particles of its chains.
            character->BoundEntries.clear();
            m_Bound = false;
            break;
        }
    }
}

void SwingChainSystem::Update(ECS::World& world, float32 deltaTime)
{
    m_AwakeCharacters = 0;
    if (m_Resolutions->Chains.empty() && m_Characters.empty())
        return;
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    const bool chainsEdited =
        world.Query<ECS::Read<Components::SwingChain>>().ColumnChangedSince<Components::SwingChain>(m_ChainGate);
    m_ChainGate.LastRunVersion = entryVersion;
    if (chainsEdited && m_Bound)
        ApplyChainEdits(world);
    const bool shapesEdited =
        world.Query<ECS::Read<Components::SwingShape>>().ColumnChangedSince<Components::SwingShape>(m_ShapeGate);
    m_ShapeGate.LastRunVersion = entryVersion;
    if (shapesEdited && m_Bound)
        ApplyShapeEdits(world);
    if (!m_Bound || m_BoundVersion != m_Resolutions->SwingVersion || WatchesChanged())
        Bind(world);
    for (const std::unique_ptr<Character>& character : m_Characters)
        character->ReadInputs(world, deltaTime);
    JobSystem::ParallelFor(world.GetJobSystem(), m_Characters.size(),
                           [this](size_t index) { m_Characters[index]->Step(); });
    // The characters' order, not the workers', gives the count and the signal.
    for (const std::unique_ptr<Character>& character : m_Characters)
        m_AwakeCharacters += character->Moved ? 1u : 0u;
    if (m_AwakeCharacters > 0 && m_RenderServices)
        m_RenderServices->NotifySkinPaletteContentChanged(world.GetWorldId());
}

} } // namespace GameEngine::Engine::Renderer
