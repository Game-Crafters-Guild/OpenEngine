#include "PavingInputSignals.h"

#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Spline/SplinePaving.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "SplineECS/SplineNetwork.h"
#include "SplineECS/SplineService.h"

#include <algorithm>

namespace GameEngine::SplineRecipes
{
namespace
{

// Whether the `ComponentT` of an entity with a spline was written since `gate`.
template <typename ComponentT>
bool WrittenBesideASpline(ECS::World& world, const ECS::ChangeGate& gate)
{
    return world.Query<ECS::Read<Components::SplineComponent>, ECS::Read<ComponentT>>()
        .template ColumnChangedSince<ComponentT>(gate);
}

} // namespace

bool PavingInputSignals::Read(ECS::World& world)
{
    // Sampled before the reads: a write during this update is seen on the next one.
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    const auto* splines = SplineECS::SplineService::TryGet();
    const auto* network = SplineECS::SplineNetwork::TryGet();
    const uint64 splineEpoch = splines ? splines->GetEditEpoch() : 0u;
    const uint64 derivations = network ? network->GetDerivationCount() : 0u;
    // A spline that leaves the world writes no column.
    auto splineQuery = world.Query<ECS::Read<Components::SplineComponent>>();
    const size_t splineCount = splineQuery.Count();
    const bool changed = m_FirstRead || splineCount != m_Splines || splineEpoch != m_SplineEpoch ||
                         derivations != m_NetworkDerivations ||
                         splineQuery.ColumnChangedSince<Components::SplineComponent>(m_Gate) ||
                         WrittenBesideASpline<Components::WorldTransform>(world, m_Gate) ||
                         WrittenBesideASpline<Components::SplinePaving>(world, m_Gate) ||
                         WrittenBesideASpline<Components::SplineExtrude>(world, m_Gate) || MaterialsChanged();
    m_FirstRead = false;
    m_Gate.LastRunVersion = entryVersion;
    m_Splines = splineCount;
    m_SplineEpoch = splineEpoch;
    m_NetworkDerivations = derivations;
    return changed;
}

void PavingInputSignals::FollowMaterials(std::span<const PavingCandidate> pavings)
{
    m_Materials.clear();
    for (const PavingCandidate& paving : pavings)
    {
        const Components::MaterialRef& material = paving.Recipe.Material;
        const bool known = std::any_of(m_Materials.begin(), m_Materials.end(),
                                       [&material](const auto& followed) { return followed.first == material; });
        if (!known)
            m_Materials.emplace_back(material, PavingSeamMaterialOf(material));
    }
}

bool PavingInputSignals::MaterialsChanged() const
{
    return std::any_of(m_Materials.begin(), m_Materials.end(),
                       [](const auto& followed) { return !(PavingSeamMaterialOf(followed.first) == followed.second); });
}

} // namespace GameEngine::SplineRecipes
