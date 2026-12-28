#pragma once

#include "UndoRedo/IEditorCommand.h"

#include "AssetCore/GUID.h"
#include "ECS/ECS.h"
#include "PageStreaming/Height/HeightPageLayer.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <vector>

namespace GameEngine::Components { struct Terrain; }
namespace GameEngine::ECS { class World; }
namespace GameEngine::TerrainECS { class TerrainService; }

namespace GameEngine::Editor
{

/// One undo entry for a planet sculpt brush stroke: the pages of the planet's height page layer the
/// stroke changed, as they were before it and after it. Undo and redo put them back byte for byte
/// through TerrainService::RestorePlanetSculptPages, which rewrites the height pages they reach. They
/// load the sculpt file that the planet names first when the sculpt in memory is not of that file. When the sculpt
/// is not as the stroke left it, only the pages that a sculpt file keeps change. When a save of another copy of the
/// same subscene put newer strokes there, the sculpt stays as it is.
/// Do adds the stroke to the sculpt as it is now, which can differ from the one the brush wrote: the change
/// review of Play keeps a stroke on the sculpt that Stop put back.
class PlanetSculptStrokeCommand final : public IEditorCommand
{
public:
    /// `world` (when set) holds the planet's Terrain; its height layer reference before the stroke is the one that
    /// Undo gives back after a Save of the emptied sculpt cleared it.
    PlanetSculptStrokeCommand(TerrainECS::TerrainService* service, ECS::World* world, ECS::EntityHandle planet,
                              std::vector<PageStreaming::HeightPageLayerPage> before,
                              std::vector<PageStreaming::HeightPageLayerPage> after);

    const char* GetName() const override { return "Planet Sculpt Stroke"; }
    const char* GetTypeName() const override { return "PlanetSculptStrokeCommand"; }

    void Do() override;
    void Redo() override;
    void Undo() override;

    std::size_t EstimateMemoryBytes() const override
    {
        return PagesBytes(m_Before) + PagesBytes(m_After);
    }

private:
    static std::size_t PagesBytes(const std::vector<PageStreaming::HeightPageLayerPage>& pages)
    {
        std::size_t totalBytes = 0;
        for (const PageStreaming::HeightPageLayerPage& page : pages)
            totalBytes += page.Deltas.size() * sizeof(float32);
        return totalBytes;
    }
    void ReadLayerReference();
    // Loads the sculpt file that the planet names. Returns why the planet cannot take the stroke, or null when it can.
    const char* LoadSculptOfPlanet();
    // Loads the sculpt file that `terrain` names, when the sculpt in memory is not of that file.
    void LoadSculptOf(const Components::Terrain& terrain);
    // Puts `pages` into the sculpt of the file that the planet names, in the place of `held`. Does nothing when that
    // file does not load. Returns false, and changes no page, when newer strokes of another copy of the subscene are
    // there, or when the sculpt cannot take the pages.
    bool ReplacePages(const std::vector<PageStreaming::HeightPageLayerPage>& held,
                      const std::vector<PageStreaming::HeightPageLayerPage>& pages);
    // Changes the pages that a sculpt file keeps from `now` to `pages`; the sculpt composes the coarser ones. Makes the
    // sculpt when the planet has none, or an empty one of another Planet Radius. Returns false when it is locked.
    bool ChangeAuthoredPages(std::vector<PageStreaming::HeightPageLayerPage> now,
                             std::vector<PageStreaming::HeightPageLayerPage> pages);
    // Keeps the size, the version and the write time of the sculpt in memory, which has the stroke.
    void ReadSculpt();
    void ReturnLayerReference();

    TerrainECS::TerrainService* m_Service = nullptr; // not owned
    ECS::World* m_World = nullptr;                   // not owned
    ECS::EntityHandle m_Planet;                      // the planet's terrain entity
    GUID m_LayerBefore;                              // the planet's height layer reference before the stroke
    std::optional<std::filesystem::file_time_type> m_WriteTimeBefore; // the LayerWriteTime of m_LayerBefore
    uint32 m_FaceSamples = 0;                        // level-0 samples a side of the layer the stroke wrote
    uint64 m_SculptVersion = 0;                      // the version of the sculpt directly after the stroke
    std::vector<PageStreaming::HeightPageLayerPage> m_Before;
    std::vector<PageStreaming::HeightPageLayerPage> m_After;
};

} // namespace GameEngine::Editor
