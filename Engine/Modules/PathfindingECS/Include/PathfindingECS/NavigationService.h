#pragma once
#include "ECS/ECS.h"
#include "Mathematics/WorldPosition.h"
#include "Pathfinding/NavigationWorld.h"
#include "PathfindingECS/NavigationDirtyBox.h"
#include "Types/Color.h"
#include <memory>
#include <mutex>
#include <vector>

namespace GameEngine::PathfindingECS
{

/// The navigation debug drawing of one frame. The line points are exact world positions. The triangle
/// points are the Pathfinding debug mesh's 32-bit world values, widened. The editor's debug gizmo
/// narrows each point into the view's frame.
struct NavDebugData
{
    struct Line
    {
        Mathematics::WorldPosition From;
        Mathematics::WorldPosition To;
        Color DrawColor;
    };
    struct Triangle
    {
        Mathematics::WorldPosition A;
        Mathematics::WorldPosition B;
        Mathematics::WorldPosition C;
        Color DrawColor;
    };

    // Cached: regenerated only when grid topology changes
    std::vector<Line> CachedLines;
    std::vector<Triangle> CachedTriangles;

    // Dynamic: regenerated every frame (paths, agents, reservations)
    std::vector<Line> DynamicLines;

    // Combined output for renderer (merged from cached + dynamic each frame)
    std::vector<Line> Lines;
    std::vector<Triangle> Triangles;

    void Clear()
    {
        DynamicLines.clear();
        Lines.clear();
        Triangles.clear();
    }

    void ClearCached()
    {
        CachedLines.clear();
        CachedTriangles.clear();
    }

    void Finalize()
    {
        Lines.clear();
        Lines.reserve(CachedLines.size() + DynamicLines.size());
        Lines.insert(Lines.end(), CachedLines.begin(), CachedLines.end());
        Lines.insert(Lines.end(), DynamicLines.begin(), DynamicLines.end());
        Triangles = CachedTriangles;
    }
};

// Instance class that owns the navigation world and debug data.
class NavigationServiceInstance
{
public:
    NavigationServiceInstance();
    ~NavigationServiceInstance();

    Pathfinding::NavigationWorld& GetWorld();
    Pathfinding::NavigationWorld* TryGetWorld();
    NavDebugData& GetDebugData();

private:
    std::unique_ptr<Pathfinding::NavigationWorld> m_World;
    NavDebugData m_DebugData;
};

// Static singleton API (delegates to a global NavigationServiceInstance).
class NavigationService
{
public:
    static void Initialize();
    static void Shutdown();
    static Pathfinding::NavigationWorld& Get();
    static Pathfinding::NavigationWorld* TryGet();
    static bool IsInitialized();
    static uint64 GetGeneration();
    static NavDebugData& GetDebugData();

    // The boxes Navigation::MarkDirty queued, by the world they name, until NavigationSurfaceSystem
    // takes its world's. Main thread only. Does nothing before Initialize.
    static void QueueDirtyBox(uint64 worldId, const NavigationDirtyBox& box);
    // Moves every box queued for `worldId` into `out`.
    static void TakeDirtyBoxes(uint64 worldId, std::vector<NavigationDirtyBox>& out);

private:
    static std::unique_ptr<NavigationServiceInstance> s_Instance;
    static uint64 s_Generation;
    static std::mutex s_Mutex;
};

} // namespace GameEngine::PathfindingECS
