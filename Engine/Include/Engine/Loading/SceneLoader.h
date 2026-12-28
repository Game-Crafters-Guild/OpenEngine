#pragma once

#include "Engine/Loading/SceneLoadOperation.h"
#include "Engine/Loading/SceneLoadRequest.h"
#include "SceneLoadTracker/SceneLoadTracker.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace GameEngine
{
namespace ECS
{
class World;
}
class EngineCore;
struct PlacedScene;
struct SceneLoaderTestAccess;

/// Loads a scene into the engine's primary world: the one way to replace the scene that a game
/// shows or to add a scene to it (docs/scripting/scene-loader.mdx). It reads the scene on a worker
/// and instantiates it on the main thread. A Single load clears the world when the scene can be placed.
/// When the tracker is ready to show, the load raises Ready and reveals as its SceneRevealPolicy says (a
/// PauseWorldDrawing load first resumes the world and counts ready frames). The reveal starts the autoplay
/// Animators of the load, then raises Revealed. EngineCore::GetSceneLoader() returns it. Main thread.
class SceneLoader
{
  public:
    /// The tracker-ready frames in a row that a PauseWorldDrawing load waits for after it resumes the
    /// world. A miss starts the count again. Three cover a feature that asks for its next pipeline up
    /// to two frames after its last one was built.
    static constexpr int kReadyFramesAfterResume = 3;
    /// The seconds a PauseWorldDrawing load waits for ready after the resume while no held work moves
    /// (SceneLoadTracker::LoadStatus::WorkMoves). Then the load logs an Error with the work that holds it
    /// and becomes ready. While builds finish, the load waits on.
    static constexpr double kMaxSecondsWithoutProgressAfterResume = 10.0;
    /// The seconds a PauseWorldDrawing load keeps the world hidden after the resume, also while held work
    /// moves: six no-progress limits. Then the load logs the same Error and becomes ready. Past a minute
    /// behind a cover, a player takes the load for a hang.
    static constexpr double kMaxSecondsHiddenAfterResume = 60.0;

    explicit SceneLoader(SceneLoadTracker& tracker);
    ~SceneLoader();
    SceneLoader(const SceneLoader&) = delete;
    SceneLoader& operator=(const SceneLoader&) = delete;

    /// Replaces the primary world's scene with request.Scene, or adds it to the world for
    /// SceneLoadMode::Additive. The load starts at a frame boundary, never inside a system: a Single load at the
    /// next one, an Additive load when each load that was requested before it has ended. A newer Single load
    /// cancels this one, also while it waits. An Additive load is for the scene that is in the world at the call: the
    /// clear of a Single load cancels each one that was requested before the clear.
    SceneLoadOperation Load(SceneLoadRequest request);
    /// True while a load of either mode is queued or in progress, also while it waits for Reveal().
    bool IsLoading() const;
    /// True while a Single load is queued or in progress, also while it waits for Reveal(). False
    /// for an Additive load. A game that pauses its match while the shown scene is replaced reads it.
    bool IsReplacingScene() const;
    /// Cancels every load, queued or in progress: each raises Cancelled, and the loader shows the world.
    /// From a load's own handler the load ends at once; from a component hook in the clear or the instantiate, it ends
    /// when that work returns. A host calls it when the session that requested the loads ends.
    /// A scene already placed stays in the world. Its autoplay Animators start in the next frame in which no Single
    /// load is queued or in progress.
    void CancelAll();

  private:
    // EngineCore calls Tick and Shutdown. Tests step a loader through SceneLoaderTestAccess.
    friend class EngineCore;
    friend struct SceneLoaderTestAccess;

    // The main-thread work one frame may do while a load runs. A wait for the GPU is not work.
    static constexpr std::chrono::microseconds kFrameBound{33000};

    // Once per frame at the frame boundary, after the tracker's Tick. `gpuWait` is the time the last
    // frame's main thread waited for the GPU to free a frame slot and give the next swapchain image.
    void Tick(std::chrono::steady_clock::time_point now, std::chrono::microseconds gpuWait);
    // At shutdown: drops every load without an event and waits for every read in flight,
    // the cancelled loads' included.
    void Shutdown();
    static bool IsReadInFlight(const SceneLoadState& state);
    // Starts the next load of the queue. The newest Single load starts at once: it replaces the current load and
    // each load queued before it. An Additive load waits until no load is current.
    void StartQueued(std::chrono::steady_clock::time_point now);
    void Begin(const std::shared_ptr<SceneLoadState>& state, std::chrono::steady_clock::time_point now);
    // Every end of the current load comes here, whatever ends it: shows the world that the load paused or
    // hid, then returns the load, or null with no current load. A newer load that starts in the same tick
    // can pause the world again, and no frame draws it between the two.
    std::shared_ptr<SceneLoadState> EndCurrent();
    void Advance(std::chrono::steady_clock::time_point now);
    void StartRead(const std::shared_ptr<SceneLoadState>& state);
    void Instantiate();
    // Cancels the current load, if any, then `queued`. Each raises Cancelled.
    void CancelCurrentAnd(std::vector<std::shared_ptr<SceneLoadState>> queued);
    // Pauses the primary world in the views that follow its active camera, whichever camera is active,
    // until HideWorldUntilRevealed or ShowWorld. The cameras keep their own WorldDrawingPaused, which
    // belongs to the scene and the game. Does nothing while the engine has no primary world.
    void PauseWorldDrawing();
    // Resumes the paused world hidden: those views draw the world, the player sees the clear colour with
    // the UI over it until ShowWorld.
    void HideWorldUntilRevealed();
    // Ends the pause or the hiding: the views draw the world as its active camera says.
    void ShowWorld();
    // A PauseWorldDrawing load: counts the tracker-ready frames in a row after the resume. After
    // kMaxSecondsWithoutProgressAfterResume without a work move, or after kMaxSecondsHiddenAfterResume, it
    // logs the work that holds the load and makes the load ready.
    void CountReadyFramesAfterResume(std::chrono::steady_clock::time_point now);
    // Once per frame for the current load: its estimate and its bar. `sceneInWorld`: the tracker's snapshot
    // knows the work of the scene's entities.
    void UpdateProgress(std::chrono::steady_clock::time_point now, bool sceneInWorld);
    // Once per frame for a current load that is ready, after its bar is 1: raises Ready in the
    // first such frame, then reveals the load at AtReady or after SceneLoadOperation::Reveal().
    void UpdateReveal();
    void Reveal();
    void Fail(std::string_view reason);
    // `cause` names what cancelled the load, for the log. It touches no world: a component hook that calls CancelAll()
    // runs under the world's lock.
    void Cancel(const std::shared_ptr<SceneLoadState>& state, std::string_view cause);
    // After the instantiate of the Single load of `scene`: cancels the queued Additive loads that were requested for
    // contents that `world` no longer holds. A load that failed before its clear cancels none.
    void CancelLoadsForClearedContents(const ECS::World& world, const std::filesystem::path& scene);
    // A cancelled load gets no reveal. Leaves the Animators of a scene that is still in the world a pending start.
    // They wait while a Single load runs: its clear takes them away, and an end before the clear leaves them.
    void StartAnimatorsOfCancelledLoads();
    // The resolve slice widens only while IsReplacingScene(): an Additive load runs while the game
    // plays and draws the world.
    void UpdateBudget(std::chrono::steady_clock::time_point now, std::chrono::microseconds tickWork,
                      std::chrono::microseconds gpuWait);

    SceneLoadTracker& m_Tracker;
    SceneLoadTracker::Category m_ReadCategory;
    SceneLoadTracker::Category m_InstantiateCategory;
    std::shared_ptr<SceneLoadState> m_Current;
    std::vector<std::shared_ptr<SceneLoadState>> m_Queued; // in call order: the loads that wait to start
    std::vector<std::shared_ptr<SceneLoadState>> m_Draining; // cancelled, their read still in flight
    std::vector<std::shared_ptr<PlacedScene>> m_CancelledInWorld; // for StartAnimatorsOfCancelledLoads
    // The world that the current load pauses or hides. EndCurrent shows it.
    std::optional<std::uint64_t> m_HeldWorld;
    // True while the loader clears the world or instantiates the scene: component hooks run then.
    bool m_InWorldWork = false;
    // Set by a CancelAll() during that work, with the loads that were queued at the call. Instantiate
    // applies it when the work returns.
    std::optional<std::vector<std::shared_ptr<SceneLoadState>>> m_CancelAllAfterWorldWork;
    // That note when a throw ended the work. The next Tick applies it, and a CancelAll() takes its loads.
    std::optional<std::vector<std::shared_ptr<SceneLoadState>>> m_CancelAllAtNextTick;
    std::chrono::steady_clock::time_point m_LastTick{};
    std::chrono::microseconds m_LastTickWork{0};
    bool m_BudgetActive = false;
};
} // namespace GameEngine
