#pragma once

#include "ECS/Entity.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <memory>
#include <span>
#include <vector>

namespace JobSystem { class WorkStealingThreadPool; }

namespace GameEngine::ECS { class World; }

namespace GameEngine::TerrainECS
{

class AreaReferenceSurface;
struct ResolvedModifier;

// The reference surfaces of the flattens on closed spline areas, one per area entity, kept across
// gathers and rebuilt only when an area's inputs change: its rim, its footprint, or a road at one of
// its openings.
class AreaReferenceSurfaceCache
{
public:
    AreaReferenceSurfaceCache();
    ~AreaReferenceSurfaceCache();
    AreaReferenceSurfaceCache(const AreaReferenceSurfaceCache&) = delete;
    AreaReferenceSurfaceCache& operator=(const AreaReferenceSurfaceCache&) = delete;

    // Sets AreaSurface of each closed area with no surface whose flatten grades to its rim, after every bound and
    // route exists; its roads are the other entries of `modifiers`. Builds changed surfaces on `jobs` (this thread
    // when null) and drops the surfaces of removed areas.
    void Resolve(const ECS::World& world, std::vector<ResolvedModifier>& modifiers,
                 JobSystem::WorkStealingThreadPool* jobs);

    // Resolve for the own-frame copies of a gather (TerrainModifierStackFrames::MakeOwnFrames): the roads of an area
    // in `copies` are the entries of `applied`, each read in its own frame (ResolvedModifier::OwnFrame).
    void ResolveOwnFrames(const ECS::World& world, std::span<ResolvedModifier> copies,
                          std::span<const ResolvedModifier> applied, JobSystem::WorkStealingThreadPool* jobs);

    // The surfaces built since construction.
    uint32 GetBuildCountForTests() const { return m_BuildCount; }

private:
    // Sets the surfaces of the areas in `areas`; a road in another frame (FrameAnchorX/Z) moves into the area's frame.
    void ResolveAreas(const ECS::World& world, std::span<ResolvedModifier> areas,
                      std::span<const ResolvedModifier* const> roads, JobSystem::WorkStealingThreadPool* jobs);

    FlatMap<ECS::EntityHandle, std::shared_ptr<AreaReferenceSurface>> m_Surfaces;
    uint32 m_BuildCount = 0;
};

} // namespace GameEngine::TerrainECS
