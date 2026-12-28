#pragma once

#include "Panels/Scribe/ScribeDocument.h"
#include "UI/AssetBoundDockPanel.h"
#include "UI/UIManagerRef.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine
{
class Button;
class ConfirmActionModal;
class FloatField;
class Label;
class SaveSceneChangesModal;
class ScrollView;
struct UIEvent;
} // namespace GameEngine

namespace GameEngine::EditorUI
{
class FloatRangeField;
class InspectorNotice;
}

namespace GameEngine::Editor
{
class ScribeWorkspace;
class UndoRedoService;

/// The dock id of the Scribe panel.
inline constexpr const char* kScribePanelId = "Scribe";

/// The Scribe panel: an outline of the state-tree program file (.scribe) that the workspace shows.
/// The selected row's fields edit in place, one undo step per edit, and Save writes the file.
/// Each refusal shows as a badge on the row that it names. The notice gives the first refusal with its fix,
/// or only the count of refusals in a narrow panel.
class ScribePanel final : public AssetBoundDockPanel
{
  public:
    /// Registers the panel, the opener of state-tree program files (.scribe) and the folder menu's
    /// Create > AI Program item. An open of a program file shows it in the panel; a create takes one step on
    /// `undo`. The names of the program are checked against AIECS::AiRegistry::Get().
    static void Register(UndoRedoService* undo);

    explicit ScribePanel(std::shared_ptr<ScribeWorkspace> workspace);
    ~ScribePanel() override;

    /// The program shown; null when no file is open.
    const std::shared_ptr<ScribeDocument>& GetDocument() const;
    /// Builds the panel again when the file, the program or the selection changed. Runs on the UI's
    /// periodic refresh.
    void Refresh();

    void OnOwnerManagerChanged(UIManager* owner) override;
    void OnPostLayout() override;

  private:
    // What a Save does after it writes the file or fails.
    enum class AfterSave
    {
        Stay,
        OpenPending,
    };

    using FloatEdit = std::function<void(ScribeDocument& document, float32 value, ScribeDocument::Phase phase)>;
    using RangeEdit =
        std::function<void(ScribeDocument& document, float32 first, float32 second, ScribeDocument::Phase phase)>;

    struct RowKey
    {
        ScribeOutlineRow::Kind RowKind = ScribeOutlineRow::Kind::State;
        uint16 State = ScribeOutlineRow::kNoState;
        uint16 Item = 0;
        // The stable id of State, so that the selection follows its state when an add, a remove, an undo or a redo
        // moves the state's index. Select sets it.
        uint32 StateId = 0;
    };

    void OnLayoutBound() override;
    void OnLayoutReconciled() override;
    void BindElements();
    void Build();
    void RequestBuild();
    void BuildOutline(UIElement& content);
    void BuildDetails(UIElement& details);
    // Shows the heading of the layout over the fields of `row`: the state that holds the row, the kind word in the
    // muted tone and the name. Null hides it.
    void ShowHeading(const ScribeOutlineRow* row);
    void AddStateFields(UIElement& details, uint16 state);
    void AddOptionFields(UIElement& details, uint16 state);
    void AddUtilityFields(UIElement& details, uint16 state);
    void AddConsiderationFields(UIElement& details, uint16 state, uint16 consideration);
    // The Event field of the transition of `row`. A transition with another trigger gets a hint, except on a refused
    // row, which shows only its fix.
    void AddTransitionEventField(UIElement& details, const ScribeOutlineRow& row);
    // A field that shows each drag step and typed value through `edit` as a preview, and commits at the end.
    // A field that takes no value below `minimum`, also in a drag.
    std::unique_ptr<FloatField> MakeFloatEdit(float value, float minimum, FloatEdit edit);
    // A Range row that shows each drag step and typed value of either end through `edit` as a preview, and commits
    // both ends at the end. Its two values have the ids that keep the focus across a build of the fields.
    std::unique_ptr<EditorUI::FloatRangeField> MakeRangeEdit(float first, float second, RangeEdit edit);
    // Shows the preview of a field that the user drags: the outline and the header build again, the fields stay.
    void ShowPreview();
    // The Add Consideration action of the option of `state`, in its own action row. While the game registers no
    // input, the action is off and a line under it gives the reason and the fix.
    void AddConsiderationAction(UIElement& details, uint16 state);
    // Adds a consideration that reads `input` to the option of `state` and selects its row.
    void AddConsideration(uint16 state, const std::string& input);
    // Add Child State and Remove State of `state`, each in its own action row. An action that the state cannot take is
    // off, and a line under it gives the reason.
    void AddStateActions(UIElement& details, uint16 state);
    // Adds a child state to `parent`, selects it and gives its Name field the focus with the whole name selected.
    void AddChildState(uint16 parent);
    // Removes `state` and the states under it, then selects the next sibling, else the one before, else the parent.
    // A line over the heading of the fields says what went until the next edit or selection.
    void RemoveState(uint16 state);
    // The Remove State shortcut on the outline removes the selected state.
    void OnOutlineKey(UIEvent& event);
    void FocusOutline();
    // Points the selection at the index that its state's stable id has now; clears it when no state has the id.
    void FollowSelectedState();
    // Fits the texts of each outline row in its width after a layout, and gives the row its tooltip: the whole row
    // when a text of the row is cut, the name in the file of a captioned input, and the refusal of a refused row. A
    // row with none of them has no tooltip.
    void UpdateRowTexts();
    void Select(RowKey key);
    void SaveDocument(AfterSave after);
    void WriteDocument(AfterSave after);
    void EndSave(AfterSave after, const std::string& error);
    void ConfirmSaveWithRefusal(AfterSave after);
    void ConfirmPendingOpen();
    void CancelPendingOpen();
    void RevealSelectedRow();
    // The notice: the open and save errors, then the refused rows by cause; `narrow` gives their count alone.
    std::string NoticeText(bool narrow) const;
    void ShowNotice();
    bool IsSelected(const ScribeOutlineRow& row) const;
    // True when the details show: the fields of the selected row, or the hint to select one. A program that has only
    // its root state and no selection shows the start notice in their place.
    bool ShowsDetails(const ScribeDocument* document) const;

    std::shared_ptr<ScribeWorkspace> m_Workspace;
    std::vector<ScribeOutlineRow> m_Rows;
    RowKey m_Selected;
    std::weak_ptr<const ScribeDocument> m_ShownDocument;
    uint64 m_ShownVersion = ~uint64{0};
    std::filesystem::path m_ShownPath; // a rename changes it, and no version
    uint64 m_ShownNamesVersion = ~uint64{0};
    // Why the last Save failed, with the fix; empty after a Save that wrote the file.
    std::string m_SaveError;
    bool m_SaveWaitsForAnswer = false; // the question about a file that changed on disk shows
    bool m_NeedsBuild = true;
    // Set by a build that shows a selected row: the next layout scrolls the row into view.
    bool m_RevealSelectedRow = false;
    // Set by a layout narrower than the notice breakpoint: the notice gives the count of refusals alone.
    bool m_NarrowNotice = false;
    // Set by a build of the outline: the next layout fits the rows' texts and gives the rows their tooltips.
    bool m_RowTextsStale = true;
    // The outline width in logical pixels at the last fit of the rows' texts; a new width fits them again.
    float m_RowTextsWidth = -1.0f;
    // Set by Add Child State: the next build gives the new state's Name field the focus.
    bool m_FocusNewStateName = false;
    // What the last Remove State removed, and the document version after it. The line shows while the version stays;
    // a selection clears it.
    std::string m_RemovedText;
    uint64 m_RemovedVersion = 0;

    WeakRef<Label> m_FileName;
    WeakRef<Label> m_DirtyMark;
    WeakRef<Button> m_SaveButton;
    WeakRef<Label> m_Empty;
    WeakRef<Label> m_Notice;
    // The start notice of the layout: shown while the program has only its root state.
    WeakRef<EditorUI::InspectorNotice> m_Start;
    // The line of the layout that says what the last Remove State removed.
    WeakRef<EditorUI::InspectorNotice> m_Removed;
    WeakRef<ScrollView> m_OutlineScroll;
    WeakRef<UIElement> m_OutlineContent;
    WeakRef<UIElement> m_SelectedRow;
    WeakRef<UIElement> m_Details;
    // The part of the details that a build replaces: the fields of the selected row, or the hint.
    WeakRef<UIElement> m_DetailsFields;
    WeakRef<UIElement> m_Heading;
    WeakRef<Label> m_HeadingHolder;
    WeakRef<Label> m_HeadingKind;
    WeakRef<Label> m_HeadingName;
    WeakRef<ConfirmActionModal> m_SaveConfirm;
    WeakRef<SaveSceneChangesModal> m_OpenConfirm;

    UIManagerRef m_RefreshManager;
    uint64_t m_RefreshToken = 0;
};

} // namespace GameEngine::Editor
