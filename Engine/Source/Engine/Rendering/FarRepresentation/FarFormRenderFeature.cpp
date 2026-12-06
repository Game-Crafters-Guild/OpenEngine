#include "Engine/Rendering/FarRepresentation/FarFormRenderFeature.h"

#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneDrawWarm.h"
#include "FarFormMaterial.h"
#include "FarFormTable.h"

#include <cassert>
#include <format>

namespace GameEngine::Engine::Renderer
{

namespace
{

// The far quad row of a far form: the quad with the far form's sphere, its far terms and the far quad bit.
Rendering::MeshGPURowOverride QuadRowOf(const Mathematics::Vector3& sphereCenter, float sphereRadius, uint32 farTerms)
{
    Rendering::MeshGPURowOverride row;
    row.BoundingCenter = sphereCenter;
    row.BoundingRadius = sphereRadius;
    row.FarTerms = farTerms;
    row.FarQuad = true;
    return row;
}

} // namespace

FarFormRenderFeature::FarFormRenderFeature(const AssetRegistry& registry, JobSystem::WorkStealingThreadPool& jobs)
    : m_Table(std::make_unique<FarFormTable>(registry, jobs))
{
}

// The far quad rows go with the mesh registry, which the render services own with this feature.
FarFormRenderFeature::~FarFormRenderFeature() = default;

void FarFormRenderFeature::SetFileLocator(FileLocator locator)
{
    m_Table->SetFileLocator(std::move(locator));
}

void FarFormRenderFeature::FilesChanged()
{
    m_Table->FilesChanged();
}

void FarFormRenderFeature::SetNamedFarForms(uint64 world,
                                            std::span<const std::pair<ECS::EntityHandle, FarPlacementResult>> results)
{
    m_Table->SetNamedFarForms(world, results);
}

void FarFormRenderFeature::ForgetWorld(uint64 world)
{
    m_Table->ForgetWorld(world);
}

void FarFormRenderFeature::Update(RenderServices& services)
{
    assert(services.Materials().IsOwnerThread() && "far materials register on the material system's thread");
    Rendering::MeshGPURegistry& meshes = services.GetMeshGPURegistry();
    const ViewLodPolicy& policy = services.GetViewLodPolicy();
    m_Table->Update(policy.GetDensityBudget(), policy.GetFarMatchPreset());

    // This update runs before the frame's extraction, and every graph that drew a far material ran before it.
    for (const uint64 identity : m_Table->TakeReleases())
    {
        StopDraw(meshes, identity);
        StopWarming(meshes, identity);
        m_Materials.Erase(identity);
    }
    for (FarFormUpload& upload : m_Table->TakeUploads())
    {
        // New levels of a far form (a new file, or a budget that shows larger sizes) replace its earlier far material.
        StopDraw(meshes, upload.Identity);
        StopWarming(meshes, upload.Identity);
        m_Materials.Erase(upload.Identity);
        std::string error;
        std::unique_ptr<FarFormMaterial> material = FarFormMaterial::Create(
            services, upload.Model, upload.Identity, FarFormMaterialUse::Draw, upload.Layout, upload.Maps, error);
        if (!material)
        {
            m_Table->MarkRefused(upload.Identity, std::format("its material cannot be made, because {}", error));
            continue;
        }
        Warming warming{upload.Identity, FarFormMapBytes(upload.Layout, !upload.Maps.Map3.empty()), {}};
        Draw& pending = warming.Pending;
        pending.SphereCenter = upload.Layout.SphereCenter;
        pending.SphereRadius = upload.Layout.SphereRadius;
        pending.Parts = upload.Layout.Parts;
        pending.FarTerms = m_Table->FarTerms(upload.Identity).value_or(0u);
        pending.QuadRow =
            meshes.AcquireDerivedRow(Quad(meshes), QuadRowOf(pending.SphereCenter, pending.SphereRadius, pending.FarTerms));
        // The scene warm builds the quad row's color variants, its fade tail included, for every world view.
        services.Materials().SceneWarm().Note(pending.QuadRow, material->GetGuid());
        m_Warming.push_back(warming);
        m_Materials.InsertOrAssign(upload.Identity, std::move(material));
    }

    std::erase_if(m_Warming, [this, &services](const Warming& warming) { return BecameResident(services, warming); });
    FollowFarTerms(meshes);
}

std::optional<FarSwitchRadius> FarFormRenderFeature::SwitchRadiusPx(uint64 identity, float viewDensityBudget) const
{
    return m_Table->SwitchRadiusPx(identity, viewDensityBudget);
}

const FarFormRenderFeature::Draw* FarFormRenderFeature::FindDraw(uint64 identity) const
{
    return m_Draws.Find(identity);
}

void FarFormRenderFeature::OnDeviceRebuilt(::GameEngine::Rendering::IDevice*)
{
    for (auto& [identity, material] : m_Materials)
        material->ForgetMapsAfterDeviceRebuild();
    m_Table->ReadUploadedAgain();
}

bool FarFormRenderFeature::BecameResident(RenderServices& services, const Warming& warming)
{
    // Resident once the base pipeline is published and no pipeline of the far material builds.
    MaterialSystem& materials = services.Materials();
    const std::unique_ptr<FarFormMaterial>* material = m_Materials.Find(warming.Identity);
    const Material* registered = material ? materials.Registry().Find((*material)->GetGuid()) : nullptr;
    if (!registered || !registered->GetGraphicsPipelineId().IsValid() ||
        materials.Variants().HasPipelineBuildsInFlight(*registered))
        return false;
    m_Table->MarkResident(warming.Identity, warming.Bytes);
    Draw draw = warming.Pending;
    draw.DrawMaterial = registered;
    if (draw.QuadRow.IsValid())
    {
        m_Draws.InsertOrAssign(warming.Identity, draw);
        ++m_DrawVersion;
    }
    return true;
}

void FarFormRenderFeature::StopWarming(Rendering::MeshGPURegistry& meshes, uint64 identity)
{
    for (const Warming& warming : m_Warming)
        if (warming.Identity == identity)
            meshes.ReleaseDerivedRow(warming.Pending.QuadRow);
    std::erase_if(m_Warming, [identity](const Warming& warming) { return warming.Identity == identity; });
}

void FarFormRenderFeature::StopDraw(Rendering::MeshGPURegistry& meshes, uint64 identity)
{
    const Draw* draw = m_Draws.Find(identity);
    if (draw == nullptr)
        return;
    meshes.ReleaseDerivedRow(draw->QuadRow);
    m_Draws.Erase(identity);
    ++m_DrawVersion;
}

void FarFormRenderFeature::FollowFarTerms(Rendering::MeshGPURegistry& meshes)
{
    for (auto& [identity, draw] : m_Draws)
    {
        const uint32 farTerms = m_Table->FarTerms(identity).value_or(0u);
        if (farTerms == draw.FarTerms)
            continue;
        Draw next = draw;
        next.FarTerms = farTerms;
        next.QuadRow =
            meshes.AcquireDerivedRow(Quad(meshes), QuadRowOf(next.SphereCenter, next.SphereRadius, next.FarTerms));
        // A failed acquire keeps the earlier row, so the far form draws with its earlier terms.
        if (!next.QuadRow.IsValid())
            continue;
        meshes.ReleaseDerivedRow(draw.QuadRow);
        draw = next;
        ++m_DrawVersion;
    }
}

Rendering::MeshGPUHandle FarFormRenderFeature::Quad(Rendering::MeshGPURegistry& meshes)
{
    // The engine's built-in quad primitive: a device rebuild regenerates it from its GUID.
    if (!meshes.Find(m_Quad))
        m_Quad = meshes.RegisterSubmesh({PrimitiveGenerator::PlaneSpriteUvGuid(), 0u},
                                        PrimitiveGenerator::GeneratePlaneSpriteUv());
    return m_Quad;
}

} // namespace GameEngine::Engine::Renderer
