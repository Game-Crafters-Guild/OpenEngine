#include "SplineRecipes/RecipeControllers.h"

#include "Core/CpuProfiler.h"
#include "ECS/World.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Paving/PavingApproachGround.h"
#include "SplineECS/SplineService.h"
#include "SplineRecipes/Paving/SplinePavingController.h"
#include "SplineRecipes/SplineExtrudeController.h"
#include "SplineRecipes/SplineFenceController.h"
#include "SplineRecipes/SplineGroundAuthority.h"
#include "SplineRecipes/SplinePlacementController.h"
#include "SplineRecipes/SplineWall/SplineWallController.h"

#include <utility>

namespace GameEngine::SplineRecipes
{

RecipeControllers::RecipeControllers(Rendering::MeshGPURegistry& meshRegistry)
    : m_MeshRegistry(meshRegistry),
      m_Placement(std::make_unique<SplinePlacementController>(m_PieceModelCache)),
      m_Fence(std::make_unique<SplineFenceController>(m_PieceModelCache)),
      m_Paving(std::make_unique<SplinePavingController>()),
      m_Extrude(std::make_unique<SplineExtrudeController>()),
      m_Wall(std::make_unique<SplineWallController>()),
      m_GroundAuthority(std::make_unique<SplineGroundAuthorityController>()),
      m_ApproachGround(std::make_unique<PavingApproachGround>())
{
}

RecipeControllers::~RecipeControllers() = default;

void RecipeControllers::UpdateGenerators(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                                         Rendering::MeshGPURegistry& meshRegistry, float32 deltaSeconds)
{
    {
        GE_CPU_PROFILE_SCOPE("RecipeControllers.SplinePlacement");
        m_Placement->Update(world, renderServices, meshRegistry, deltaSeconds, m_BuildStates, m_Signals);
    }
    {
        GE_CPU_PROFILE_SCOPE("RecipeControllers.SplineFence");
        m_Fence->Update(world, renderServices, meshRegistry, deltaSeconds, m_BuildStates, m_Signals);
    }
    {
        GE_CPU_PROFILE_SCOPE("RecipeControllers.SplinePaving");
        m_Paving->Update(world, renderServices, meshRegistry, deltaSeconds, m_BuildStates, m_Signals);
    }
    {
        GE_CPU_PROFILE_SCOPE("RecipeControllers.SplineExtrude");
        m_Extrude->Update(world, renderServices, meshRegistry, deltaSeconds, m_BuildStates, m_Signals,
                          m_Paving->Roads());
        m_Paving->SetOfferedStripsReady(m_Extrude->OfferedStripsReady());
    }
    {
        GE_CPU_PROFILE_SCOPE("RecipeControllers.SplineWall");
        m_Wall->Update(world, renderServices, meshRegistry, deltaSeconds, m_BuildStates, m_Signals);
    }
}

void RecipeControllers::Update(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                               RecipeEditJournal* journal, float32 deltaSeconds)
{
    m_BuildStates.BeginUpdate(world);
    if (renderServices != nullptr && renderServices->GetDevice() == nullptr)
    {
        m_BuildStates.FailEveryRecipe(world, kNoRenderDeviceReason);
        // The controllers set each state again when a device is there.
        WakeEveryRecipe();
    }
    else
    {
        Rendering::MeshGPURegistry& meshRegistry =
            renderServices != nullptr ? renderServices->GetMeshGPURegistry() : m_MeshRegistry;
        const bool hasRenderServices = (renderServices != nullptr);
        if (m_ActiveMeshRegistry &&
            (m_ActiveMeshRegistry != &meshRegistry || m_ActiveHasRenderServices != hasRenderServices))
        {
            // Pass renderServices only when it still owns m_ActiveMeshRegistry; otherwise pass nullptr
            // so ReleaseSceneScoped cleans up headless registries without dereferencing a dead GPU owner.
            Engine::Renderer::RenderServices* releaseServices =
                (m_ActiveHasRenderServices && renderServices != nullptr &&
                 &renderServices->GetMeshGPURegistry() == m_ActiveMeshRegistry)
                    ? renderServices
                    : nullptr;
            ReleaseSceneScoped(world, releaseServices);
        }
        const uint64 resetGeneration = world.GetLifecycleResetGeneration();
        if (resetGeneration != m_LastWorldResetGeneration)
        {
            m_LastWorldResetGeneration = resetGeneration;
            m_PieceModelCache.ReleaseHeadlessModels(&meshRegistry);
            m_PieceModelCache.Clear();
        }
        m_ActiveMeshRegistry = &meshRegistry;
        m_ActiveHasRenderServices = hasRenderServices;
        // A column version of one world says nothing about another.
        if (std::exchange(m_LastWorldId, world.GetWorldId()) != world.GetWorldId())
            WakeEveryRecipe();
        m_Signals.BeginUpdate(world, AuditRound());
        UpdateGenerators(world, renderServices, meshRegistry, deltaSeconds);
    }
    {
        GE_CPU_PROFILE_SCOPE("RecipeControllers.SplineGroundAuthority");
        m_GroundAuthority->Update(world, journal);
        m_GroundAuthority->Audit(world, m_Signals);
        m_ApproachGround->Update(world, m_Paving->Approaches(), m_Paving->ApproachesVersion());
    }
    m_Signals.EndUpdate(world);
    // Without the spline service no controller runs, and a recipe waits.
    const bool controllersRan = SplineECS::SplineService::IsInitialized();
    m_BuildStates.EndUpdate(!controllersRan && !m_BuildStates.IsSceneSettled(world));
}

void RecipeControllers::WakeEveryRecipe()
{
    m_Placement->WakeAll();
    m_Fence->WakeAll();
    m_Paving->WakeAll();
    m_Extrude->WakeAll();
    m_Wall->WakeAll();
}

size_t RecipeControllers::AuditRound() const
{
    return m_Placement->RecipeCount() + m_Fence->RecipeCount() + m_Paving->RecipeCount() + m_Extrude->RecipeCount() +
           m_Wall->RecipeCount() + m_GroundAuthority->RecipeCount();
}

void RecipeControllers::ReleaseSceneScoped(ECS::World& world,
                                           Engine::Renderer::RenderServices* renderServices)
{
    Rendering::MeshGPURegistry* meshRegistry = nullptr;
    if (renderServices != nullptr)
        meshRegistry = &renderServices->GetMeshGPURegistry();
    else if (!m_ActiveHasRenderServices)
        meshRegistry = &m_MeshRegistry;

    m_Placement->Shutdown(world);
    m_Fence->Shutdown(world, meshRegistry);
    m_Paving->Shutdown(world, meshRegistry);
    m_Extrude->Shutdown(world, meshRegistry);
    m_Wall->Shutdown(world, meshRegistry);
    m_PieceModelCache.ReleaseHeadlessModels(meshRegistry);
    m_PieceModelCache.Clear();
    m_GroundAuthority->Shutdown();
    m_ApproachGround->Shutdown(world);
    m_Signals.Reset();
    m_ActiveMeshRegistry = nullptr;
    m_ActiveHasRenderServices = false;
}

std::span<const uint32> RecipeControllers::FenceRunSpanCounts(ECS::EntityHandle entity) const
{
    return m_Fence->RunSpanCounts(entity);
}

std::span<const FenceMeshBounds> RecipeControllers::FencePartBounds(ECS::EntityHandle entity) const
{
    return m_Fence->PartBounds(entity);
}

const PavingStatus* RecipeControllers::PavingStatusOf(ECS::EntityHandle entity) const
{
    return m_Paving->StatusOf(entity);
}

void RecipeControllers::PrefillVergeMaterial(const ECS::World& world, ECS::EntityHandle road,
                                             Components::SplineExtrude& recipe) const
{
    m_Paving->PrefillVergeMaterial(world, road, recipe);
}

} // namespace GameEngine::SplineRecipes
