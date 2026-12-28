#pragma once

#include "Components/AssetRef.h"
#include "ECS/ChangeFilter.h"
#include "PavingAsyncBuild.h"
#include "Types/Types.h"

#include <cstddef>
#include <span>
#include <utility>
#include <vector>

namespace GameEngine::ECS { class World; }

namespace GameEngine::SplineRecipes
{

// Tells whether something that GatherPavings reads was written: a spline, or its placement, recipe or strip on any
// entity with a spline, a member or a node of the network, or what the seams read of a material. The ground and the
// pieces have signals of their own (RecipeSignals). Main thread only.
class PavingInputSignals
{
public:
    // True when an input changed since the last call, and on the first call.
    bool Read(ECS::World& world);
    // Follows the seam materials of `pavings`.
    void FollowMaterials(std::span<const PavingCandidate> pavings);

private:
    bool MaterialsChanged() const;

    ECS::ChangeGate m_Gate;
    size_t m_Splines = 0;
    uint64 m_SplineEpoch = 0;
    uint64 m_NetworkDerivations = 0;
    bool m_FirstRead = true;
    // Each material once. A load raises no event of its own, so Read compares what the seams read.
    std::vector<std::pair<Components::MaterialRef, PavingSeamMaterial>> m_Materials;
};

} // namespace GameEngine::SplineRecipes
