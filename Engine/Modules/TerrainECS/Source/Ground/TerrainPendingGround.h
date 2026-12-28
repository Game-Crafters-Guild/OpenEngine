#pragma once

#include "PhysicsECS/PendingGround.h"

#include "ECS/Entity.h"
#include "PageStreaming/PageAddress.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <compare>
#include <cstddef>
#include <optional>
#include <string_view>
#include <vector>

namespace GameEngine::Components
{
struct Terrain;
struct WorldTransform;
} // namespace GameEngine::Components

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::TerrainECS
{

struct PlanetCpuView;
class SurfaceHeightQuery;

/// What the ground of a page waits for.
enum class GroundWaitCause : uint8
{
    Heights, ///< the terrain's heightmap decodes or its height store cooks
    Page,    ///< the page's read
    Body,    ///< the collider's shape, or the body made from it
};

/// Where the ground of a page stands that has no collider yet.
struct GroundWait
{
    GroundWaitCause Cause = GroundWaitCause::Page;
    /// A job or a read runs or is queued for it. When none is, the wait ends after some seconds. A page whose last read
    /// failed has none, although its stream tries it again.
    bool IsUnderWay = false;
    /// It has no heights, or its shape does not build.
    bool HasFailed = false;
};

/// Collects the ground of one world that the terrain asks for and that has no collider yet, and gives it to the physics
/// (PhysicsECS::SetPendingGround). A wait ends with its cause: the terrain asks for the page no more, or its heights or
/// its collider have failed. Only a wait with nothing under way ends by time.
class TerrainPendingGround
{
public:
    /// Starts the list of this frame. `frameSeconds` is the time since the last one.
    void Begin(const ECS::World& world, float32 frameSeconds);

    /// The whole footprint of a planar terrain that has no height yet.
    void AddFootprint(ECS::EntityHandle terrain, const Components::Terrain& component,
                      const Components::WorldTransform& transform, const GroundWait& wait);
    /// Whether AddFootprint named `terrain` in the last frame.
    bool WaitedForHeights(ECS::EntityHandle terrain) const;
    /// Level-0 page `page` of the paged planar terrain `terrain`.
    void AddPage(ECS::EntityHandle terrain, const SurfaceHeightQuery& query,
                 const PageStreaming::PageAddress& page, const GroundWait& wait);
    /// Body page `page` of the streamed planet `planet`, whose heights `query` reads.
    void AddPlanetPage(ECS::EntityHandle planet, const PlanetCpuView& view,
                       const SurfaceHeightQuery& query, const PageStreaming::PageAddress& page, const GroundWait& wait);

    /// Gives the list to the physics and forgets the waits that this frame did not name.
    void Publish(ECS::World& world);

    /// Registers the "terrain.ground" gate on `tracker`: a scene is not ready to show while a character waits for its
    /// ground.
    void ReportLoadingWork(SceneLoadTracker& tracker);
    bool ReportsLoadingWork() const { return m_LoadGate.has_value(); }

private:
    struct WaitKey
    {
        uint64 Terrain = 0u;
        uint64 Page = 0u;

        auto operator<=>(const WaitKey&) const = default;
    };

    struct WaitTime
    {
        float32 Seconds = 0.0f;
        float32 IdleSeconds = 0.0f; ///< the part of it with nothing under way
        uint64 LastFrame = 0u;
        bool IsReportedSlow = false;
        bool HasEnded = false;
    };

    /// The waits that came to one state within kCollectSeconds, for one line in the log: how many, and the first of
    /// them. The pages under one character come to it in different frames.
    struct WaitReport
    {
        uint32 Places = 0u;
        ECS::EntityHandle Terrain;
        GroundWaitCause Cause = GroundWaitCause::Page;
        bool HasFailed = false;
        float32 Seconds = 0.0f; ///< since the first of them

        void Add(ECS::EntityHandle terrain, const GroundWait& wait);
        /// Counts a frame. True when the line is due: write it, and start again.
        bool IsDueAfter(float32 frameSeconds);
    };

    static WaitKey KeyOf(ECS::EntityHandle terrain, const PageStreaming::PageAddress& page);
    // Counts this frame for the wait, and adds it once to a report when it is long or ends. False when it has ended.
    bool KeepsWaiting(ECS::EntityHandle terrain, const WaitKey& key, const GroundWait& wait);
    void LogDueReports(const ECS::World& world);
    // The characters that fall towards an area of this frame.
    std::size_t CountWaitingCharacters(ECS::World& world) const;
    SceneLoadTracker::GateReport TakeLoadReport();

    std::vector<PhysicsECS::PendingGroundArea> m_Areas;
    FlatMap<WaitKey, WaitTime> m_Waits;
    WaitReport m_Slow;
    WaitReport m_Ended;
    uint64 m_WorldId = 0u;
    uint64 m_WorldReset = 0u;
    uint64 m_Frame = 0u;
    float32 m_FrameSeconds = 0.0f;
    // Of the last Publish that no gate read took yet. A world whose systems run no more holds no load.
    std::size_t m_WaitingCharacters = 0u;
    // Last: the gate reads the members above, so it goes first.
    SceneLoadTracker::Category m_LoadCategory;
    std::optional<SceneLoadTracker::Gate> m_LoadGate;
};

} // namespace GameEngine::TerrainECS
