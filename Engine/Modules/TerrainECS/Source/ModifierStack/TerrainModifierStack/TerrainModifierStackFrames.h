#pragma once

#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <memory>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Mathematics
{
struct WorldPosition;
}

namespace GameEngine::TerrainECS
{

class AreaReferenceSurfaceCache;
struct ModifierStack;

/// The gathered modifier stack in the bake frame of each terrain anchor (TerrainBakeFrame); anchor 0 is the gathered
/// stack. Another anchor's stack is a copy with positions, spline copies, routes, area surfaces and boxes made in
/// that frame. Main thread only; a bake job holds the stack it was given.
class TerrainModifierStackFrames
{
public:
    TerrainModifierStackFrames();
    ~TerrainModifierStackFrames();
    TerrainModifierStackFrames(const TerrainModifierStackFrames&) = delete;
    TerrainModifierStackFrames& operator=(const TerrainModifierStackFrames&) = delete;

    /// Sets ResolvedModifier::OwnFrame of each entry of the three lists of `gathered` (world frame, not yet shared):
    /// the entry itself when its exact position's FrameAnchor is 0, else a copy moved into that frame in
    /// gathered.OwnFrameModifiers. Builds the copies' area surfaces on `jobs` (this thread when null).
    void MakeOwnFrames(ModifierStack& gathered, const ECS::World& world, JobSystem::WorkStealingThreadPool* jobs);

    /// Takes the stack of a new gather. `contentStamp` hashes the state of every entry: when it equals the stamp of
    /// the gather before, each anchor keeps its stack; else those stacks are dropped. An anchor's area surfaces stay
    /// while a stack of that anchor was made since the gather before.
    void Reset(const std::shared_ptr<const ModifierStack>& gathered, uint64 contentStamp);

    /// Makes the stack in the frame of `anchor` when it does not exist. Reads the spline and the transform of each
    /// spline-shaped entry's entity in `world`; builds the changed area surfaces on `jobs` (this thread when null).
    void Ensure(const ECS::World& world, const Mathematics::WorldPosition& anchor,
                JobSystem::WorkStealingThreadPool* jobs);

    /// The stack in the frame of `anchor`: the gathered stack for the anchor 0. With no stack for that anchor (a
    /// terrain made after the last modifier update), logs a warning for each call and gives an empty stack.
    const std::shared_ptr<const ModifierStack>& Find(const Mathematics::WorldPosition& anchor) const;

private:
    std::shared_ptr<const ModifierStack> m_Gathered;
    uint64 m_ContentStamp = 0;
    // By the anchor's sectors on X and Z (FrameKey).
    FlatMap<uint64, std::shared_ptr<const ModifierStack>> m_Frames;
    FlatMap<uint64, std::unique_ptr<AreaReferenceSurfaceCache>> m_AreaSurfaces;
    // The surfaces of the own-frame copies whose anchor is not 0.
    std::unique_ptr<AreaReferenceSurfaceCache> m_OwnFrameAreaSurfaces;
};

} // namespace GameEngine::TerrainECS
