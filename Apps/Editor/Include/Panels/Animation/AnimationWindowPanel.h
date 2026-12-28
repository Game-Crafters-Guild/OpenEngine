#pragma once

#include "Panels/Animation/ElementInstanceLedger.h"
#include "Panels/Animation/KeyNumberEdit.h"
#include "Panels/Animation/TimelineTransport.h"

#include "Assets/AnimationClip.h"
#include "Events/Event.h"
#include "InspectorRegistry.h"
#include "Panels/CurvesGraphView.h"
#include "Panels/TimeComposite/TimeCompositeModel.h"
#include "Panels/LaneClipModel.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"
#include "UI/Controls/DockPanel.h"
#include "UI/Controls/TreeView.h"
#include "UI/Interaction/Selection.h"
#include "UI/UIEvents.h"
#include "UndoRedo/HeldGesture.h"
#include "UnsavedDocuments/UnsavedDocumentOwner.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace Editor
{
class UndoRedoService;
enum class ReplayResult : std::uint8_t;
class ToolbarDragDrop;
}
}

namespace GameEngine
{
struct EditorContext;
struct AssetLoadHandle;
class ClipSetAsset;
class Button;
class Dropdown;
class FloatField;
class AssetField;
class IntField;
class Label;
class TextField;
class UIElement;
class UIManager;
class TimelineBarElement;
class TimelineMarkersElement;
class TimelineTimeLabelsElement;
class TimelineFrameLabelsElement;
class DopeSheetView;
class TimeRangeSliderElement;
class TimeCompositeView;
class LaneClipEditorView;
class INativeContextMenu;
class SaveSceneChangesModal;
class ConfirmActionModal;
class RenameLayoutModal;
namespace Platform
{
class Window;
}

// Animation Window panel: timeline bar, dope sheet, curves, time composite, lane-based clip editor.
class AnimationWindowPanel : public DockPanel, public Editor::UnsavedDocumentOwner
{
public:
    enum class PanelKind { Animation, Timeline, ClipEditor };

    AnimationWindowPanel();
    explicit AnimationWindowPanel(PanelKind kind);
    ~AnimationWindowPanel() override;

    PanelKind GetPanelKind() const { return m_PanelKind; }

    // Depends on the instance's kind, not on the most-derived type: this class is
    // directly constructible as any kind, and the derived panels only fix the kind.
    std::string_view DeclaredTabIconClass() const override;

    UIElement* GetToolbarElement() const { return m_Toolbar; }
    UIElement* GetContentArea() const { return m_ContentArea; }
    UIElement* GetTimelineBar() const { return m_TimelineBar; }

    const TimelineState& GetTimelineState() const { return m_TimelineState; }
    TimelineState& GetTimelineState() { return m_TimelineState; }
    TimelineBarElement* GetTimelineBarElement() const { return m_TimelineBarElement; }
    DopeSheetView* GetDopeSheetView() const { return m_DopeSheetView; }
    CurvesGraphView* GetCurvesGraphView() const { return m_CurvesGraphView; }
    TimeCompositeView* GetTimeCompositeView() const { return m_TimeCompositeView; }
    LaneClipEditorView* GetLaneClipEditorView() const { return m_LaneClipEditorView; }
    TreeView* GetPropertiesTree() const { return m_PropertiesTree; }

    void OnPostLayout() override;
    void OnEvent(UIEvent& e) override;
    void UpdateTimelineViewHeaderOffsets();

    // Advance timeline when playing (call from editor tick).
    void TickTimeline(float deltaTimeSeconds);

    // Set current clip for Dope Sheet and Curves views (e.g. from asset selection).
    void SetCurrentClip(const AnimationClip* clip);
    bool OpenAnimation(const std::filesystem::path& path, uint32 selectedAnimationIndex = 0u);
    bool SaveCurrentClip();
    /// The commands for the file of the shown clip, timeline or clip set. A clip inside a model file has none, so there
    /// they do nothing. Remove asks first.
    void DuplicateCurrentAnimationAsset();
    void RenameCurrentAnimationAsset();
    void RemoveCurrentAnimationAsset();
    /// Shows the rows of these commands in the Inspector.
    void ShowAnimationManagerInspector();
    /// Saves the open timeline or clip set to its file. False when it has no file yet: SaveShownFile asks for a name.
    bool SaveCurrentTimeline();
    bool SaveCurrentClipSet();
    /// Opens a timeline, a clip set, or the first clip of an animation or model file. False when the file does not open,
    /// and when the window asks first because it holds unsaved changes of the same kind of file.
    bool OpenAnimationAssetPath(const std::filesystem::path& path);
    /// The window shows its question about unsaved changes. The answer decides about the open that asked.
    bool IsAskingAboutUnsavedChanges() const;
    /// True when no other program should open `path`, which this window did not open: it asks about unsaved changes first, or it
    /// said why. False for a model without an animation, which has a program of its own.
    bool KeepsRefusedFile(const std::filesystem::path& path) const;
    bool HasUnsavedChanges() const;

    // Editor::UnsavedDocumentOwner. The save asks for the name of a new file, and without a screen the file gets one of its
    // own. The discard closes the changed files: the window shows none of them.
    std::vector<std::string> UnsavedDocumentNames() const override;
    void SaveUnsavedDocuments(UIElement* questionRoot, Editor::DocumentsSaved onDone) override;
    void DiscardUnsavedDocuments() override;

    const std::filesystem::path& GetCurrentAnimationPath() const { return m_CurrentClipPath; }
    const std::filesystem::path& GetPreviewModelPath() const { return m_PreviewModelPath; }
    bool IsPreviewEnabled() const { return m_PreviewEnabled; }
    void SetPreviewEnabled(bool enabled);
    void SetOnPreviewToggled(std::function<void(bool /*enabled*/)> cb) { m_OnPreviewToggled = std::move(cb); }
    void SetOnClipSourcePreview(std::function<void(const std::filesystem::path&)> cb) { m_OnClipSourcePreview = std::move(cb); }
    void SetOnOpenSettings(std::function<void()> cb) { m_OnOpenSettings = std::move(cb); }
    void SetOnOpenAnimationPanel(std::function<void()> cb) { m_OnOpenAnimationPanel = std::move(cb); }
    void SetOnOpenTimelinePanel(std::function<void()> cb) { m_OnOpenTimelinePanel = std::move(cb); }
    void SetOnOpenClipEditorPanel(std::function<void()> cb) { m_OnOpenClipEditorPanel = std::move(cb); }
    void SetOnRevealInAssetsPanel(std::function<void(const std::filesystem::path&)> cb) { m_OnRevealInAssetsPanel = std::move(cb); }
    void SetOnTimelineInspectorRequested(std::function<void(const std::string&, std::function<void(UIElement*)>)> cb)
    {
        m_OnTimelineInspectorRequested = std::move(cb);
    }
    /// Runs when the Inspector has the rows of a track, and another track or none has the number of that track now.
    void SetOnTimelineInspectorClosed(std::function<void()> cb) { m_OnTimelineInspectorClosed = std::move(cb); }
    void SetUndoRedoService(Editor::UndoRedoService* undoRedo) { m_UndoRedo = undoRedo; }
    void SetOpenColorPickerWindow(OpenColorPickerWindowFn fn) { m_OpenColorPickerWindow = std::move(fn); }
    void SetContext(const EditorContext* ctx);
    struct PanelEditSnapshot
    {
        std::vector<float> MarkerTimes;
        TimeCompositeModel CompositeModel;
        LaneClipModel LaneModel;
        size_t SelectedCompositeTrack = static_cast<size_t>(-1);
        size_t SelectedCompositeClip = static_cast<size_t>(-1);
        CompositeTrackType SelectedTimelineKeyType = CompositeTrackType::Animation;
        size_t SelectedTimelineKeyTrack = static_cast<size_t>(-1);
        size_t SelectedTimelineKey = static_cast<size_t>(-1);
        size_t SelectedLane = static_cast<size_t>(-1);
        size_t SelectedLaneClip = static_cast<size_t>(-1);
        uint64 ContentId = 0; // the number of the content in its file (FileContent), or 0 for a new one
    };
    void ApplyPanelEditSnapshot(const PanelEditSnapshot& snapshot);
    /// The id of the open file that the shown view edits. An undo step keeps it, and changes only that file.
    uint64 ShownFileId() const;

private:
    /// The kinds of file that this class edits. Each kind has its own open file and its own unsaved changes.
    enum class AnimationFile : uint8_t { Clip, Timeline, ClipSet };
    static constexpr std::array kAnimationFiles = {AnimationFile::Clip, AnimationFile::Timeline, AnimationFile::ClipSet};

    void BindFromAssetsDeferred();
    void LoadBindAttachLayoutAndStyle(UIManager* ui);
    void MarkBindFailed(std::string_view reason);
    void SeedSessionFromSettings();
    void BindLayoutElements();
    void ResolveElementPointers();
    void ConfigureElements();
    UIElement* FindUnwired(StringId id);
    void ApplyAppearanceSettings();
    void WireMarkersElementCallbacks();
    void AddMarkerAtPlayhead();
    void WireAnimationControls();
    // Writes the tooltips, with each key as the user's keyboard prints it.
    void UpdateTooltips();
    /// Shows the name of the open file, and a star in the title and beside the Save button while a file has unsaved changes.
    void UpdateTitle();
    void MarkDirty();
    void ClearDirty();
    bool EnsureEditableClip();
    bool SaveClipToPath(const std::filesystem::path& path, std::string& reason);
    bool SaveTimelineToPath(const std::filesystem::path& path, std::string& reason);
    bool SaveClipSetToPath(const std::filesystem::path& path, std::string& reason);

    // AnimationWindowUnsavedFiles.cpp
    AnimationFile ShownFile() const;
    bool HasUnsavedChanges(AnimationFile file) const;
    bool HasUnsavedChanges(const std::filesystem::path& path) const;
    /// The open file. Empty while it has none.
    const std::filesystem::path& FilePath(AnimationFile file) const;
    /// The name of the open file for a question, "Untitled.timeline" while the file has none.
    std::string FileName(AnimationFile file) const;
    /// What a message calls the file, such as "Clip Set".
    static const char* KindName(AnimationFile file);
    /// The name that the window suggests for a new file, in the assets folder.
    static std::filesystem::path SuggestedPath(AnimationFile file);
    /// The content of an open file. Each edit gives it a new number. An undo step brings the number of its content back, so a
    /// file has unsaved changes only while the window shows another content than the file on the disk.
    struct FileContent
    {
        uint64 Shown = 1; // 0 is no content
        uint64 Saved = 1;
    };
    FileContent& ContentOf(AnimationFile file) { return m_Contents[static_cast<size_t>(file)]; }
    const FileContent& ContentOf(AnimationFile file) const { return m_Contents[static_cast<size_t>(file)]; }
    void MarkChanged(AnimationFile file);
    void MarkSaved(AnimationFile file);
    void MarkOpened(AnimationFile file);
    /// The file that the active view shows has a change that its file does not have.
    void MarkShownFileDirty();
    /// Asks for the name of a new file. Empty when the user cancels.
    static std::filesystem::path AskForNewFile(AnimationFile file);
    /// Saves for a command of the user: asks for the name of a new file first. A notice says why a file was not saved.
    bool SaveFile(AnimationFile file);
    /// SaveFile for a file that has a name. False, with no notice, when it has none.
    bool SaveOpenFile(AnimationFile file);
    /// The save alone: false, with no notice, when the file was not written. `reason` gets the cause of a failed write.
    bool SaveToItsFile(AnimationFile file, std::string& reason);
    /// SaveToItsFile for the editable copy of a clip of a model, which has a name and no file yet: it takes a free name.
    bool SaveCopyToItsFirstFile(std::string& reason);
    bool SaveFileTo(AnimationFile file, const std::filesystem::path& path, std::string& reason);
    /// Saves a file that has no name while nobody can answer. Returns the text about it for the user.
    std::string SaveToARecoveredFile(AnimationFile file);
    void SaveShownFile();
    /// Asks for a name and opens a new empty file in place of the open one, after the question about unsaved changes.
    void CreateNewFile(AnimationFile file);
    /// When `file` has unsaved changes, asks "Save before <action>?" and runs `replace` after Don't Save, or after Save
    /// if the file was saved. False, and nothing runs, when there are no unsaved changes.
    bool AskBeforeReplacing(AnimationFile file, const std::string& action, std::function<void()> replace);
    SaveSceneChangesModal& UnsavedChangesQuestion();
    void CancelUnsavedChangesQuestion();

    void RefreshPropertyTree();
    void RefreshChannelSelection(bool syncTreeSelection = true);
    void RefreshSequencingModels();
    void RefreshLeftPane();
    void RefreshSequencerSidebar();
    void RefreshTimelineInspector();
    void BuildTimelineInspector(UIElement* parent);
    std::pair<std::function<void(float)>, std::function<void(float)>> MakeTimelineFloatEditHandlers(
        const char* undoLabel, std::function<bool(float)> applyToModel);
    /// Records the undo step of the number that a row of the timeline Inspector edits now. Nothing when no row does.
    void EndTimelineNumberEdit();
    CompositeTrack* FindCompositeTrack(const GUID& id) const;
    size_t CompositeTrackNumber(const GUID& id) const;
    LaneClipLane* FindLane(const GUID& id) const;
    bool HasTimelineInspectorItem() const;
    void RefreshClipViewEmptyState();
    void SelectCompositeClip(size_t trackIdx, size_t clipIdx);
    void SelectLaneClip(size_t laneIdx, size_t clipIdx);
    size_t InsertTimelineTrackKeyAt(size_t trackIdx, float time);
    bool InsertTimelineTrackMarkerAt(size_t trackIdx, float time);
    bool MoveTimelineTrackInTime(size_t trackIdx, float deltaSeconds, bool refreshSidebar = true);
    void OpenSequencerColorPicker(uint32_t initialArgb, std::function<void(uint32_t)> onApply);
    void UpdatePlaybackRangeFromCurrentClip();
    /// Follows a new duration of the clip after an edit of its keys. A range that the user set stays.
    void FollowClipDuration(float durationBefore);
    void UpdatePreviewBinding();
    void InsertKeyAtCurrentTime();
    void DuplicateSelectedKey();
    void DeleteSelectedKey();
    /// Adds the copied keys, the first one at the playhead.
    void PasteKeysAtPlayhead();
    void DeleteSelectedTimelineKeys();
    void DuplicateSelectedStrip();
    void DeleteSelectedStrip();
    void RestoreTimelineKeyboardFocus();
    void ShowContextMenuKeepingFocus(INativeContextMenu* menu, int x, int y);
    /// Names the editable copy of a clip of a model: a free name beside the model. The first save makes the file.
    void NameEditableCopy();
    void CreateNewAnimationAtPath(const std::filesystem::path& path);
    void CreateNewTimelineAtPath(const std::filesystem::path& path);
    void CreateNewClipSetAtPath(const std::filesystem::path& path);

    enum class ActiveView { DopeSheet = 0, Curves = 1, TimeComposite = 2, ClipEditor = 3 };
    void SetActiveView(ActiveView view);
    ActiveView GetDefaultActiveView() const;
    ActiveView NormalizeViewForPanel(ActiveView view) const;
    int GetViewDropdownIndex() const;
    std::string GetPanelBaseTitle() const;
    void ApplyTimelineZoom(float scrollY, float mouseX);
    void ApplyTimelineZoomSliderValue(float value, bool commit);
    float ComputeTimelineZoomSliderValue() const;
    void SyncTimelineZoomSlider();
    float ComputeTimelineContentEnd() const;
    float ComputeTimelineFullRangeEnd() const;
    void FrameSelected();
    void FrameAll();
    bool FrameSelectionBounds();
    void UpdateCurrentFrameLabel();
    void UpdatePlayButtonState();
    void UpdatePlayBackwardButtonState();
    void UpdateLoopButtonState();
    void UpdateSyncPlayheadButtonState();
    void UpdateRecordButtonState();
    void UpdateInterpolationButtonState();
    void UpdateTimelineRulerAndLabels();
    void BeginClipUndoGesture(const char* actionName);
    /// `selectedKeys` is the selection at the end of the gesture. Without it, the step takes what the graph has selected.
    void CommitClipUndoGesture(std::optional<std::vector<CurvesGraphView::SelectedKey>> selectedKeys = std::nullopt);
    void ClearPendingClipUndoGesture();
    /// The steps of one drag of keys, which is one undo step. A click makes no copy of a model's clip: the first move does.
    void StartKeyDrag(const char* actionName);
    /// Gives the keys of the drag their new times and values. False when no drag runs any more.
    bool DragKeys(uint32 component, std::vector<Editor::DraggedKey> keys);
    void EndKeyDrag();
    /// Moves the selected keys together. The first one stops at 0, and the spacing stays.
    void NudgeSelectedKeys(float deltaTime);
    void WireKeyNumber(Editor::KeyNumberEdit::Number number, FloatField* field, Label* label);
    /// The time or the shown value of the selected key. Nullopt when not exactly one key is selected.
    std::optional<Editor::KeyNumberEdit> FindSelectedKeyNumber(Editor::KeyNumberEdit::Number number) const;
    /// Gives the selected key `value`. The first value that differs opens the edit; EndKeyNumberEdit records its undo step.
    void ApplyKeyNumber(Editor::KeyNumberEdit::Number number, float value);
    /// Follows an edit of the times of the selected keys. It is no change of the selection, so it makes no undo step.
    void SelectKeysAtTheirNewTimes(std::vector<CurvesGraphView::SelectedKey> keys);
    void EndKeyNumberEdit();
    void CancelKeyNumberEdit();
    void StartKeyNumberDrag(Editor::KeyNumberEdit::Number number, Label& label, UIEvent& e);
    void DragKeyNumber(UIEvent& e);
    void EndKeyNumberDrag(UIEvent& e);
    /// Escape or another button during the drag brings the old number back.
    void CancelKeyNumberDrag(UIEvent& e);
    void BeginPanelUndoGesture(const char* actionName);
    void CommitPanelUndoGesture();
    void ClearPendingPanelUndoGesture();
    /// Whether all channels below the row are locked. A lock on one component locks its whole channel.
    bool IsPropertyRowLocked(TreeId id) const;
    std::vector<std::pair<size_t, Animation::AnimChannel>> CopyLockedChannels() const;
    bool ExecuteClipEditWithUndo(const char* actionName, const std::function<bool()>& applyEdit);
    PanelEditSnapshot CapturePanelEditSnapshot() const;
    bool ExecutePanelEditWithUndo(const char* actionName, const std::function<bool()>& applyEdit, bool mergeable);
    /// After an edit that changed the numbers of the tracks: the selected track and clip stay selected at their new place,
    /// selected keys do not, and the Inspector shows no other track than the selected one.
    void FollowMovedTracks(const PanelEditSnapshot& before);
    void RefreshDiscreteClipEditState();
    /// The refresh after an undo or a redo that gave `clip` the content `contentId`. False, and no refresh, when the window
    /// shows another clip.
    bool RefreshAfterClipStep(const Animation::AnimationClip& clip, uint64 contentId);
    void RefreshEditedClipState();
    /// When auto-fit-height is on, recompute the curves view's value range
    /// from currently visible channels. No-op otherwise.
    void ApplyAutoFitHeightIfEnabled();
    void EnsurePropertyTreeRowActions(UIElement* row);
    void UpdatePropertyTreeRowActionState(TreeId id, UIElement* row);
    void GoToAdjacentKeyOnTree(const std::vector<TreeId>& ids, bool forward);
    void AddKeyOnTree(TreeId id);
    void AddKeysOnTree(TreeId clickedId, const std::vector<TreeId>& ids);
    std::vector<TreeId> GetEffectiveSelection(TreeId clickedId) const;
    // The open without a question.
    bool DoOpenAnimationAssetPath(const std::filesystem::path& path);
    bool DoOpenAnimation(const std::filesystem::path& path, uint32 selectedAnimationIndex);
    bool DoOpenTimeline(const std::filesystem::path& path);
    bool DoOpenClipSet(const std::filesystem::path& path);
    // The window shows `model`, the content of the file, in place of what it held.
    void ShowTimeline(std::unique_ptr<TimeCompositeModel> model, const std::filesystem::path& path);
    void ShowClipSet(std::unique_ptr<LaneClipModel> model, std::shared_ptr<ClipSetAsset> asset);
    /// The id of the timeline or clip set at `path`: the same one at each open. Without a path, a new one.
    uint64 FileId(const std::filesystem::path& path);
    void CloseClip();
    /// The file of the open clip. Empty for a copy that has no file yet: another file can have its name.
    std::filesystem::path FileOfClip() const;
    std::filesystem::path GetCurrentMenuAnimationAssetPath() const;
    /// The shown file, or the name of the open copy that has no file yet. Empty while nothing is open.
    std::filesystem::path ShownName() const;
    bool SaveCurrentMenuAnimationAssetIfDirty();
    enum class FileCommand : uint8
    {
        Duplicate,
        Rename,
        Remove,
    };
    /// Why `command` does nothing now, for its tooltip; empty when it runs.
    std::string DescribeFileCommandRefusal(FileCommand command) const;
    void RemoveAnimationAsset(const std::filesystem::path& source);
    // Gives the file `source` the name that the user typed, with or without the extension, as an undo step.
    void RenameAnimationAsset(const std::filesystem::path& source, const std::string& typed);
    // After the rename of `from`, its undo or its redo: opens `to` when the window shows the file.
    void FollowRenamedAnimationAsset(const std::filesystem::path& from, const std::filesystem::path& to);
    // The callback of a step whose replays delete `file` and bring it back. After a delete of the open file, the window
    // shows `fallback`, or no file. When the file is back, the window opens it again only if it shows the same as then.
    std::function<void(Editor::ReplayResult)> MakeReplayFollower(std::filesystem::path file,
                                                                 std::filesystem::path fallback = {});
    // `shownSince` is what the window shows since the replay that took the open file away; nothing for a file that was
    // not open.
    void FollowReplay(const std::filesystem::path& file, const std::filesystem::path& fallback,
                      std::optional<std::filesystem::path>& shownSince);
    // Closes `file`. False when the window does not show it.
    bool CloseAnimationAsset(const std::filesystem::path& file);
    void ShowAnimationTransitionsInspector();
    void RefreshClipDropdown();
    bool CanResampleBakedChannelAtTreeId(TreeId treeId) const;
    void RecomputeAutoTangents(size_t channelIndex);
    void SetTangentTypeOnSelectedKeys(AnimTangentType type);
    void BreakTangents();
    void UnifyTangents();
    void ToggleTangentMode();
    void GoToPreviousKey();
    void GoToNextKey();
    void CenterViewOnCurrentTime();
    void FramePlaybackRange();
    void UpdateStatsBar();
    void BuildDopeSheetTrackRows();

    // Curve-edit options bar (Add Noise / Simplify / Smooth).
    // Forward-declare the mode enum so the EnterCurveOptionsMode declaration
    // below can refer to it without reordering the header.
    enum class CurveOptionsMode : uint8_t;
    void WireCurveOptions();
    void EnterCurveOptionsMode(CurveOptionsMode mode);
    enum class CurveOptionsEnd : uint8_t
    {
        Keep,    // the preview becomes an undo step
        Restore, // the clip gets back what it had when the options opened
        Forget,  // the clip is not the open one any more, so nothing changes it
    };
    /// Closes the options of a curve tool, if they are open. Each edit of the clip calls it before its first change, so an edit
    /// is never a part of the preview.
    void EndCurveOptions(CurveOptionsEnd end);
    void RecordCurveOptionsStep(const std::shared_ptr<Animation::AnimationClip>& clip, std::vector<std::uint8_t> before,
                                CurveOptionsMode mode);
    void RestoreOptionsBaseline();
    void RefreshOptionsPreview();
    void UpdateCurveOptionsToolbarButtonStates();
    void ApplyCurveOptionsOperation(); // applies current mode + values to the live clip
    /// Show / hide the Lattice options panel based on the curves view's
    /// active tool. Called from the Lattice toolbar toggle.
    void UpdateLatticeOptionsPanel();

private:
    // Deferred layout bind, three terminal-or-pending states. m_BindPending covers the
    // whole attempt — the queued action AND the async asset load it starts — so a bind
    // in flight is not re-armed by every layout pass while the .uxml resolves. Every
    // path that can end the attempt releases it: applied, failed, "panel detached, try
    // again", and the deferred action being dropped outright (PostAction returning
    // false, which is why OnPostLayout checks it).
    bool m_BindApplied = false;
    bool m_BindPending = false;
    bool m_BindFailed = false;
    bool m_SuppressDSRowRebuild = false;
    PanelKind m_PanelKind = PanelKind::Animation;

    class Dropdown* m_ClipDropdown = nullptr;
    class Dropdown* m_ViewDropdown = nullptr;
    UIElement* m_ViewButtons = nullptr;
    class Button* m_DopeSheetViewButton = nullptr;
    class Button* m_CurvesViewButton = nullptr;
    class Button* m_PreviewToggleBtn = nullptr;
    class Label* m_UnsavedIndicator = nullptr;
    bool m_PreviewEnabled = true;
    std::function<void(bool)> m_OnPreviewToggled;
    std::function<void(const std::filesystem::path&)> m_OnClipSourcePreview;
    std::function<void()> m_OnOpenSettings;
    std::function<void()> m_OnOpenAnimationPanel;
    std::function<void()> m_OnOpenTimelinePanel;
    std::function<void()> m_OnOpenClipEditorPanel;
    std::function<void(const std::filesystem::path&)> m_OnRevealInAssetsPanel;
    std::function<void(const std::string&, std::function<void(UIElement*)>)> m_OnTimelineInspectorRequested;
    std::function<void()> m_OnTimelineInspectorClosed;
    // What BuildTimelineInspector made last, while it exists, with the track and the clip or key that its rows edit.
    UIElement::WeakRef<UIElement> m_TimelineInspectorRows;
    GUID m_TimelineInspectorTrackId;
    GUID m_TimelineInspectorItemId; // null when the rows show only the track
    // The number row whose edit is open, from the first changed number to the last, and the one whose edit ended before its
    // field did. Each row has its own number, and 0 is none. An undo and a save of the scene end the edit through the gesture.
    uint64 m_LastTimelineNumberRow = 0u;
    uint64 m_OpenTimelineNumberRow = 0u;
    uint64 m_EndedTimelineNumberRow = 0u;
    Editor::HeldGesture m_TimelineNumberGesture;
    const EditorContext* m_Context = nullptr;
    UIElement* m_Toolbar = nullptr;
    UIElement* m_ContentArea = nullptr;
    UIElement* m_PropertiesPane = nullptr;
    UIElement* m_PropertiesHeader = nullptr;
    UIElement* m_PropertiesFilterRow = nullptr;
    Button* m_FilterAnimatedButton = nullptr;
    Button* m_FilterHierarchyButton = nullptr;
    Button* m_FilterChannelsOnlyButton = nullptr;
    Button* m_FilterFlatButton = nullptr;
    UIElement* m_SequencerSidebar = nullptr;
    UIElement* m_StatsBar = nullptr;
    FloatField* m_StatsTimeField = nullptr;
    FloatField* m_StatsValueField = nullptr;
    Label* m_StatsTimeLabel = nullptr;
    Label* m_StatsValueLabel = nullptr;

    // Curve-edit options bar (Add Noise / Simplify / Smooth).
    enum class CurveOptionsMode : uint8_t { None, Noise, Simplify, SmoothLowpass, SmoothPeak };
    UIElement* m_OptionsBar = nullptr;
    UIElement* m_OptionsNoisePanel = nullptr;
    UIElement* m_OptionsSimplifyPanel = nullptr;
    UIElement* m_OptionsSmoothPanel = nullptr;
    UIElement* m_OptionsLatticePanel = nullptr;
    Label*      m_LatticePointCountLabel = nullptr;
    IntField*   m_LatticePointCountField = nullptr;
    Dropdown*   m_LatticeBasisDropdown = nullptr;
    IntField* m_NoiseFreqMinField = nullptr;
    IntField* m_NoiseFreqMaxField = nullptr;
    FloatField* m_NoiseMagnitudeField = nullptr;
    Dropdown* m_SimplifyMethodDropdown = nullptr;
    FloatField* m_SimplifyTimeTolField = nullptr;
    FloatField* m_SimplifyValueTolField = nullptr;
    IntField* m_SmoothFilterWidthField = nullptr;
    IntField* m_SmoothSampleCountField = nullptr;
    Label* m_SmoothTitleLabel = nullptr;
    Label* m_NoiseFreqMinLabel = nullptr;
    Label* m_NoiseFreqMaxLabel = nullptr;
    Label* m_NoiseMagnitudeLabel = nullptr;
    Label* m_SimplifyTimeTolLabel = nullptr;
    Label* m_SimplifyValueTolLabel = nullptr;
    Label* m_SmoothFilterWidthLabel = nullptr;
    Label* m_SmoothSampleCountLabel = nullptr;
    Button* m_NoiseConfirmBtn = nullptr;
    Button* m_SimplifyConfirmBtn = nullptr;
    Button* m_SmoothConfirmBtn = nullptr;
    CurveOptionsMode m_CurveOptionsMode = CurveOptionsMode::None;
    // The clip that the options change, and its bytes from before the preview. Only this clip gets them back.
    std::shared_ptr<Animation::AnimationClip> m_CurveOptionsClip;
    std::vector<std::uint8_t> m_CurveOptionsBaseline;
    uint64 m_CurveOptionsContent = 0; // of the clip when the options opened
    Editor::HeldGesture m_CurveOptionsGesture; // an undo and a save of the scene end the options through it
    int   m_NoiseFreqMin = 5;
    int   m_NoiseFreqMax = 12;
    float m_NoiseMagnitude = 0.05f;
    float m_SimplifyTimeTol = 0.1f;
    float m_SimplifyValueTol = 0.001f;
    int   m_SmoothFilterWidth = 5;
    int   m_SmoothSampleCount = 5;
    struct KeyNumberDrag
    {
        Editor::KeyNumberEdit::Number Number;
        float Start;
        float PressX;
    };
    std::optional<KeyNumberDrag> m_KeyNumberDrag;
    // The keys that a view drags, from the press to the release. An undo ends the drag through the gesture.
    std::optional<Editor::KeyDrag> m_KeyDrag;
    Editor::HeldGesture m_KeyDragGesture;
    // Open from the first changed number to the last. An undo and a save of the scene end it through the gesture.
    std::optional<Editor::KeyNumberEdit> m_KeyNumberEdit;
    Editor::HeldGesture m_KeyNumberGesture;
    UIElement* m_TimelineBar = nullptr;
    UIElement* m_TimeLabelsBar = nullptr;
    UIElement* m_TimelineLeftBar = nullptr;
    TreeView* m_PropertiesTree = nullptr;
    TimelineBarElement* m_TimelineBarElement = nullptr;
    TimeRangeSliderElement* m_TimeRangeSlider = nullptr;
    IntField* m_RangeStartField = nullptr;
    IntField* m_RangeEndField = nullptr;
    TimelineMarkersElement* m_MarkersElement = nullptr;
    TimelineTimeLabelsElement* m_TimeLabelsElement = nullptr;
    TimelineFrameLabelsElement* m_FrameLabelsElement = nullptr;
    Label* m_CurrentFrameLabel = nullptr;
    DopeSheetView* m_DopeSheetView = nullptr;
    CurvesGraphView* m_CurvesGraphView = nullptr;
    TimeCompositeView* m_TimeCompositeView = nullptr;
    LaneClipEditorView* m_LaneClipEditorView = nullptr;

    TimelineState m_TimelineState;
    bool m_ZoomSliderDragActive = false;
    float m_ZoomSliderAnchorTime = 0.0f;
    std::vector<float> m_MarkerTimes; // of the open clip, in no file
    bool m_ScrollWithPlayhead = false; // S toggles: when on, timeline scrolls from current playhead position
    bool m_Recording = false;
    std::string m_PropertiesSearchQuery;
    enum class PropertyFilter { Hierarchy, Animated, ChannelsOnly, Flat };
    PropertyFilter m_PropertyFilter = PropertyFilter::Hierarchy;
    bool m_ShowGrid = true;
    bool m_SnapTime = false;
    bool m_SnapValue = false;
    float m_SnapTimeStep  = 0.0f; // 0.0 = snap to frame grid, >0 = custom time step
    float m_SnapValueStep = 0.0f; // 0.0 = auto (match grid), >0 = custom value step
    bool m_KeytoolEnabled = false;
    struct ClipboardKeyframe
    {
        int Channel = -1;
        AnimKeyframe Keyframe;
    };
    std::vector<ClipboardKeyframe> m_KeyClipboard;
    std::array<FileContent, kAnimationFiles.size()> m_Contents;
    uint64 m_LastContentId = 1;
    bool m_NeedsInitialFrame = false;
    /// When true, the curves view auto-fits the value range to whatever is
    /// currently visible (kept in sync via TickTimeline so playback edits
    /// keep the curve framed). Toggled by AnimationWindowFitHeight.
    bool m_AutoFitHeight = false;
    ActiveView m_ActiveView = ActiveView::Curves;
    int m_SelectedChannel = -1;
    uint32 m_SelectedComponent = 0u;
    size_t m_SelectedCompositeTrack = static_cast<size_t>(-1);
    size_t m_SelectedCompositeClip = static_cast<size_t>(-1);
    CompositeTrackType m_SelectedTimelineKeyType = CompositeTrackType::Animation;
    size_t m_SelectedTimelineKeyTrack = static_cast<size_t>(-1);
    size_t m_SelectedTimelineKey = static_cast<size_t>(-1);
    size_t m_SelectedLane = static_cast<size_t>(-1);
    size_t m_SelectedLaneClip = static_cast<size_t>(-1);
    TreeId m_SelectedTreeId = 0;
    std::vector<int> m_VisibleChannels;
    std::unordered_map<TreeId, std::pair<int, uint32>> m_ChannelBindings;
    FastHashMap<TreeId, std::vector<int>> m_TreeNodeChannels;
    std::unordered_map<TreeId, uint32> m_ComponentLeafIndex; // X=0, Y=1, Z=2, W=3
    // The channels of the clip that no edit changes. A command keeps their numbers, because a clip only adds channels.
    FastHashSet<int> m_LockedChannels;
    // The parent and the label of each property row before the filter, and the rows that show.
    std::vector<std::pair<TreeId, String>> m_PropertyTreeShape;
    std::vector<TreeId> m_ShownPropertyRows;
    FastHashSet<TreeId> m_PinnedTreeIds;
    FastHashSet<TreeId> m_BoneTreeIds;
    FastHashMap<TreeId, uint32> m_TreeColorTags; // 1 yellow, 2 red, 3 green, 4 blue; absent = no tag
    FastHashMap<UIElement*, TreeId> m_RowToTreeId;

    // Owned "new" animation created via + button (unsaved, in-memory).
    std::shared_ptr<AnimationClip> m_NewClip;
    std::shared_ptr<AnimationClip> m_CurrentClipAsset;
    const AnimationClip* m_CurrentClip = nullptr;
    std::filesystem::path m_CurrentClipPath;
    // The name of an editable copy without its number, until the first save makes its file. Empty for every other clip.
    std::string m_CopyStem;

    // Timeline (.timeline) + ClipSet (.clipset) edited alongside the clip.
    std::filesystem::path          m_CurrentTimelinePath;
    std::shared_ptr<ClipSetAsset>  m_CurrentClipSetAsset;
    std::filesystem::path          m_CurrentClipSetPath;
    uint64                         m_TimelineId = 0;
    uint64                         m_ClipSetId = 0;
    uint64                         m_LastFileId = 0;
    FlatMap<std::string, uint64>   m_FileIds; // keyed by AssetPathKey
    std::filesystem::path m_PreviewModelPath;
    Platform::Window* m_Window = nullptr; // not owned; host for native context menu
    std::unique_ptr<INativeContextMenu> m_PropertiesTreeContextMenu;
    std::unique_ptr<INativeContextMenu> m_KeyframeContextMenu;
    std::unique_ptr<INativeContextMenu> m_AnimationMenuContextMenu;
    std::unique_ptr<INativeContextMenu> m_AddTrackContextMenu;
    std::unique_ptr<INativeContextMenu> m_SequencerTrackContextMenu;
    std::unique_ptr<INativeContextMenu> m_SequencerLaneContextMenu;
    std::unique_ptr<INativeContextMenu> m_TimelineTrackContextMenu;
    int m_ContextMenuKeyChannel = -1;
    float m_ContextMenuKeyTime = -1.0f;
    TreeId m_ContextMenuTreeId = 0;
    GUID m_ContextMenuTrackId;
    GUID m_ContextMenuLaneId;
    float m_ContextMenuTimelineTime = 0.0f;
    Editor::UndoRedoService* m_UndoRedo = nullptr; // not owned

    /// Moves the playhead to `time`, but not out of the shown range.
    void MovePlayhead(float time);
    /// The start and the end of a drag of the playhead, which is one undo step.
    void BeginSeek();
    void EndSeek();
    float m_SeekBeforeTime = 0.0f;
    bool m_IsSeekActive = false;

    // Selection undo
    struct SelectionSnapshot
    {
        std::vector<UI::Interaction::ItemId> TreeIds;
        UI::Interaction::ItemId TreeAnchor = 0;
        TreeId SelectedTreeId = 0;
        int SelectedChannel = -1;
        uint32 SelectedComponent = 0u;
        std::vector<int> VisibleChannels;
        std::vector<CurvesGraphView::SelectedKey> GraphKeys;
        bool operator==(const SelectionSnapshot&) const = default;
    };
    SelectionSnapshot m_LastSelectionSnapshot;
    bool m_SuppressSelectionUndo = false;
    void PushSelectionUndo(const SelectionSnapshot& before, const SelectionSnapshot& after);
    static void ApplySelectionStep(AnimationWindowPanel& panel, const SelectionSnapshot& snapshot);
    SelectionSnapshot CaptureSelectionSnapshot() const;
    void ApplySelectionSnapshot(const SelectionSnapshot& snapshot, bool syncTree);
    std::shared_ptr<AnimationClip> m_PendingCurveUndoClip;
    std::vector<std::uint8_t> m_PendingCurveUndoBefore;
    uint64 m_PendingCurveUndoContent = 0;
    std::string m_PendingCurveUndoName;
    /// Retime region snapshot captured at gesture start so undo/redo can
    /// restore the in/out alongside the keyframe times.
    bool m_PendingRetimeRegionCaptured = false;
    CurvesGraphView::RetimeRegionState m_PendingRetimeRegionBefore;
    std::vector<CurvesGraphView::SelectedKey> m_PendingSelectedKeysBefore;
    bool m_PendingPanelUndoActive = false;
    PanelEditSnapshot m_PendingPanelUndoBefore;
    std::string m_PendingPanelUndoName;

    // Curve color overrides: keys 0-3 = per-component; key ((ch+1)<<8)|comp = per-channel.
    static constexpr uint32 kFirstChannelColorKey = 1u << 8u;
    std::unordered_map<uint32, uint32> m_CurveColorOverrides;
    uint64 m_ClipId = 0u; // another one for each clip that opens
    OpenColorPickerWindowFn m_OpenColorPickerWindow;
    UIElement::WeakRef<SaveSceneChangesModal> m_UnsavedChangesQuestion;
    class ConfirmActionModal* m_OverwriteConfirmModal = nullptr; // not owned; child of this panel
    class ConfirmActionModal* m_RemoveAnimationConfirmModal = nullptr; // not owned; child of this panel
    class RenameLayoutModal* m_RenameAnimationModal = nullptr; // not owned; child of this panel
    std::filesystem::path m_PendingNewAnimationPath;

    // Composite timeline model (tracks + clips); used by TimeCompositeView. Dragging clips updates this.
    std::unique_ptr<TimeCompositeModel> m_CompositeModel;
    std::unique_ptr<LaneClipModel> m_LaneClipModel;

    std::unique_ptr<ITreeDataProvider> m_PropertiesTreeProvider;
    std::unique_ptr<UI::Interaction::ISelectionModel> m_PropertiesTreeSelection;

    std::unique_ptr<AssetLoadHandle> m_LayoutLoadHandle;
    std::unique_ptr<AssetLoadHandle> m_PanelStyleLoadHandle;

    void SetupToolbarDragDrop();
    void WireToolbarRightClickToggles();
    void RestoreToolbarLayoutFromPrefs();
    void RestoreToolbarGapsFromPrefs();
    void CreateToolbarGap(UIElement* container, int insertIndex);
    void RemoveToolbarGap(class Button* gap);
    std::unique_ptr<Editor::ToolbarDragDrop> m_ToolbarDragDrop;
    int m_NextToolbarGapSerial = 1;

    // Element instances ConfigureElements has set up and WireAnimationControls has
    // wired. A layout reconcile keeps unchanged elements, so a later pass acts only on
    // the instances it created.
    Editor::ElementInstanceLedger m_ConfiguredElements;
    Editor::ElementInstanceLedger m_WiredElements;

    // Live updates from AnimationWindowSettings, a repaired preferences file and a change of the keyboard layout. Declared
    // last so they unsubscribe before any member that their callbacks touch is destroyed.
    EventSubscription m_SettingsChangedSubscription;
    EventSubscription m_PreferencesRepaired;
    EventSubscription m_KeyboardLayoutChanged;
};

class AnimationTimelinePanel final : public AnimationWindowPanel
{
public:
    AnimationTimelinePanel();
};

class AnimationClipEditorPanel final : public AnimationWindowPanel
{
public:
    AnimationClipEditorPanel();
};

} // namespace GameEngine
