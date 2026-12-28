#include "Terrain/Planet/PlanetSculptStrokeCommand.h"

#include "Assets/AssetManager.h"
#include "Components/Name.h"
#include "Components/Terrain/Terrain.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "Terrain/Planet/PlanetHeightLayerSaver.h"
#include "TerrainECS/TerrainService.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

using Pages = std::vector<PageStreaming::HeightPageLayerPage>;

// True when the layer held none of `pages`.
bool HoldsNoPage(const Pages& pages)
{
    return std::ranges::all_of(pages, [](const Pages::value_type& page) { return page.Deltas.empty(); });
}

// True when the sculpt file of `layer` is on the disk. The project knows a file that a save deleted for a while longer.
bool HasLayerFile(const GUID& layer)
{
    EngineCore& engine = EngineCore::GetInstance();
    if (!engine.IsInitialized())
        return false;
    const std::filesystem::path file = PlanetLayerFileOf(layer, engine.GetAssetManager().GetRegistry());
    return !file.empty() && FileSystem::IsNameTaken(file);
}

bool HaveSameSamples(const Pages& pages, const Pages& others)
{
    return std::ranges::equal(pages, others, {}, &PageStreaming::HeightPageLayerPage::Deltas,
                              &PageStreaming::HeightPageLayerPage::Deltas);
}

} // namespace

PlanetSculptStrokeCommand::PlanetSculptStrokeCommand(TerrainECS::TerrainService* service, ECS::World* world,
                                                     ECS::EntityHandle planet,
                                                     std::vector<PageStreaming::HeightPageLayerPage> before,
                                                     std::vector<PageStreaming::HeightPageLayerPage> after)
    : m_Service(service), m_World(world), m_Planet(planet), m_Before(std::move(before)), m_After(std::move(after))
{
    ReadLayerReference();
    if (m_Service)
        ReadSculpt();
}

void PlanetSculptStrokeCommand::ReadSculpt()
{
    const TerrainECS::TerrainService::PlanetPageOverlay* overlay = m_Service->FindPlanetPageOverlay(m_Planet);
    m_WriteTimeBefore = overlay ? overlay->LayerWriteTime : std::nullopt;
    if (!overlay || !overlay->Layer)
        return;
    m_FaceSamples = overlay->Layer->Levels()[0].SamplesX;
    m_SculptVersion = overlay->SculptVersion;
}

void PlanetSculptStrokeCommand::ReadLayerReference()
{
    // A stroke does not change the reference, so the reference now is the one before the stroke.
    if (const auto* terrain = m_World ? m_World->GetComponent<Components::Terrain>(m_Planet) : nullptr)
        m_LayerBefore = terrain->HeightLayerGuid.ToGuid();
}

const char* PlanetSculptStrokeCommand::LoadSculptOfPlanet()
{
    if (!m_World)
        return nullptr;
    // A sculpt for an entity that is a planet only in Play would ask for a save that nothing can write.
    const auto* terrain = m_World->GetComponent<Components::Terrain>(m_Planet);
    if (!terrain || terrain->Domain != Components::TerrainDomain::Spherical)
        return "It is a planet only in Play Mode.";
    ReadLayerReference();
    LoadSculptOf(*terrain);
    // The stroke alone is not the planet's sculpt, so it does not take the place of a file that is missing. A file that
    // failed to load locks the sculpt, and AddPlanetSculptStroke refuses the stroke.
    const TerrainECS::TerrainService::PlanetPageOverlay* overlay = m_Service->FindPlanetPageOverlay(m_Planet);
    const bool fileIsMissing = !m_LayerBefore.IsNull() && !m_Service->FindPlanetSculpt(m_Planet, m_LayerBefore) &&
                               (!overlay || overlay->LayerLoadFailed.IsNull());
    return fileIsMissing ? "The project does not have the sculpt file of the planet. Restore the file." : nullptr;
}

void PlanetSculptStrokeCommand::LoadSculptOf(const Components::Terrain& terrain)
{
    const auto* name = m_World->GetComponent<Components::Name>(m_Planet);
    m_Service->EnsurePlanetHeightLayerLoaded(m_Planet, name ? name->View() : std::string_view{}, m_FaceSamples,
                                             terrain.SamplesPerMeter > 0.0f ? 1.0f / terrain.SamplesPerMeter : 0.0f,
                                             terrain.HeightLayerGuid.ToGuid());
}

bool PlanetSculptStrokeCommand::ReplacePages(const Pages& held, const Pages& pages)
{
    if (const auto* terrain = m_World ? m_World->GetComponent<Components::Terrain>(m_Planet) : nullptr)
    {
        // The step before this one can have changed the reference with no frame since, so the sculpt in memory can be
        // that of another file.
        LoadSculptOf(*terrain);
        const GUID layer = terrain->HeightLayerGuid.ToGuid();
        if (!layer.IsNull() && !m_Service->FindPlanetSculpt(m_Planet, layer))
            return true;
    }
    const Pages now = m_Service->CopyPlanetSculptPages(m_Planet, pages);
    // With no sculpt in memory, a planet that had a file gets it back with the reference (ReturnLayerReference).
    if (now.empty() ? HoldsNoPage(pages) || HasLayerFile(m_LayerBefore) : HaveSameSamples(now, pages))
        return true;

    // A part of a stroke would leave a step in the ground at the border of a page, so all pages go back or none.
    const TerrainECS::TerrainService::PlanetPageOverlay* overlay = m_Service->FindPlanetPageOverlay(m_Planet);
    const PageStreaming::HeightPageLayer* sculpt = overlay ? overlay->Layer.get() : nullptr;
    if (sculpt && sculpt->Levels()[0].SamplesX == m_FaceSamples && HaveSameSamples(now, held))
    {
        m_Service->RestorePlanetSculptPages(m_Planet, pages);
        return true;
    }
    const bool isOlderThanFile = overlay && m_SculptVersion < overlay->AssetReplacedVersion;
    if (!isOlderThanFile && ChangeAuthoredPages(now, pages))
        return true;
    std::string text = std::format(
        "The undo or redo of a stroke on \"{}\" changed nothing, because the sculpt on this side of the planet is not "
        "as this stroke left it. A save of another copy of the same subscene, or a change of the Planet Radius or the "
        "Height Layer, can cause that.",
        m_World ? EntityDisplayName(*m_World, m_Planet) : EntityIdLabel(m_Planet));
    Logger::Log::Warning("{}", text);
    ShowSceneViewNotice(std::move(text));
    return false;
}

bool PlanetSculptStrokeCommand::ChangeAuthoredPages(Pages now, Pages pages)
{
    // The coarser pages of `pages` also have strokes that this sculpt does not have, so they cannot go in as they are.
    if (!m_Service->PlanetSculptRefusal(m_Planet, m_FaceSamples, /*level0Texel*/ 0.0f).empty())
        return false;
    if (now.empty())
    {
        now = pages;
        for (PageStreaming::HeightPageLayerPage& page : now)
            page.Deltas.clear();
    }
    m_Service->AddPlanetSculptStroke(m_Planet, m_FaceSamples, now, pages);
    return true;
}

void PlanetSculptStrokeCommand::Do()
{
    if (!m_Service)
        return;
    const char* refusal = LoadSculptOfPlanet();
    if (refusal)
    {
        m_Before.clear();
        m_After.clear();
    }
    else
    {
        m_Service->AddPlanetSculptStroke(m_Planet, m_FaceSamples, m_Before, m_After);
        if (m_Before.empty())
            refusal = "The sculpt is locked. The Terrain inspector of the planet shows the fix.";
        else
            ReadSculpt();
    }
    if (refusal)
        Logger::Log::Warning("{}: a sculpt stroke of Play Mode is not in the scene. {}",
                             m_World ? EntityDisplayName(*m_World, m_Planet) : EntityIdLabel(m_Planet), refusal);
}

void PlanetSculptStrokeCommand::Redo()
{
    if (!m_Service || !ReplacePages(m_Before, m_After))
        return;
    // A save after the undo wrote the file again.
    if (const TerrainECS::TerrainService::PlanetPageOverlay* overlay = m_Service->FindPlanetPageOverlay(m_Planet))
        m_WriteTimeBefore = overlay->LayerWriteTime;
}

void PlanetSculptStrokeCommand::Undo()
{
    if (m_Service && ReplacePages(m_After, m_Before))
        ReturnLayerReference();
}

void PlanetSculptStrokeCommand::ReturnLayerReference()
{
    const auto* terrain = m_World ? m_World->GetComponent<Components::Terrain>(m_Planet) : nullptr;
    if (!terrain || m_LayerBefore.IsNull() || !terrain->HeightLayerGuid.IsNull())
        return;
    // With no sculpt in memory the layer loader reads the file. A file that a save deleted would lock the sculpt.
    const TerrainECS::TerrainService::PlanetPageOverlay* overlay = m_Service->FindPlanetPageOverlay(m_Planet);
    if ((!overlay || !overlay->Layer) && !HasLayerFile(m_LayerBefore))
        return;
    // A Save of the emptied sculpt cleared the reference. The resolve of PlanetLayerReferences maps a reference that a
    // later save replaced.
    Components::Terrain updated = *terrain;
    updated.HeightLayerGuid.Set(m_LayerBefore);
    m_World->AddComponentImmediate(m_Planet, updated);
    // A planet that holds the restored sculpt keeps it: the layer loader must not read the file over it. A planet
    // whose sculpt was reset holds no layer, so the loader reads the file.
    overlay = m_Service->FindPlanetPageOverlay(m_Planet);
    if (overlay && overlay->Layer)
        m_Service->ReturnPlanetHeightLayer(m_Planet, m_LayerBefore, overlay->SavedSculptVersion, m_WriteTimeBefore);
}

} // namespace GameEngine::Editor
