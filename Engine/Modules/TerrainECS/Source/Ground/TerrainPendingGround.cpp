#include "Ground/TerrainPendingGround.h"

#include "TerrainECS/Planet/PlanetChart.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainCorner.h"
#include "TerrainECS/TerrainPages.h"

#include "Components/Name.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "PageStreaming/CpuPage/CpuPageDirectory.h"
#include "PhysicsECS/Components/CharacterController.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace GameEngine::TerrainECS
{
namespace
{

// A frame counts for at most this much, so one long frame does not end a wait.
constexpr float32 kLongestFrameSeconds = 0.1f;
constexpr float32 kReportAfterSeconds = 5.0f;
constexpr float32 kIdleLimitSeconds = 10.0f;
constexpr float32 kCollectSeconds = 1.0f;

// A planar terrain has no ground far under its lowest height, but what is there waits too: to fall costs more.
constexpr float32 kPlanarDepthMeters = 1.0e6f;

// The least distance over the coarse ground at which the hold begins.
constexpr float32 kLeastMarginMeters = 10.0f;
// The finest ground can be higher than the coarse one between two coarse samples: a margin of so many of them.
constexpr float32 kMarginInCoarseSamples = 2.0f;
// The coarse heights read on each side of a page.
constexpr uint32 kProbesPerAxis = 5u;

// The page key of a whole footprint; no page has it.
constexpr PageStreaming::PageAddress kFootprintPage{0u, 0xffu, 0u, 0u};

const char* WaitText(GroundWaitCause cause)
{
    switch (cause)
    {
    case GroundWaitCause::Heights:
        return "the decode or the cook of its heights";
    case GroundWaitCause::Page:
        return "the read of its height page";
    case GroundWaitCause::Body:
        return "the build of its collider";
    }
    return "";
}

std::string_view TerrainNameOf(const ECS::World& world, ECS::EntityHandle terrain)
{
    const auto* name = world.GetComponent<Components::Name>(terrain);
    return name != nullptr ? name->View() : std::string_view{"(no name)"};
}

// The highest ground over a grid of points, with the margin over it. `pointAt` gives the point at two shares of the
// page, each from 0 to 1. `fallback` is the answer when a point has no height at all.
template <class PointAt>
float32 HighestGround(const SurfaceHeightQuery& query, float32 finestSpacing, float32 fallback, const PointAt& pointAt)
{
    float32 highest = std::numeric_limits<float32>::lowest();
    uint32 coarsest = 0u;
    for (uint32 z = 0u; z < kProbesPerAxis; ++z)
    {
        for (uint32 x = 0u; x < kProbesPerAxis; ++x)
        {
            constexpr float64 kStep = 1.0 / (kProbesPerAxis - 1u);
            SurfaceHeightSample sample;
            if (!query.SampleHeight(pointAt(x * kStep, z * kStep), SurfaceHeightPolicy::AcceptCoarse, sample))
                return fallback + kLeastMarginMeters;
            highest = std::max(highest, sample.Height);
            coarsest = std::max(coarsest, sample.Level);
        }
    }
    const float32 coarseSpacing = finestSpacing * static_cast<float32>(1u << coarsest);
    return highest + std::max(kLeastMarginMeters, kMarginInCoarseSamples * coarseSpacing);
}

} // namespace

TerrainPendingGround::WaitKey TerrainPendingGround::KeyOf(ECS::EntityHandle terrain,
                                                          const PageStreaming::PageAddress& page)
{
    return WaitKey{terrain.Bits(), PageStreaming::CpuPageDirectory::Key(page)};
}

void TerrainPendingGround::Begin(const ECS::World& world, float32 frameSeconds)
{
    if (m_WorldId != world.GetWorldId() || m_WorldReset != world.GetLifecycleResetGeneration())
    {
        m_Waits.Clear();
        m_Slow = {};
        m_Ended = {};
        m_WorldId = world.GetWorldId();
        m_WorldReset = world.GetLifecycleResetGeneration();
    }
    m_Areas.clear();
    m_FrameSeconds = std::clamp(frameSeconds, 0.0f, kLongestFrameSeconds);
    ++m_Frame;
}

void TerrainPendingGround::WaitReport::Add(ECS::EntityHandle terrain, const GroundWait& wait)
{
    if (Places++ != 0u)
        return;
    Terrain = terrain;
    Cause = wait.Cause;
    HasFailed = wait.HasFailed;
}

bool TerrainPendingGround::WaitReport::IsDueAfter(float32 frameSeconds)
{
    if (Places == 0u)
        return false;
    Seconds += frameSeconds;
    return Seconds >= kCollectSeconds;
}

bool TerrainPendingGround::KeepsWaiting(ECS::EntityHandle terrain, const WaitKey& key, const GroundWait& wait)
{
    WaitTime& time = m_Waits.GetOrInsert(key);
    time.LastFrame = m_Frame;
    if (time.HasEnded)
        return false;
    time.Seconds += m_FrameSeconds;
    time.IdleSeconds = wait.IsUnderWay ? 0.0f : time.IdleSeconds + m_FrameSeconds;
    if (wait.HasFailed || time.IdleSeconds >= kIdleLimitSeconds)
    {
        time.HasEnded = true;
        m_Ended.Add(terrain, wait);
        return false;
    }
    if (time.Seconds >= kReportAfterSeconds && !std::exchange(time.IsReportedSlow, true))
        m_Slow.Add(terrain, wait);
    return true;
}

void TerrainPendingGround::LogDueReports(const ECS::World& world)
{
    if (m_Slow.IsDueAfter(m_FrameSeconds))
    {
        Logger::Log::Warning("Terrain: the ground at {} place(s) is not built after {} s. The first, in '{}', waits for "
                             "{}. A character or a body there keeps its place until then.",
                             m_Slow.Places, kReportAfterSeconds, TerrainNameOf(world, m_Slow.Terrain),
                             WaitText(m_Slow.Cause));
        m_Slow = {};
    }
    if (m_Ended.IsDueAfter(m_FrameSeconds))
    {
        Logger::Log::Warning("Terrain: the ground at {} place(s) gets no collider. The first, in '{}': {} {}. A "
                             "character or a body there falls. Look for an earlier error in the log.",
                             m_Ended.Places, TerrainNameOf(world, m_Ended.Terrain), WaitText(m_Ended.Cause),
                             m_Ended.HasFailed ? "failed" : "gave no result");
        m_Ended = {};
    }
}

bool TerrainPendingGround::WaitedForHeights(ECS::EntityHandle terrain) const
{
    return m_Waits.Contains(KeyOf(terrain, kFootprintPage));
}

void TerrainPendingGround::AddFootprint(ECS::EntityHandle terrain,
                                        const Components::Terrain& component,
                                        const Components::WorldTransform& transform, const GroundWait& wait)
{
    if (!KeepsWaiting(terrain, KeyOf(terrain, kFootprintPage), wait))
        return;
    PhysicsECS::PendingGroundArea& area = m_Areas.emplace_back();
    area.Top = transform.GetPosition() + area.Up * (std::max(component.HeightScale, 0.0f) + kLeastMarginMeters);
    area.HalfSizeX = 0.5f * component.SizeX;
    area.HalfSizeZ = 0.5f * component.SizeZ;
    area.Depth = kPlanarDepthMeters;
}

void TerrainPendingGround::AddPage(ECS::EntityHandle terrain, const SurfaceHeightQuery& query,
                                   const PageStreaming::PageAddress& page, const GroundWait& wait)
{
    constexpr float64 kOwned = static_cast<float64>(PageStreaming::kPageOwnedSamples);
    const float64 pageSizeX = kOwned * query.LatticeSpacingX();
    const float64 pageSizeZ = kOwned * query.LatticeSpacingZ();
    const float64 offsetX = page.X * pageSizeX;
    const float64 offsetZ = page.Z * pageSizeZ;
    // The last page of a side ends with the footprint, and one that begins there owns no cell and gets no collider.
    const float64 sizeX = std::min(pageSizeX, query.FootprintSizeX() - offsetX);
    const float64 sizeZ = std::min(pageSizeZ, query.FootprintSizeZ() - offsetZ);
    if (sizeX < 0.5 * query.LatticeSpacingX() || sizeZ < 0.5 * query.LatticeSpacingZ() ||
        !KeepsWaiting(terrain, KeyOf(terrain, page), wait))
        return;

    const float64 originX = query.FootprintOriginX() + offsetX;
    const float64 originZ = query.FootprintOriginZ() + offsetZ;
    float32 low = 0.0f;
    float32 high = 0.0f;
    query.HeightRange(low, high);
    const float32 top = HighestGround(
        query, std::max(query.LatticeSpacingX(), query.LatticeSpacingZ()), high,
        [originX, originZ, sizeX, sizeZ](float64 shareX, float64 shareZ)
        { return Mathematics::WorldPosition{originX + shareX * sizeX, 0.0, originZ + shareZ * sizeZ}; });

    PhysicsECS::PendingGroundArea& area = m_Areas.emplace_back();
    area.Top = Mathematics::WorldPosition{originX + 0.5 * sizeX, top, originZ + 0.5 * sizeZ};
    area.HalfSizeX = static_cast<float32>(0.5 * sizeX);
    area.HalfSizeZ = static_cast<float32>(0.5 * sizeZ);
    area.Depth = kPlanarDepthMeters;
}

void TerrainPendingGround::AddPlanetPage(ECS::EntityHandle planet, const PlanetCpuView& view,
                                         const SurfaceHeightQuery& query, const PageStreaming::PageAddress& page,
                                         const GroundWait& wait)
{
    if (!query.IsSpherical() || !KeepsWaiting(planet, KeyOf(planet, page), wait))
        return;
    const PlanetChart chart = MakePlanetChartOfPage(view.Layout, view.ReferenceRadius, page.Face, page.X, page.Z);
    const PlanetPageBodyRect rect = PlanetPageBodyRectOf(view.Layout, view.ReferenceRadius, chart, page.X, page.Z);
    const Mathematics::WorldPosition corner =
        query.Sphere().Center +
        (chart.Up * view.ReferenceRadius + chart.TangentX * rect.MinX + chart.TangentZ * rect.MinZ);
    // A height along the ray from the center is never less than the height over the chart's plane that it gives.
    const float32 top = HighestGround(
        query, static_cast<float32>(std::max(rect.SizeX, rect.SizeZ)) / PageStreaming::kPageOwnedSamples, 0.0f,
        [&corner, &chart, &rect](float64 shareX, float64 shareZ)
        { return corner + (chart.TangentX * (shareX * rect.SizeX) + chart.TangentZ * (shareZ * rect.SizeZ)); });

    PhysicsECS::PendingGroundArea& area = m_Areas.emplace_back();
    area.Up = static_cast<Mathematics::Vector3>(chart.Up);
    area.AxisX = static_cast<Mathematics::Vector3>(chart.TangentX);
    area.AxisZ = static_cast<Mathematics::Vector3>(chart.TangentZ);
    area.HalfSizeX = static_cast<float32>(0.5 * rect.SizeX);
    area.HalfSizeZ = static_cast<float32>(0.5 * rect.SizeZ);
    area.Top = corner + (chart.TangentX * (0.5 * rect.SizeX) + chart.TangentZ * (0.5 * rect.SizeZ) + chart.Up * top);
    // To the center, so the far side of the planet is not in the area.
    area.Depth = static_cast<float32>(view.ReferenceRadius) + top;
}

void TerrainPendingGround::Publish(ECS::World& world)
{
    PhysicsECS::SetPendingGround(world, m_Areas);
    m_WaitingCharacters = CountWaitingCharacters(world);
    LogDueReports(world);
    if (!m_Waits.Empty())
        m_Waits.EraseIf([frame = m_Frame](const WaitKey&, const WaitTime& time) { return time.LastFrame != frame; });
}

std::size_t TerrainPendingGround::CountWaitingCharacters(ECS::World& world) const
{
    if (m_Areas.empty())
        return 0u;
    std::size_t count = 0u;
    world.Query<ECS::Read<Components::CharacterController>, ECS::Read<Components::WorldTransform>>().Each(
        [this, &count](const Components::CharacterController& controller, const Components::WorldTransform& transform)
        {
            // With no gravity it does not fall, so it needs no ground.
            if (controller.gravityScale != 0.0f &&
                std::ranges::any_of(m_Areas, [&transform](const PhysicsECS::PendingGroundArea& area)
                                    { return area.Contains(transform.GetPosition()); }))
                ++count;
        });
    return count;
}

void TerrainPendingGround::ReportLoadingWork(SceneLoadTracker& tracker)
{
    m_LoadCategory = tracker.RegisterCategory({.Id = "terrain.ground", .Label = "Preparing the ground"});
    m_LoadGate = m_LoadCategory.RegisterGate([this] { return TakeLoadReport(); });
}

SceneLoadTracker::GateReport TerrainPendingGround::TakeLoadReport()
{
    const std::size_t waiting = std::exchange(m_WaitingCharacters, 0u);
    if (waiting == 0u)
        return {};
    // A wait with no work under way leaves the list by itself (kIdleLimitSeconds), so each one here counts as running.
    return {.State = SceneLoadTracker::GateState::Waiting,
            .Reason = "characters wait for the ground under them",
            .Pending = waiting,
            .Running = waiting};
}

} // namespace GameEngine::TerrainECS
