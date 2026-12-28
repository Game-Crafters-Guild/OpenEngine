#include "SceneDrawWarm.h"

#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneColorGrab.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Logger/Logger.h"

#include <algorithm>

namespace GameEngine::Engine::Renderer
{
SceneColorDrawKeys EnumerateSceneColorDrawKeys(const Material& material,
                                               Rendering::VertexAttributeFlags boundVertexFlags,
                                               bool fades,
                                               Rendering::MaterialKeyword worldPassKeywords,
                                               ReliefDepthSource relief)
{
    const Rendering::MaterialKeyword head = WorldEntityColorKeywords(
        worldPassKeywords, material.GetVariantKey().materialKeywords, material.GetAlphaMode(), relief);
    SceneColorDrawKeys keys;
    keys.PushBack({boundVertexFlags, head, ColorDepthTest::Material});
    if (ColorTestsPrepassCoverage(material.GetVariantKey().materialKeywords, material.GetAlphaMode(), relief,
                                  material.GetDepthTestOverride().value_or(true)))
        keys.PushBack({boundVertexFlags, head, ColorDepthTest::EqualToPrepass});
    if (fades)
        keys.PushBack({boundVertexFlags, head | Rendering::MaterialKeyword::LodCrossfade, ColorDepthTest::Material});
    return keys;
}

size_t SceneDrawWarm::NotedDrawHash::operator()(const std::pair<uint64_t, GUID>& draw) const noexcept
{
    const size_t h = std::hash<uint64_t>{}(draw.first);
    return h ^ (std::hash<GUID>{}(draw.second) + 0x9e3779b9 + (h << 6) + (h >> 2));
}

void SceneDrawWarm::Note(Rendering::MeshGPUHandle mesh, const GUID& materialGuid)
{
    if (!mesh.IsValid() || materialGuid.IsNull())
        return;
    if (!m_Noted.insert({static_cast<uint64_t>(mesh), materialGuid}).second)
        return;
    m_Pending.push_back({mesh, materialGuid});
    if (m_EpisodeOpen)
        return;
    m_EpisodeOpen = true;
    m_EpisodeStart = std::chrono::steady_clock::now();
    m_EpisodeFrames = 0;
    m_EpisodeDraws = 0;
}

size_t SceneDrawWarm::Step(RenderServices& renderServices)
{
    if (!m_EpisodeOpen)
        return 0;
    ++m_EpisodeFrames;
    if (m_Pending.empty())
    {
        SettleEpisode(renderServices);
        return 0;
    }
    // A view that has declared no world pass has neither keywords nor formats to warm for yet. The
    // list keeps its storage across frames.
    std::vector<WorldView>& views = m_Views;
    views.clear();
    for (const Rendering::ViewDesc& view : renderServices.Views().GetViews())
    {
        const std::optional<Rendering::MaterialKeyword> keywords =
            renderServices.Views().GetViewDeclaredWorldPassKeywords(view.id);
        const Rendering::PipelineFormatKey formats = renderServices.Views().GetViewWorldColorFormatKey(view.id);
        if (keywords && formats.ColorCount != 0)
        {
            const ReliefDepthSource relief = renderServices.Views().GetViewWorldReliefDepthSource(view.id);
            const Rendering::PipelineFormatKey prepassFormats =
                relief != ReliefDepthSource::NoPrepass ? renderServices.Views().GetViewPrepassFormatKey(view.id)
                                                       : Rendering::PipelineFormatKey{};
            const ExtractedLight* sun = SelectPrimaryDirectional(renderServices.GetWorldLights(view.worldId));
            const ViewRegistry::PerViewResources& perView = *renderServices.Views().FindPerView(view.id);
            views.push_back({*keywords, relief, formats, prepassFormats, sun && sun->castsShadows != 0,
                             perView.TransmissivePassKey, perView.SortedPassKey});
        }
    }
    if (views.empty())
        return 0;

    size_t requested = 0;
    std::erase_if(m_Pending, [this, &renderServices, &views, &requested](const NotedDraw& draw) {
        const bool done = WarmDraw(draw, renderServices, views);
        if (!done)
            return false;
        m_Noted.erase({static_cast<uint64_t>(draw.Mesh), draw.Material});
        if (renderServices.GetMeshGPURegistry().Find(draw.Mesh))
        {
            ++requested;
            m_Awaiting.insert(draw.Material);
        }
        return true;
    });
    m_EpisodeDraws += static_cast<uint32_t>(requested);
    SettleEpisode(renderServices);
    return requested;
}

void SceneDrawWarm::SettleEpisode(RenderServices& renderServices)
{
    renderServices.Materials().Variants().RetainMaterialsWithBuildsInFlight(m_Awaiting);
    if (!m_Pending.empty() || !m_Awaiting.empty())
        return;
    m_EpisodeOpen = false;
    // An episode that settles in the frame that requested it waited for nothing (a warm draw noted
    // again, a unit spawned with a warm material): no line.
    if (m_EpisodeFrames <= 1)
        return;
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_EpisodeStart).count();
    Logger::Log::Info("Scene draw warm: the pipelines of {} draw(s) are ready {:.0f} ms after the first "
                      "draw was noted, over {} frame(s)",
                      m_EpisodeDraws, ms, m_EpisodeFrames);
}

bool SceneDrawWarm::WarmDraw(const NotedDraw& draw, RenderServices& renderServices, const std::vector<WorldView>& views)
{
    const Rendering::MeshGPURegistry& meshes = renderServices.GetMeshGPURegistry();
    const Rendering::MeshGPUEntry* entry = meshes.Find(draw.Mesh);
    if (!entry)
        return true; // unregistered since it was noted: nothing to warm
    const Material* material = renderServices.Materials().Registry().Find(draw.Material);
    if (!material || !material->GetGraphicsPipelineId().IsValid())
        return false;
    Rendering::MeshGPUEntryBindings bindings{};
    if (!meshes.TryGetDrawableBindings(*entry, bindings))
        return false;
    const Rendering::VertexAttributeFlags bound = BoundStreamVertexFlags(*entry, bindings, material->IgnoresVertexColor());
    // A row with far terms fades to and from its far form even with one level.
    const bool fades = entry->lodCount > 1 || meshes.CarriesFarTerms(draw.Mesh);
    PipelineVariantCache& variants = renderServices.Materials().Variants();
    const Rendering::FrontFace frontFace = renderServices.GetFrontFace();
    const bool transmissive = IsTransmissiveMaterial(*material);
    const bool sorted = IsOrderDependentBlendMaterial(*material);
    for (const WorldView& view : views)
    {
        // The pass that draws the material's class, and the pipeline of its own that the pass draws with: the sort of
        // the blends, or the copy of the color that the glass refracts.
        ViewRegistry::PerViewResources::ColorPassKey pass{view.Formats, view.Keywords};
        if (sorted && view.Sorted)
        {
            pass = *view.Sorted;
            renderServices.RequestSortedTransparentDrainPipeline();
        }
        else if (transmissive && view.Transmissive)
        {
            pass = *view.Transmissive;
            renderServices.GetOrCreateTransmissionSceneGrab().RequestPipeline(*renderServices.GetDevice(),
                                                                              pass.Formats);
        }
        for (const SceneColorDrawKey& key :
             EnumerateSceneColorDrawKeys(*material, bound, fades, pass.Keywords, view.Relief))
            variants.WarmColorVariant(*material, key.VertexFlags, entry->topology, key.PassKeywords,
                                      frontFace, key.DepthTest, pass.Formats);
    }
    if (FilterDepthPassMaterial(DepthPassType::Prepass, material->GetAlphaMode(), transmissive) ==
        DepthPassMaterialFilter::Draws)
    {
        const EntityDepthHead head = ChooseEntityDepthHead(*material, *entry, bindings, DepthPassType::Prepass,
                                                           kEntityDepthPassKeywords,
                                                           renderServices.GetProfile().IsCompat());
        for (const WorldView& view : views)
        {
            if (head.Choice.UseSharedDepth)
                variants.WarmSharedDepth(DepthPassType::Prepass, head.DepthVertexFlags, entry->topology,
                                         material->IsDoubleSided(), frontFace, view.PrepassFormats);
            else
                variants.WarmPrepassVariant(*material, head.DrawVertexFlags, entry->topology, head.Choice.Keywords,
                                            frontFace, view.PrepassFormats);
        }
    }
    const bool cascades = std::ranges::any_of(views, &WorldView::SunCastsShadows);
    if (cascades && FilterDepthPassMaterial(DepthPassType::ShadowCascade, material->GetAlphaMode(), transmissive) ==
                        DepthPassMaterialFilter::Draws)
    {
        const EntityDepthHead head = ChooseEntityDepthHead(*material, *entry, bindings, DepthPassType::ShadowCascade,
                                                           kEntityDepthPassKeywords,
                                                           renderServices.GetProfile().IsCompat());
        if (head.Choice.UseSharedDepth)
            variants.WarmSharedDepth(DepthPassType::ShadowCascade, head.DepthVertexFlags, entry->topology,
                                     material->IsDoubleSided(), frontFace,
                                     *CameraPrepassFormatKey(ShadowMapRenderFeature::kCascadeDepthFormat, 1u));
    }
    return true;
}

} // namespace GameEngine::Engine::Renderer
