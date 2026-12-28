#pragma once

#include "PlayMode/PlayModeEntryGate.h"
#include "PlayMode/PlayModeStageLog.h"
#include "Scene/SceneWorldSnapshot.h"

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine
{
namespace MarkupECS
{
struct MarkupWorldNotes;
}
namespace ECS
{
class World;
}

namespace Editor
{
class EditorChangeNotifications;
class SceneEditorController;
class UndoRedoService;
class IEditorCommand;

enum class PlayModeState : std::uint8_t
{
    Edit = 0,
    EnteringPlay,
    Play,
    Paused,
    ExitingPlay,
    ChangeReview
};

// Minimal Play Mode orchestrator (V1):
// - same-world snapshot/restore via SceneEditorController/SceneDocumentManager
// - the Play-only systems run from Play to Stop
// - pause state tracking
// - change review staging hook (UI to be added)
class PlayModeManager
{
  public:
    using Snapshot = SceneWorldSnapshot;
    struct PendingChange
    {
        std::unique_ptr<class IEditorCommand> cmd;
        bool selected = true;
    };

    // The managed Play hooks: native-callable functions that return 0 on success. Enter and Exit take no
    // argument, Tick takes the frame's seconds as a float. A hook that is not bound is null.
    struct ManagedPlayModeHooks
    {
        void* Enter = nullptr;
        void* Exit = nullptr;
        void* Tick = nullptr;
    };
    using ManagedHookResolver = std::function<ManagedPlayModeHooks()>;

    // `scriptBuildProbe` is what the entry gate reads the script build from, and `resolveManagedHooks`
    // is what binds the managed Play hooks; tests pass their own.
    explicit PlayModeManager(PlayModeEntryGate::BuildProbe scriptBuildProbe = &ReadScriptBuildSnapshot,
                             ManagedHookResolver resolveManagedHooks = &ResolveManagedPlayModeHooks);
    ~PlayModeManager();

    PlayModeManager(const PlayModeManager&) = delete;
    PlayModeManager& operator=(const PlayModeManager&) = delete;

    void SetWorld(ECS::World* world);
    void SetSceneEditor(SceneEditorController* sceneEditor);
    void SetUndoRedo(UndoRedoService* undoRedo);
    void SetChangeNotifications(EditorChangeNotifications* notifications);
    // Holds EnterPlayMode while scripts build and refuses it after a failed build; Tick advances
    // it. The "Entering Play Mode" dialog presents it.
    PlayModeEntryGate& GetEntryGate() { return m_EntryGate; }
    const PlayModeEntryGate& GetEntryGate() const { return m_EntryGate; }
    /// Why the latest EnterPlayMode stayed in Edit: the one cause, then its fix. Call it after an entry
    /// that left the editor in Edit. Empty while the gate holds an entry for a script build, because play
    /// starts when the build ends. Otherwise a refusal of that call comes first, then a failed script build.
    std::string DescribeEntryNotStarted() const;
    /// The times of the latest Play start or Stop. The editor tells it when a frame starts and when the panel work
    /// that the transition posted runs.
    PlayModeStageLog& GetStageLog() { return m_StageLog; }

    PlayModeState GetState() const { return m_State; }
    bool IsPlayingOrPaused() const { return m_State == PlayModeState::Play || m_State == PlayModeState::Paused; }
    bool IsPlaying() const { return m_State == PlayModeState::Play; }
    bool IsPaused() const { return m_State == PlayModeState::Paused; }

    // UI entrypoints
    void TogglePlayStop(); // Enter if in Edit, otherwise Exit
    void TogglePause();    // Only valid while playing/paused

    // Explicit entrypoints
    void EnterPlayMode();
    // In edit mode, drops an entry the gate holds for the script build.
    void ExitPlayMode();
    // Stops play at the start of the next Tick, after the running script callbacks return. Any
    // number of requests before then, and a stop made by other means, stop play once. Does
    // nothing outside play.
    void RequestExitPlayMode();

    // Change review (valid when state == ChangeReview)
    bool HasPendingChanges() const;
    std::vector<std::string> GetPendingChangeNames() const;
    void ApplyPendingChanges(const std::vector<bool>& keep);
    void DiscardPendingChanges();
    /// ExitPlayMode for an editor that shows nothing: the scene is as before Play, and the edits made while Play ran
    /// are dropped, because an edit can hold values that the game wrote and only the user can tell. Returns the names
    /// of these edits. Does nothing in Edit.
    std::vector<std::string> ExitPlayModeWithoutReview();

    // Returns true if the entity was created during play mode
    // (i.e., not present in the pre-play snapshot). Only meaningful while playing/paused.
    bool IsRuntimeEntity(ECS::EntityHandle entity) const;

    // Per frame: advances the entry gate, and ticks the game while playing (best-effort; the game
    // does not tick while paused or editing).
    void Tick(float deltaSeconds);

    void SetOnStateChanged(std::function<void(PlayModeState)> cb) { m_OnStateChanged = std::move(cb); }

    // Invalidate cached managed Play Mode export pointers immediately.
    // Intended to be called when the managed runtime domain is swapped/unloaded.
    void InvalidateManagedPlayModeBindings();

    // Stops the systems that declare ECS::SystemRunsIn::PlayOnly in the frame's system manager. Call it in Edit,
    // after the engine rendering loop is enabled.
    void ApplyEditModeSystemGating();

  private:
    struct ManagedPlayModeCallbacks
    {
        void* enter = nullptr;
        void* exit = nullptr;
        void* tick = nullptr;
        bool triedResolve = false;

        bool IsValid() const { return enter != nullptr && exit != nullptr && tick != nullptr; }
        void Clear()
        {
            enter = nullptr;
            exit = nullptr;
            tick = nullptr;
        }
    };

    struct UndoHistoryStash;

    // The world clock's settings as play began.
    struct ClockSettings
    {
        float64 FixedDeltaSeconds = 0.0;
        uint32 MaxStepsPerFrame = 0;
        float64 TimeScale = 0.0;
        float64 DriftDilation = 1.0;
    };

    void SetState(PlayModeState s);
    // Keeps `reason` as the entry refusal and writes it to the log as a warning.
    void RefuseEntry(std::string reason);
    // Pauses the world clock for the editor, which stops gameplay time. The time scale stays.
    void PauseSimulationClock();
    // Removes the editor's pause. A pause that the game asked for stays.
    void ResumeSimulationClock();
    // Puts back the world clock's step, step cap and time scale from the start of play, and removes the
    // game's pause and the editor's pause.
    void RestoreSimulationClock();

    Snapshot CaptureSnapshot() const;
    bool ApplySnapshot(const Snapshot& snapshot) const;

    // Managed PlayMode hooks (Editor.Managed) are resolved lazily and cached.
    // This binds native-callable exports via CoreCLRHost and is safe to no-op if missing.
    void EnsureManagedPlayModeBindings();
    // The exports of Editor.Managed through CoreCLRHost; no hooks when the runtime or the assembly is missing.
    static ManagedPlayModeHooks ResolveManagedPlayModeHooks();

  private:
    PlayModeState m_State = PlayModeState::Edit;
    bool m_ExitRequested = false;
    ECS::World* m_World = nullptr; // not owned
    SceneEditorController* m_SceneEditor = nullptr; // not owned
    UndoRedoService* m_UndoRedo = nullptr; // not owned
    EditorChangeNotifications* m_Notifications = nullptr; // not owned
    PlayModeEntryGate m_EntryGate;
    std::string m_EntryRefusal;
    ManagedHookResolver m_ResolveManagedHooks;

    std::optional<Snapshot> m_EnteredSnapshot;
    // Stop puts the clock back to these settings, so the clock settings that a game set end with play.
    ClockSettings m_EnteredClockSettings;
    FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> m_PrePlayEntities; // entities present before play
    std::unique_ptr<UndoHistoryStash> m_UndoStash;
    // The mark-ups' notes as play began. The exit restore brings back the run of handles they
    // belong to, but what play wrote to them would stay, and a note that play wrote in a scene
    // it opened drops them. Restoring them ends the session with the notes as it began, like
    // the rest of the world.
    std::unique_ptr<MarkupECS::MarkupWorldNotes> m_EnteredMarkupNotes;
    std::vector<PendingChange> m_PendingChanges;
    ManagedPlayModeCallbacks m_ManagedPlayMode;
    PlayModeStageLog m_StageLog;

    std::function<void(PlayModeState)> m_OnStateChanged;
};

} // namespace Editor
} // namespace GameEngine

