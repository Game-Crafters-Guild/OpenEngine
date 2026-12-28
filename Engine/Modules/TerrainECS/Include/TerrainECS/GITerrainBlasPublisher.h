#pragma once

#include "Mathematics/Rect.h"
#include "Mathematics/WorldPosition.h"
#include "TerrainECS/PlanarHeightfieldEditCursor.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "Types/Types.h"

#include <atomic>
#include <memory>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Engine::Renderer
{
class GITerrainBlasRings;
class RenderServices;
}  // namespace GameEngine::Engine::Renderer

namespace GameEngine::TerrainECS
{

/// Publishes active planar terrain height sampling and incremental edit dirty rects from an ECS world
/// to GITerrainBlasRings while GI has a claimed trace-scene viewpoint.
class GITerrainBlasPublisher
{
  public:
    GITerrainBlasPublisher() = default;
    ~GITerrainBlasPublisher();
    GITerrainBlasPublisher(const GITerrainBlasPublisher&) = delete;
    GITerrainBlasPublisher& operator=(const GITerrainBlasPublisher&) = delete;

    void Publish(ECS::World& world, Engine::Renderer::RenderServices* renderServices);
    void Clear();

  private:
    static bool PrepareSampleCallback(void* userData);
    static double SampleHeightCallback(double worldX, double worldZ, void* userData);

    bool RefreshSamplingQuery();

    struct TerrainKey
    {
        uint64 WholeMapIdentity = 0;
        uint64 PageSource = 0;
        float64 FootprintOriginX = 0.0;
        float64 FootprintOriginZ = 0.0;
        float32 FootprintSizeX = 0.0f;
        float32 FootprintSizeZ = 0.0f;
        float32 OriginY = 0.0f;
        float32 HeightScale = 0.0f;

        bool operator==(const TerrainKey&) const = default;
    };

    TerrainKey m_Key{};
    bool m_HasKey = false;
    ECS::World* m_PublishedWorld = nullptr;
    Mathematics::WorldPosition m_PublishedEyePos{};
    SurfaceHeightQuery m_Query{};
    PlanarHeightfieldEditCursor m_EditCursor{};
    SurfaceHeightPageStamp m_PageStamp{};
    std::vector<Mathematics::Rect> m_DirtyRects;
    Engine::Renderer::GITerrainBlasRings* m_PublishedRings = nullptr;
    std::weak_ptr<const std::atomic<bool>> m_RingsAlive{};
};

}  // namespace GameEngine::TerrainECS
