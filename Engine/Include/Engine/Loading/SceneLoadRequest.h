#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>

namespace GameEngine
{
class SceneLoadInstantiated;

/// What a load does with the entities that the primary world holds.
enum class SceneLoadMode : uint8_t
{
    /// Clears the world, then instantiates the scene: the scene replaces the one that the game shows.
    Single,
    /// Adds the scene's entities to the running world and keeps its entities and its clock.
    Additive
};

/// When a load that is ready to show raises Revealed.
enum class SceneRevealPolicy : uint8_t
{
    /// In the frame the load is ready.
    AtReady,
    /// When the game calls SceneLoadOperation::Reveal(), such as on a click to continue.
    WhenGameReleases
};

/// One scene load. An aggregate: Load({.Scene = "Scenes/Mission1.scene"}) is the common call.
struct SceneLoadRequest
{
    /// The .scene file, relative to the project's asset root, or an absolute path, such as a save.
    std::filesystem::path Scene;
    /// Single replaces the shown scene. Additive adds the scene to the one that is in the world at the call, and waits
    /// for the loads that were requested before it (docs/scripting/scene-loader.mdx, Add a scene to the running world).
    SceneLoadMode Mode = SceneLoadMode::Single;
    /// Runs once the world holds the new scene, before user systems tick against it. It may
    /// refuse the scene with SceneLoadInstantiated::Fail.
    std::function<void(SceneLoadInstantiated&)> OnInstantiated;
    /// AtReady, or WhenGameReleases for a game that shows its own screen until the player continues.
    SceneRevealPolicy Reveal = SceneRevealPolicy::AtReady;
    /// True: from the next frame boundary, the views that follow the primary world's active camera draw no world,
    /// whichever camera is active. The cameras keep their own Camera::WorldDrawingPaused, so a save during the load
    /// holds the game's value. The pause ends at Failed, at Cancelled unless the newer load has the switch, and when
    /// the content is ready. Then the world draws unseen until Revealed. The load is ready after
    /// kReadyFramesAfterResume ready frames, or with one Error after kMaxSecondsWithoutProgressAfterResume in which
    /// no held work moved. The caller keeps no cover of its own to hide the world.
    bool PauseWorldDrawing = false;
};
} // namespace GameEngine
