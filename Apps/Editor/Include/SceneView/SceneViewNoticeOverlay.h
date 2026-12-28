#pragma once

#include "UI/UIElement.h"
#include "UI/ViewOverlay/ViewOverlay.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine
{
class Label;
struct EditorContext;
namespace EditorUI
{
class InspectorNotice;
} // namespace EditorUI
} // namespace GameEngine

namespace GameEngine::Editor
{

/// Shows `text` along the top of the Scene View for the time that a reader needs, replacing a notice shown now:
/// why an action the user just took did nothing, and what to do instead. Main thread only.
void ShowSceneViewNotice(std::string text);

/// The shortest time that a notice with a button stays after ShowSceneViewNoticeWithAction. It is longer than for a
/// notice without a button, so the user can reach the button.
inline constexpr std::chrono::seconds kSceneViewActionNoticeDuration{10};

/// Shows `text` with a button, `actionLabel`, that calls `onAction` and hides the notice, for
/// kSceneViewActionNoticeDuration, or longer for a long text. Main thread only.
void ShowSceneViewNoticeWithAction(std::string text, std::string actionLabel, std::string actionTooltip,
                                   std::function<void()> onAction);

/// One button of a notice: its label, its tooltip and what a click does.
struct SceneViewNoticeAction
{
    std::string Label;
    std::string Tooltip;
    std::function<void()> OnAction;
    /// For the first button of a standing notice: it shows only while this is true. Empty: always.
    std::function<bool()> IsShown;
    /// The label of the button that closes the dialog. Empty: "Cancel" for ShowSceneViewNoticeOrDialog, and the second
    /// button for a standing notice. Give one when the action of that button must not run at a close with Escape.
    std::string DismissLabel;
};

/// Shows `text` as ShowSceneViewNotice does, or ShowSceneViewNoticeWithAction when `action` has an OnAction, while a
/// Scene View is on screen. When none is (another tab is in front of it, or no Scene View is open), the dialog that
/// SetSceneViewNoticeDialog sets shows `text` under `title`, so the user sees the notice in every layout. Main thread
/// only.
void ShowSceneViewNoticeOrDialog(std::string title, std::string text, SceneViewNoticeAction action = {});

/// What a standing notice is about. While more than one waits, the Scene View shows the first in this order.
enum class SceneViewStandingNoticeKind : uint8_t
{
    ChangedSceneFile, // another program changed the file of the open scene
    ReloadedScene,    // the open scene loaded again after such a change
    KeptBackup,       // autosaved changes of the startup scene wait for an answer
    NotInTrash,       // deleted files that only an undo brings back
    BrokenSettings,   // a settings file waits for a repair
    Count
};

/// Shows `text` with two buttons, or one when `second` is empty, in the Scene View until ClearSceneViewStandingNotice: a
/// question that waits for the user's answer. A scene change does not hide it, and a notice with a button shows in its
/// place only for that notice's time. A click runs the button's action; the owner then clears or replaces the notice.
/// With a `dialogTitle`, the new notice shows also in the dialog of ShowSceneViewNoticeOrDialog when no Scene View is
/// on screen, with the same two buttons, or the first one and its DismissLabel. Main thread only.
void ShowSceneViewStandingNotice(SceneViewStandingNoticeKind kind, std::string text, SceneViewNoticeAction first,
                                 SceneViewNoticeAction second, std::string dialogTitle = {});

/// Hides the notice that ShowSceneViewStandingNotice shows for `kind`. Main thread only.
void ClearSceneViewStandingNotice(SceneViewStandingNoticeKind kind);

/// Shows a notice in a dialog. `action` has no OnAction for a notice without a button. `close`, which can be empty,
/// runs when the user closes the dialog without that button.
using ShowNoticeDialog = std::function<void(const std::string& title, const std::string& text,
                                            const SceneViewNoticeAction& action, const SceneViewNoticeAction& close)>;

/// Sets the dialog that shows a notice when no Scene View is on screen; an empty function removes it. The owner of the
/// dialog removes it before the dialog goes away. Main thread only.
void SetSceneViewNoticeDialog(ShowNoticeDialog show);

/// Draws the notice ShowSceneViewNotice raised, a banner in the Scene View's overlay layer, or the
/// shared notice control with its button for ShowSceneViewNoticeWithAction. Hidden once its time is up,
/// and when the scene changes. The standing notice shows in the notice control whenever no notice with a button does.
class SceneViewNoticeOverlay final : public ViewOverlay
{
  public:
    explicit SceneViewNoticeOverlay(const EditorContext& context);

    void Present(ViewOverlayView view, UIElement& layer, const ViewOverlayCamera& camera) override;
    void Update() override;

    /// Update at the time `now`. The time of a notice starts here, so a long frame after the raise takes nothing of it.
    void UpdateAt(std::chrono::steady_clock::time_point now);

  private:
    // The two elements of one Scene View viewport: the banner for a notice without a button, and the
    // shared notice control for a notice with buttons.
    struct View
    {
        UIElement::WeakRef<Label> Banner;
        UIElement::WeakRef<EditorUI::InspectorNotice> ActionNotice;
    };


    // True when the banner of a view reaches its window's root, so the Scene View tab is in front.
    bool IsAnyViewOnScreen() const;

    const EditorContext& m_Context;
    std::vector<View> m_Views;
    // The world's handle run at the last update. A scene change starts a new one.
    std::optional<uint64_t> m_WorldHandleEpoch;
    uint64_t m_ShownSerial = 0;
    uint64_t m_ShownStandingSerial = 0;
    bool m_Visible = false;
    bool m_HasFirstAction = false; // of the standing notice
};

} // namespace GameEngine::Editor
