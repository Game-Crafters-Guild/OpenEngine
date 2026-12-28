#pragma once

#include "ECS/Entity.h"
#include "Engine/Loading/SceneLoadRequest.h"
#include "Events/Event.h"
#include "JobSystem/TaskHandle.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/SceneIO.h"
#include "SceneLoadTracker/SceneLoadProgress.h"
#include "SceneLoadPauseReport.h"
#include "SceneLoadTracker/SceneLoadTracker.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace GameEngine
{
// What a world holds from one clear or restore to the next: each of them moves the generation. The default names no
// world.
struct WorldContents
{
    uint64_t WorldId = 0;
    uint64_t ResetGeneration = 0;

    bool operator==(const WorldContents&) const = default;
};

// A scene that a load placed whole. It stays in the world, also after a cancel, as long as the contents are the same.
// Of a cancelled load the loader keeps this alone: the request holds the game's code.
struct PlacedScene
{
    WorldContents In;
    // An Additive load: the entities with an Animator that the scene and OnInstantiated added, in the order of their
    // handles. A Single load has no list: its starts consider the whole world.
    std::optional<std::vector<ECS::EntityHandle>> AddedAnimators;
};

// The state that a SceneLoadOperation shares with the loader. Main thread, except the
// read job: it writes Read and ReadTicket, then sets ReadDone, and touches nothing else.
struct SceneLoadState
{
    enum class Step : uint8_t
    {
        Queued,
        WaitingForScan,
        Reading,
        WaitingForReady,
        // PauseWorldDrawing: the world draws again, and the load waits for ready frames in a row.
        WaitingForReadyFramesAfterResume,
        WaitingForReveal, // ready; SceneRevealPolicy::WhenGameReleases waits for Reveal()
        Revealed,
        Failed,
        Cancelled
    };

    SceneLoadRequest Request;
    // What the primary world held at the call of Load. An Additive load is for these contents and for no others.
    WorldContents RequestedFor;
    std::filesystem::path SceneFile; // absolute
    Step Current = Step::Queued;
    std::chrono::steady_clock::time_point Started{};

    // The read job holds the state, so the resolver and the options outlive it.
    std::unique_ptr<Scene::AssetManagerSceneResolver> Resolver;
    Scene::SceneReadOptions ReadOptions;
    // The loader empties Read.Document once the scene is instantiated, or once the load is
    // cancelled and its read has ended.
    Scene::SceneReadResult Read;
    SceneLoadTracker::WorkTicket ReadTicket;
    std::atomic<bool> ReadDone{false};
    JobSystem::TaskHandle ReadTask;
    // The bar from the frame the load starts, and what the operation's getters read. The loader updates them each
    // frame while the load is current. ReadyToShow stays true once the loader set it.
    SceneLoadProgress Progress{std::chrono::steady_clock::time_point{}};
    double SecondsRemaining = 0.0;
    bool ReadyToShow = false;
    // In WaitingForReadyFramesAfterResume: the tracker-ready frames in a row since the resume.
    int ReadyFramesInARow = 0;
    // In WaitingForReadyFramesAfterResume: the loader tick of the resume; the loader tick of the last tracker
    // work move that the loader saw (the resume before the first), and the tracker's WorkMoves at that tick.
    std::chrono::steady_clock::time_point Resumed{};
    std::chrono::steady_clock::time_point LastWorkMove{};
    uint64_t WorkMovesSeen = 0;
    // While PauseWorldDrawing holds the world paused for the content: the status lines and the resume summary.
    SceneLoadPauseReport PauseReport;
    // Set by SceneLoadOperation::Reveal(). The loader reads it only while the load is current.
    bool RevealRequested = false;
    // Null until the whole scene is in the world.
    std::shared_ptr<PlacedScene> Placed;

    Event<> Ready;
    Event<> Revealed;
    Event<> Cancelled;
    Event<std::string_view> Failed;
};
} // namespace GameEngine
