#include "Engine/Rendering/FarRepresentation/FarPlacementSystem.h"

#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "Engine/Rendering/FarRepresentation/FarFormRenderFeature.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"
#include "Engine/Rendering/RenderServices.h"
#include "FarDrawGroups.h"
#include "PackagedFarForms.h"

namespace GameEngine::Engine::Renderer
{

FarPlacementSystem::FarPlacementSystem(RenderServices* renderServices)
    : m_RenderServices(renderServices),
      m_ServicesAlive(renderServices != nullptr ? renderServices->LifetimeToken() : std::weak_ptr<std::atomic<bool>>{})
{
}

FarPlacementSystem::~FarPlacementSystem()
{
    ReleaseState();
}

void FarPlacementSystem::ReleaseState()
{
    if (m_World != nullptr && m_RenderServices != nullptr && RenderServices::IsAlive(m_ServicesAlive))
        if (FarFormRenderFeature* farForms = m_RenderServices->GetFeature<FarFormRenderFeature>())
            farForms->ForgetWorld(m_WorldId);
    if (m_Groups)
        m_Groups->Clear();
    m_NamedVersion = 0;
    if (m_World == nullptr || !ECS::World::FindLiveEntityHandleEpoch(m_WorldId).has_value())
        return;
    const FarPlacementResultsState* state = m_World->GetSingleton<FarPlacementResultsState>();
    if (state != nullptr && state->Results == m_Results.get())
        m_World->SetSingleton(FarPlacementResultsState{});
    const InstanceRowOverridesState* overrides = m_World->GetSingleton<InstanceRowOverridesState>();
    if (overrides != nullptr && m_Groups && overrides->Overrides == &m_Groups->Overrides())
        m_World->SetSingleton(InstanceRowOverridesState{});
}

void FarPlacementSystem::Update(ECS::World& world, float32)
{
    // Render services without a device are not initialized: a frame runs no render-services work over them.
    if (m_RenderServices == nullptr || m_RenderServices->GetDevice() == nullptr)
        return;
    if (!m_Results)
    {
        AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
        if (assets == nullptr)
            return;
        m_Results = std::make_unique<FarPlacementResults>(m_RenderServices->GetMeshGPURegistry(), *assets);
        if (assets->HasJobSystem())
        {
            m_FarFormAssets = assets;
            m_Packaged = std::make_unique<PackagedFarForms>(assets->GetAssetRoot(), assets->GetRegistry(),
                                                            assets->GetJobSystem());
        }
    }
    if (m_World == nullptr || m_WorldId != world.GetWorldId())
    {
        ReleaseState();
        m_World = &world;
        m_WorldId = world.GetWorldId();
    }
    // A packaged game ranks by the list of built combinations, which the build ranked by the built platform's scenes.
    if (m_Packaged && !m_GaveBuildRanks && m_Packaged->HasList())
    {
        m_Results->SetBuildRanks(m_Packaged->BuildRanks());
        m_GaveBuildRanks = true;
    }
    m_Results->Update(world);
    if (m_Packaged && m_GaveBuildRanks && m_Results->GetVersion() != m_CheckedVersion)
    {
        m_Packaged->Check(m_Results->All());
        m_CheckedVersion = m_Results->GetVersion();
    }
    // The far forms that the world's admitted placements name become resident, and the others leave.
    if (m_FarFormAssets != nullptr)
    {
        FarFormRenderFeature& farForms = m_RenderServices->EnsureFeature<FarFormRenderFeature>(
            m_FarFormAssets->GetRegistry(), m_FarFormAssets->GetJobSystem());
        if (m_Results->GetVersion() != m_NamedVersion)
        {
            farForms.SetNamedFarForms(m_WorldId, m_Results->All());
            m_NamedVersion = m_Results->GetVersion();
        }
        farForms.Update(*m_RenderServices);
        if (!m_Groups)
            m_Groups = std::make_unique<FarDrawGroups>(*m_RenderServices);
        m_Groups->Update(world, m_Results->All(), m_Results->GetVersion(), farForms);
    }
    // World::Clear removes singletons, so the update sets the states again when they are missing.
    const FarPlacementResultsState* state = world.GetSingleton<FarPlacementResultsState>();
    if (state == nullptr || state->Results != m_Results.get())
        world.SetSingleton(FarPlacementResultsState{m_Results.get()});
    const InstanceRowOverrides* overrides = m_Groups ? &m_Groups->Overrides() : nullptr;
    const InstanceRowOverridesState* overridesState = world.GetSingleton<InstanceRowOverridesState>();
    if (overrides != nullptr && (overridesState == nullptr || overridesState->Overrides != overrides))
        world.SetSingleton(InstanceRowOverridesState{overrides});
}

} // namespace GameEngine::Engine::Renderer
