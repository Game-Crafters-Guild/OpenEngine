#include "FarRepresentation/FarNeedSweep.h"

#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "ECS/ECSTemplates.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"
#include "Engine/Rendering/MeshLODThresholds.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/ViewLodPolicy.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Rendering/Common/MatrixUtils.h"

#include <algorithm>

namespace GameEngine::Editor
{

float FarNeedSweep::NeedAt(float diameterPx, float switchSizePx)
{
    if (switchSizePx <= 0.0f || diameterPx <= 0.0f || diameterPx >= kNearSwitchFactor * switchSizePx)
        return 0.0f;
    return std::min(diameterPx / switchSizePx, switchSizePx / diameterPx);
}

void FarNeedSweep::CollectViews(const Engine::Renderer::ViewRegistry& views, uint64 worldId)
{
    m_Views.clear();
    for (const Rendering::ViewDesc& view : views.GetViews())
    {
        const bool shown = view.purpose == Rendering::ViewPurpose::Game || view.purpose == Rendering::ViewPurpose::EditorScene;
        if (!shown || !view.RenderedByPipeline() || !view.DrawsWorld() || !view.DrawsWorldId(worldId))
            continue;
        const Rendering::CameraData camera = views.ResolveCameraData(view.id);
        const Rendering::LodProjection projection = Engine::Renderer::ViewLodPolicy::Projection(camera);
        if (projection.ScaleY <= 0.0f)
            continue;
        const uint32 height = views.GetViewWorldViewportHeight(view.id);
        m_Views.push_back({Engine::Renderer::CameraEye(camera), projection,
                           static_cast<float>(height != 0u ? height : Rendering::kLodSseFallbackViewportH)});
    }
}

void FarNeedSweep::Update(const ECS::World& world, const Engine::Renderer::FarPlacementResults& results,
                          const Engine::Renderer::ViewRegistry& views, FarRepresentationBakeService& bake,
                          Clock::time_point now)
{
    if (now < m_NextSweep)
        return;
    m_NextSweep = now + kPeriod;
    bake.WaitingFarForms(m_Waiting);
    if (m_Waiting.empty())
        return;
    GE_CPU_PROFILE_SCOPE("FarNeedSweep.Sweep");
    m_Needs.assign(m_Waiting.size(), 0.0f);
    CollectViews(views, world.GetWorldId());
    if (!m_Views.empty())
        MeasureNeeds(world, results);
    for (std::size_t index = 0; index < m_Waiting.size(); ++index)
        bake.SetNeed(m_Waiting[index].Identity, m_Needs[index]);
}

void FarNeedSweep::MeasureNeeds(const ECS::World& world, const Engine::Renderer::FarPlacementResults& results)
{
    for (const auto& [root, result] : results.All())
    {
        if (!result.Admitted)
            continue;
        // m_Waiting is in the order of the identities (WaitingFarForms).
        const auto waiting = std::lower_bound(m_Waiting.begin(), m_Waiting.end(), result.Identity,
                                              [](const WaitingFarForm& farForm, uint64 identity)
                                              { return farForm.Identity < identity; });
        if (waiting == m_Waiting.end() || waiting->Identity != result.Identity)
            continue;
        const Components::WorldTransform* pose = world.GetComponent<Components::WorldTransform>(root);
        if (!pose || !pose->HoldsPose(world.HasComponent<Components::Transform>(root)))
            continue;
        const Mathematics::WorldPosition center = pose->Position + pose->Basis.Transform(waiting->SphereCenter);
        const float radius = waiting->SphereRadius *
                             Rendering::MatrixUtils::LargestAxisScale(pose->ToMatrix4x4(Mathematics::Vector3{}).Data());
        float& need = m_Needs[static_cast<std::size_t>(waiting - m_Waiting.begin())];
        for (const View& view : m_Views)
        {
            const float diameterPx = view.Projection.Coverage(radius, (center - view.Eye).Length()) * view.HeightPx;
            need = std::max(need, NeedAt(diameterPx, waiting->SwitchSizePx));
        }
    }
}

} // namespace GameEngine::Editor
