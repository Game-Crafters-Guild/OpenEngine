#include "TerrainECS/GITerrainBlasPublisher.h"

#include "Core/CpuProfiler.h"
#include "ECS/ECS.h"
#include "ECS/Entity.h"
#include "Engine/Rendering/DDGIEligibleView.h"
#include "Engine/Rendering/GITerrainBlasRings.h"
#include "Engine/Rendering/GITraceSceneService.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/WorldPosition.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <span>

namespace GameEngine::TerrainECS
{

namespace
{

float32 ResolveGiTerrainCellSize(const SurfaceHeightQuery& query)
{
    const float32 spacing = std::min(query.LatticeSpacingX(), query.LatticeSpacingZ());
    if (!std::isfinite(spacing) || spacing <= 0.0f)
        return 1.0f;
    return std::clamp(spacing, 1.0f, 4.0f);
}

float64 HorizontalDistanceToFootprint(const Mathematics::WorldPosition& point, const SurfaceHeightQuery& query)
{
    const float64 minX = query.FootprintOriginX();
    const float64 minZ = query.FootprintOriginZ();
    const float64 maxX = minX + static_cast<float64>(query.FootprintSizeX());
    const float64 maxZ = minZ + static_cast<float64>(query.FootprintSizeZ());
    const float64 dx = std::max({minX - point.X, point.X - maxX, 0.0});
    const float64 dz = std::max({minZ - point.Z, point.Z - maxZ, 0.0});
    return std::sqrt(dx * dx + dz * dz);
}

SurfaceHeightQuery ResolveReachablePlanarQuery(ECS::World& world, const Mathematics::WorldPosition& eyePos,
                                               float32& outBaseCellSize)
{
    const SurfaceTerrainsAt terrains = FindSurfaceTerrainsAt(world, eyePos);
    if (terrains.Covering.Terrain != nullptr)
    {
        SurfaceHeightQuery ground = SurfaceHeightQueryOf(terrains.Covering);
        if (!ground.IsValid())
            return {};
        outBaseCellSize = ResolveGiTerrainCellSize(ground);
        return ground;
    }
    if (terrains.Nearest.Terrain != nullptr)
    {
        SurfaceHeightQuery ground = SurfaceHeightQueryOf(terrains.Nearest);
        if (!ground.IsValid())
            return {};
        const float32 baseCellSize = ResolveGiTerrainCellSize(ground);
        const float64 ring1Reach =
            4.0 * static_cast<float64>(Engine::Renderer::GITerrainBlasRings::kTileCellsPerSide) * baseCellSize;
        if (HorizontalDistanceToFootprint(eyePos, ground) > ring1Reach)
            return {};
        outBaseCellSize = baseCellSize;
        return ground;
    }
    return {};
}

}  // namespace

GITerrainBlasPublisher::~GITerrainBlasPublisher()
{
    Clear();
}

void GITerrainBlasPublisher::Clear()
{
    if (m_PublishedRings)
    {
        if (auto alive = m_RingsAlive.lock(); alive && alive->load(std::memory_order_acquire))
            m_PublishedRings->ClearPublishedTerrainSource(this);
    }
    m_PublishedRings = nullptr;
    m_RingsAlive.reset();
    m_PublishedWorld = nullptr;
    m_PublishedEyePos = {};
    m_HasKey = false;
    m_Query = {};
    m_PageStamp = {};
    m_DirtyRects.clear();
}

bool GITerrainBlasPublisher::RefreshSamplingQuery()
{
    if (!m_PublishedWorld)
        return false;
    // Re-resolve a fresh SurfaceHeightQuery right before tile sampling so any intervening
    // TerrainPages::Update from another world cannot leave m_Query pointing at retired pages.
    float32 unusedCellSize = 1.0f;
    m_Query = ResolveReachablePlanarQuery(*m_PublishedWorld, m_PublishedEyePos, unusedCellSize);
    return m_Query.IsValid();
}

bool GITerrainBlasPublisher::PrepareSampleCallback(void* userData)
{
    auto* self = static_cast<GITerrainBlasPublisher*>(userData);
    return self != nullptr && self->RefreshSamplingQuery();
}

double GITerrainBlasPublisher::SampleHeightCallback(double worldX, double worldZ, void* userData)
{
    const auto* self = static_cast<const GITerrainBlasPublisher*>(userData);
    if (!self || !self->m_Query.IsValid())
        return std::numeric_limits<double>::quiet_NaN();
    SurfaceHeightSample sample{};
    if (!self->m_Query.SampleHeight(Mathematics::WorldPosition{worldX, 0.0, worldZ}, SurfaceHeightPolicy::AcceptCoarse,
                                    sample))
    {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return static_cast<double>(sample.Height);
}

void GITerrainBlasPublisher::Publish(ECS::World& world, Engine::Renderer::RenderServices* renderServices)
{
    GE_CPU_PROFILE_SCOPE("Terrain.GITerrainBlas");

    if (!renderServices)
    {
        Clear();
        return;
    }

    auto* giTraceScene = renderServices->GetFeature<Engine::Renderer::GITraceSceneService>();
    if (!giTraceScene || !giTraceScene->HasAnyClaimedViewpoint())
    {
        Clear();
        return;
    }

    bool isGameView = false;
    const Rendering::CameraData* chosenCam =
        Engine::Renderer::FindDDGIPrimaryCamera(renderServices->Views(), world.GetWorldId(), &isGameView);
    if (!chosenCam)
    {
        Clear();
        return;
    }

    const Mathematics::WorldPosition eyePos = Engine::Renderer::CameraEye(*chosenCam);
    const Mathematics::Vector3Int anchorSector = Engine::Renderer::CameraRenderOriginSector(*chosenCam);

    float32 baseCellSize = 1.0f;
    const SurfaceHeightQuery ground = ResolveReachablePlanarQuery(world, eyePos, baseCellSize);
    if (!ground.IsValid())
    {
        Clear();
        return;
    }

    auto* device = renderServices->GetDevice();
    auto* sceneAS = renderServices->EnsureSceneAccelerationStructureService();
    if (!device || !sceneAS)
    {
        Clear();
        return;
    }

    auto& rings = renderServices->EnsureFeature<Engine::Renderer::GITerrainBlasRings>();
    if (!rings.IsInitialized() && !rings.Initialize(device, sceneAS))
    {
        Clear();
        return;
    }

    bool invalidateAllTiles = false;
    m_DirtyRects.clear();
    const TerrainKey key{ground.WholeMapIdentity(), ground.Edits().Source,
                         ground.FootprintOriginX(), ground.FootprintOriginZ(),
                         ground.FootprintSizeX(),   ground.FootprintSizeZ(),
                         ground.OriginY(),          ground.HeightScale()};
    if (!m_HasKey || !(key == m_Key) || m_PublishedRings != &rings)
    {
        invalidateAllTiles = true;
        m_Key = key;
        m_HasKey = true;
        m_EditCursor.Reset(ground);
    }
    else
    {
        m_EditCursor.CollectEdits(ground, m_DirtyRects);
        const bool pageHistoryOk = ground.CollectPageChanges(m_PageStamp, m_DirtyRects);
        if (!pageHistoryOk)
        {
            invalidateAllTiles = true;
            m_DirtyRects.clear();
        }
    }
    m_PageStamp = ground.PageStamp();
    m_PublishedWorld = &world;
    m_PublishedEyePos = eyePos;
    m_Query = ground;
    m_PublishedRings = &rings;
    m_RingsAlive = rings.AliveToken();

    constexpr size_t kInlineDirtyRectCapacity = 64u;
    std::array<Engine::Renderer::GITerrainWorldRect, kInlineDirtyRectCapacity> inlineDirtyRects{};
    std::vector<Engine::Renderer::GITerrainWorldRect> overflowDirtyRects;
    std::span<const Engine::Renderer::GITerrainWorldRect> dirtyWorldRects{};
    if (!invalidateAllTiles && !m_DirtyRects.empty())
    {
        auto convertRect = [](const Mathematics::Rect& rect) -> Engine::Renderer::GITerrainWorldRect
        {
            return Engine::Renderer::GITerrainWorldRect{
                static_cast<double>(rect.X),
                static_cast<double>(rect.Y),
                static_cast<double>(rect.X) + static_cast<double>(rect.Width),
                static_cast<double>(rect.Y) + static_cast<double>(rect.Height),
            };
        };
        if (m_DirtyRects.size() <= kInlineDirtyRectCapacity)
        {
            for (size_t i = 0u; i < m_DirtyRects.size(); ++i)
                inlineDirtyRects[i] = convertRect(m_DirtyRects[i]);
            dirtyWorldRects = std::span<const Engine::Renderer::GITerrainWorldRect>(
                inlineDirtyRects.data(), m_DirtyRects.size());
        }
        else
        {
            overflowDirtyRects.reserve(m_DirtyRects.size());
            for (const Mathematics::Rect& rect : m_DirtyRects)
                overflowDirtyRects.push_back(convertRect(rect));
            dirtyWorldRects = overflowDirtyRects;
        }
    }

    Engine::Renderer::GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = eyePos;
    desc.AnchorSector = anchorSector;
    desc.FootprintBounds.MinX = ground.FootprintOriginX();
    desc.FootprintBounds.MinZ = ground.FootprintOriginZ();
    desc.FootprintBounds.MaxX = ground.FootprintOriginX() + static_cast<double>(ground.FootprintSizeX());
    desc.FootprintBounds.MaxZ = ground.FootprintOriginZ() + static_cast<double>(ground.FootprintSizeZ());
    desc.FootprintBounds.Valid = true;
    desc.BaseCellSizeMeters = baseCellSize;
    desc.MaxBuildsPerFrame = Engine::Renderer::GITerrainBlasRings::kMaxStagingSlots;
    desc.PrepareSample = &PrepareSampleCallback;
    desc.SampleHeight = &SampleHeightCallback;
    desc.SampleUserData = this;
    desc.InvalidateAllTiles = invalidateAllTiles;
    desc.DirtyWorldRects = dirtyWorldRects;
    rings.PublishTerrainSource(desc, this, isGameView);
}

}  // namespace GameEngine::TerrainECS
