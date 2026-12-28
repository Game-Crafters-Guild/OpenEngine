#pragma once

#include "ECS/ECS.h"
#include "Spline/SplineData.h"
#include "Spline/SplineTypes.h"
#include "GenerationalVector/GenerationalVector.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <shared_mutex>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::SplineECS
{

using SplineHandle = GenerationalVector::Handle;

// The entity whose SplineComponent names a spline, and its world. The end of its component frees the points.
struct SplineOwner
{
    uint64 WorldId = 0;
    ECS::EntityHandle Entity;

    bool operator==(const SplineOwner&) const = default;
};

// Singleton service owning all spline data. Follows the TerrainService pattern
// but uses GenerationalVector for slot management. The shared_mutex orders the
// service's own calls against each other; it does not protect spline data read
// through a pointer GetSplineData returned (see there).
class SplineService
{
public:
    static void Initialize();
    static void Shutdown();
    static SplineService& Get();
    static SplineService* TryGet();
    static bool IsInitialized();

    /// Ties the points of a spline to the component that names them: the first set of the component in `world` makes
    /// its entity the owner, and the end of the component (also with its entity or with the world) frees the points. Of
    /// two components with one handle only the owner frees. World::Create with the component as an argument runs no
    /// hook, so add the component with AddComponentImmediate or Entity::Set. Bytes of the component that come back
    /// after its end (a snapshot, or a remove and an add in one frame) name no points, except in the world of
    /// KeepReleasedSplinesOf.
    static void RegisterWorldHooks(ECS::World& world);

    // Create a new empty spline and return its handle.
    SplineHandle CreateSpline(Spline::SplineType type = Spline::SplineType::CatmullRom,
                               bool closed = false);

    // Frees the points at once, also when an entity owns them. A stale handle does nothing.
    void DestroySpline(SplineHandle handle);

    // Makes `owner` the owner of a spline that has none. The hook of RegisterWorldHooks calls it for each component
    // that is set in its world. A copy of the component's bytes names the spline and does not own it.
    void Claim(SplineHandle handle, const SplineOwner& owner);

    // Frees the points when `owner` owns the spline; else does nothing.
    void Release(SplineHandle handle, const SplineOwner& owner);

    // From this call on, Release keeps the points of the world `worldId` (World::GetWorldId) until the service ends, and
    // the entity that gets the handle back owns them again. For a program that can bring back the bytes of a component
    // of that world, as undo and Play do. One world at a time.
    void KeepReleasedSplinesOf(uint64 worldId);

    // Access spline data. Returns nullptr if handle is invalid/stale.
    // The lookup takes a shared lock, but the returned pointer outlives it. Any
    // CreateSpline can grow the slot storage, which relocates every spline and
    // invalidates every pointer; DestroySpline, the end of the owner's
    // component or RebuildCache on the SAME handle frees or rewrites the data
    // it points to. Changes to other handles leave it valid. A system reading
    // it on a job worker must declare a schedule dependency on
    // SplineExtraction, which creates and rebuilds splines each frame.
    Spline::SplineData* GetSplineData(SplineHandle handle);
    const Spline::SplineData* GetSplineData(SplineHandle handle) const;

    // Check if a handle is still valid.
    bool IsValid(SplineHandle handle) const;

    // Rebuild arc-length LUT, segment AABBs, and auto-tangents for a spline.
    // Takes an exclusive lock. SplineExtraction calls it on a job worker for
    // splines marked Dirty; editor code calls it after changing control points.
    void RebuildCache(SplineHandle handle);

    uint32 GetActiveSplineCount() const;

    // Monotonic counter of spline geometry changes: bumped by CreateSpline, by
    // each spline that is freed, and by every RebuildCache — i.e. only when a
    // cache was really rebuilt, never on a mere visit. Control-point edits
    // mutate SplineData and stamp no ECS column, so consumers that gate their
    // work on ECS change filters (TerrainModifierSystem) poll this epoch to
    // notice them. Read it AFTER SplineExtractionSystem has run for the frame
    // — the schedule declares that edge — so a same-frame edit is not seen a
    // frame late.
    uint64 GetEditEpoch() const { return m_EditEpoch.load(std::memory_order_relaxed); }

private:
    struct StoredSpline
    {
        Spline::SplineData Data;
        SplineOwner Owner;
    };

    // The caller holds m_Mutex exclusively, and `handle` is valid.
    void DestroyLocked(SplineHandle handle);

    GenerationalVector::GenerationalVector<StoredSpline> m_Splines;
    uint64 m_KeptWorldId = 0; // 0 names no world
    mutable std::shared_mutex m_Mutex;
    std::atomic<uint64> m_EditEpoch{0};

    static std::unique_ptr<SplineService> s_Instance;
};

/// Gives `copy`, an entity whose Spline component was copied byte by byte, a spline of its own with the points of the
/// one that the component names. Does nothing when the component names no live spline. Main thread only.
void GiveCopyItsOwnSpline(ECS::World& world, ECS::EntityHandle copy);

} // namespace GameEngine::SplineECS
