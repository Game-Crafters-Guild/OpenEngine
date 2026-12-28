#include "SceneLoadTracker/SceneLoaderScriptApi.h"

#include "Core/Engine.h"
#include "Engine/Loading/SceneLoader.h"
#include "Types/PathUtils.h"

#include <array>
#include <format>
#include <stdexcept>
#include <utility>

namespace GameEngine::Loading::Script
{
namespace
{
static_assert(static_cast<std::uint8_t>(SceneRevealPolicy::AtReady) ==
              static_cast<std::uint8_t>(GameEngine::SceneRevealPolicy::AtReady));
static_assert(static_cast<std::uint8_t>(SceneRevealPolicy::WhenGameReleases) ==
              static_cast<std::uint8_t>(GameEngine::SceneRevealPolicy::WhenGameReleases));
using NativeState = GameEngine::SceneLoadOperation::State;
static_assert(static_cast<std::uint8_t>(SceneLoadState::None) == static_cast<std::uint8_t>(NativeState::None));
static_assert(static_cast<std::uint8_t>(SceneLoadState::Loading) == static_cast<std::uint8_t>(NativeState::Loading));
static_assert(static_cast<std::uint8_t>(SceneLoadState::Ready) == static_cast<std::uint8_t>(NativeState::Ready));
static_assert(static_cast<std::uint8_t>(SceneLoadState::Revealed) == static_cast<std::uint8_t>(NativeState::Revealed));
static_assert(static_cast<std::uint8_t>(SceneLoadState::Failed) == static_cast<std::uint8_t>(NativeState::Failed));
static_assert(static_cast<std::uint8_t>(SceneLoadState::Cancelled) == static_cast<std::uint8_t>(NativeState::Cancelled));

// The loads before the newest one whose ends GetState can still answer.
constexpr std::uint64_t kKeptEnds = 64;

// The newest load that a script started. A script's Load cancels the load before it, so the binding
// keeps only this one. The operation shares the load's state, so it stays valid after the load ends.
struct NewestScriptLoad
{
    std::uint64_t Id = 0;
    GameEngine::SceneLoadOperation Operation;
    // How the last kKeptEnds loads before it ended, each at its number modulo kKeptEnds.
    std::array<SceneLoadState, kKeptEnds> Ends{};
};

// Main thread: the generated binding refuses a call from any other thread.
NewestScriptLoad& Newest()
{
    static NewestScriptLoad newest;
    return newest;
}

// The loader's operation for `load`. Id 0 gives an operation of no load, which answers None, 0 and false.
// Throws for a load that a newer script Load replaced, and for a number that no Load returned.
GameEngine::SceneLoadOperation& Find(SceneLoadOperation load)
{
    static GameEngine::SceneLoadOperation noLoad;
    NewestScriptLoad& newest = Newest();
    if (load.Id == 0)
        return noLoad;
    if (load.Id == newest.Id)
        return newest.Operation;
    if (load.Id < newest.Id)
        throw std::invalid_argument(std::format(
            "load {} was replaced by load {}, which a newer Load started. Read the operation that the newest Load returned",
            load.Id, newest.Id));
    throw std::invalid_argument(std::format("no Load returned load {}", load.Id));
}

// How `load` ended for the script that starts a newer one: a load that has not ended is cancelled for it.
SceneLoadState EndOf(const GameEngine::SceneLoadOperation& load)
{
    const auto state = static_cast<SceneLoadState>(load.GetState());
    return state == SceneLoadState::Revealed || state == SceneLoadState::Failed ? state : SceneLoadState::Cancelled;
}
} // namespace

SceneLoadOperation Load(std::string_view scene, SceneRevealPolicy reveal, bool pauseWorldDrawing)
{
    NewestScriptLoad& newest = Newest();
    GameEngine::SceneLoadOperation started = EngineCore::GetInstance().GetSceneLoader().Load(
        {.Scene = PathFromUtf8(scene),
         .Reveal = static_cast<GameEngine::SceneRevealPolicy>(reveal),
         .PauseWorldDrawing = pauseWorldDrawing});
    newest.Ends[newest.Id % kKeptEnds] = EndOf(newest.Operation);
    newest.Operation = std::move(started);
    ++newest.Id;
    return {.Id = newest.Id};
}

bool IsLoading()
{
    return EngineCore::GetInstance().GetSceneLoader().IsLoading();
}

SceneLoadState GetState(SceneLoadOperation load)
{
    const NewestScriptLoad& newest = Newest();
    if (load.Id == 0 || load.Id >= newest.Id)
        return static_cast<SceneLoadState>(Find(load).GetState());
    return newest.Id - load.Id <= kKeptEnds ? newest.Ends[load.Id % kKeptEnds] : SceneLoadState::None;
}

float Progress(SceneLoadOperation load)
{
    return Find(load).Progress();
}

bool IsProgressShown(SceneLoadOperation load)
{
    return Find(load).IsProgressShown();
}

double EstimatedSecondsRemaining(SceneLoadOperation load)
{
    return Find(load).EstimatedSecondsRemaining();
}

bool IsReadyToShow(SceneLoadOperation load)
{
    return Find(load).IsReadyToShow();
}

void Reveal(SceneLoadOperation load)
{
    Find(load).Reveal();
}
} // namespace GameEngine::Loading::Script
