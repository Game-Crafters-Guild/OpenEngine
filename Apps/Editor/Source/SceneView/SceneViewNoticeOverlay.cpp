#include "SceneView/SceneViewNoticeOverlay.h"

#include "ECS/Entity.h"
#include "EditorContext.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/StyleUtil.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
// A notice of up to about ten words shows for four seconds. Each further character adds the time that a reader needs
// for it, at 250 words in a minute.
constexpr std::chrono::milliseconds kShortNoticeDuration{4000};
constexpr std::size_t kShortNoticeLength = 60;
constexpr std::chrono::milliseconds kReadingTimePerCharacter{40};

std::chrono::milliseconds ReadingTimeOf(std::string_view text)
{
    const auto further =
        static_cast<std::chrono::milliseconds::rep>(text.size() - std::min(text.size(), kShortNoticeLength));
    return kShortNoticeDuration + kReadingTimePerCharacter * further;
}

// The notice raised last. Serial counts the notices raised, so the overlay restarts the banner
// for a notice with the same text as the one before it. OnAction is empty for a notice with no button.
// DialogTitle is set only for a notice that goes to the dialog when no Scene View is on screen.
struct RaisedNotice
{
    std::string Text;
    std::string ActionLabel;
    std::string ActionTooltip;
    std::function<void()> OnAction;
    std::string DialogTitle;
    std::string DismissLabel; // of that dialog
    std::chrono::milliseconds Duration{};
    // Duration after the first update of the overlay that finds the notice. Empty before that update.
    std::optional<std::chrono::steady_clock::time_point> Until;
    uint64_t Serial = 0;
};

RaisedNotice& Raised()
{
    static RaisedNotice s_Raised;
    return s_Raised;
}

// A notice that waits for an answer. Text is empty while it does not wait.
struct StandingNotice
{
    std::string Text;
    SceneViewNoticeAction First;
    SceneViewNoticeAction Second;
    std::string DialogTitle; // of a new one that can go to the dialog
};

// The standing notices by SceneViewStandingNoticeKind. Serial counts the calls that changed one of them.
struct StandingNotices
{
    std::array<StandingNotice, static_cast<size_t>(SceneViewStandingNoticeKind::Count)> Notices;
    uint64_t Serial = 0;

    StandingNotice& Of(SceneViewStandingNoticeKind kind) { return Notices[static_cast<size_t>(kind)]; }
};

StandingNotices& Standing()
{
    static StandingNotices s_Standing;
    return s_Standing;
}

// The standing notice that shows; Count while none waits.
SceneViewStandingNoticeKind ShownStandingNotice()
{
    const auto& notices = Standing().Notices;
    const auto shown = std::ranges::find_if(notices, [](const StandingNotice& notice) { return !notice.Text.empty(); });
    return static_cast<SceneViewStandingNoticeKind>(shown - notices.begin());
}

bool HasFirstAction(const StandingNotice& notice)
{
    return !notice.First.Label.empty() && (!notice.First.IsShown || notice.First.IsShown());
}

// False when no standing notice shows, or when the one that shows has no first button now.
bool IsFirstActionShown()
{
    const SceneViewStandingNoticeKind shown = ShownStandingNotice();
    return shown != SceneViewStandingNoticeKind::Count && HasFirstAction(Standing().Of(shown));
}

// Takes the new standing notice that the dialog shows when no Scene View is on screen. Its DialogTitle is empty when
// there is none.
StandingNotice TakeNoticeForDialog()
{
    auto& notices = Standing().Notices;
    const auto isNew = [](const StandingNotice& notice) { return !notice.DialogTitle.empty(); };
    const auto found = std::ranges::find_if(notices, isNew);
    if (found == notices.end())
        return {};
    StandingNotice taken = *found;
    if (!taken.First.DismissLabel.empty())
        taken.Second = {.Label = taken.First.DismissLabel};
    if (!HasFirstAction(taken))
        taken.First = {};
    found->DialogTitle.clear();
    return taken;
}

// A button's click runs a copy of the action, so an action that replaces the notice does not destroy itself.
void InvokeStandingAction(SceneViewStandingNoticeKind kind, bool first)
{
    const StandingNotice& standing = Standing().Of(kind);
    const std::function<void()> action = first ? standing.First.OnAction : standing.Second.OnAction;
    if (action)
        action();
}

ShowNoticeDialog& NoticeDialog()
{
    static ShowNoticeDialog s_Dialog;
    return s_Dialog;
}

// Hides the notice raised last and drops its button's action.
void DropRaisedNotice()
{
    RaisedNotice& raised = Raised();
    raised.OnAction = {};
    raised.Until = std::chrono::steady_clock::time_point::min();
}

// The button's click: the notice goes away, then the action runs.
void InvokeRaisedAction()
{
    const std::function<void()> action = std::move(Raised().OnAction);
    DropRaisedNotice();
    if (action)
        action();
}

// The notice control shows the raised notice with a button while `showsRaised`, else the first standing notice.
void ShowActionNotice(EditorUI::InspectorNotice& notice, bool showsRaised)
{
    const RaisedNotice& raised = Raised();
    const SceneViewStandingNoticeKind shown = ShownStandingNotice();
    const bool showsStanding = shown != SceneViewStandingNoticeKind::Count;
    if (showsRaised)
    {
        notice.SetText(raised.Text);
        notice.SetAction(raised.ActionLabel, raised.ActionTooltip, InvokeRaisedAction);
        notice.SetSecondAction({}, {}, {});
    }
    else if (showsStanding)
    {
        const StandingNotice& standing = Standing().Of(shown);
        const bool hasFirst = HasFirstAction(standing);
        const SceneViewNoticeAction& leading = hasFirst ? standing.First : standing.Second;
        const SceneViewNoticeAction other = hasFirst ? standing.Second : SceneViewNoticeAction{};
        notice.SetText(standing.Text);
        notice.SetAction(leading.Label, leading.Tooltip,
                         [shown, hasFirst]() { InvokeStandingAction(shown, hasFirst); });
        notice.SetSecondAction(other.Label, other.Tooltip, [shown]() { InvokeStandingAction(shown, false); });
    }
    UIUtil::SetShown(notice, showsRaised || showsStanding);
}
} // namespace

void ShowSceneViewNotice(std::string text)
{
    RaisedNotice& raised = Raised();
    raised.Text = std::move(text);
    raised.ActionLabel.clear();
    raised.ActionTooltip.clear();
    raised.OnAction = {};
    raised.DialogTitle.clear();
    raised.Duration = ReadingTimeOf(raised.Text);
    raised.Until.reset();
    ++raised.Serial;
}

void ShowSceneViewNoticeOrDialog(std::string title, std::string text, SceneViewNoticeAction action)
{
    if (action.OnAction)
        ShowSceneViewNoticeWithAction(std::move(text), std::move(action.Label), std::move(action.Tooltip),
                                      std::move(action.OnAction));
    else
        ShowSceneViewNotice(std::move(text));
    Raised().DialogTitle = std::move(title);
    Raised().DismissLabel = std::move(action.DismissLabel);
}

void SetSceneViewNoticeDialog(ShowNoticeDialog show)
{
    NoticeDialog() = std::move(show);
}

void ShowSceneViewNoticeWithAction(std::string text, std::string actionLabel, std::string actionTooltip,
                                   std::function<void()> onAction)
{
    RaisedNotice& raised = Raised();
    raised.Text = std::move(text);
    raised.ActionLabel = std::move(actionLabel);
    raised.ActionTooltip = std::move(actionTooltip);
    raised.OnAction = std::move(onAction);
    raised.DialogTitle.clear();
    raised.Duration = std::max<std::chrono::milliseconds>(kSceneViewActionNoticeDuration, ReadingTimeOf(raised.Text));
    raised.Until.reset();
    ++raised.Serial;
}

void ShowSceneViewStandingNotice(SceneViewStandingNoticeKind kind, std::string text, SceneViewNoticeAction first,
                                 SceneViewNoticeAction second, std::string dialogTitle)
{
    Standing().Of(kind) = {std::move(text), std::move(first), std::move(second), std::move(dialogTitle)};
    ++Standing().Serial;
}

void ClearSceneViewStandingNotice(SceneViewStandingNoticeKind kind)
{
    if (Standing().Of(kind).Text.empty())
        return;
    Standing().Of(kind) = {};
    ++Standing().Serial;
}

SceneViewNoticeOverlay::SceneViewNoticeOverlay(const EditorContext& context)
    : m_Context(context)
{
}

void SceneViewNoticeOverlay::Present(ViewOverlayView view, UIElement& layer, const ViewOverlayCamera& /*camera*/)
{
    if (view != ViewOverlayView::Scene)
        return;
    auto banner = std::make_unique<Label>();
    banner->AddClass("view-overlay-banner");
    banner->AddClass("scene-view-notice");
    UIUtil::SetShown(*banner, false);
    auto actionNotice =
        std::make_unique<EditorUI::InspectorNotice>(std::string(), EditorUI::InspectorNotice::Kind::Information);
    actionNotice->AddClass("inspector-notice-opaque");
    actionNotice->AddClass("scene-view-action-notice");
    UIUtil::SetShown(*actionNotice, false);
    m_Views.push_back({UIElement::MakeWeakRef(banner.get()), UIElement::MakeWeakRef(actionNotice.get())});
    layer.AddChild(std::move(banner));
    layer.AddChild(std::move(actionNotice));
    m_ShownSerial = 0;
    m_ShownStandingSerial = 0;
    m_Visible = false;
}

void SceneViewNoticeOverlay::Update()
{
    UpdateAt(std::chrono::steady_clock::now());
}

void SceneViewNoticeOverlay::UpdateAt(std::chrono::steady_clock::time_point now)
{
    std::erase_if(m_Views, [](const View& shown) { return !shown.Banner.Get() || !shown.ActionNotice.Get(); });
    // A scene change clears the world and starts a new handle run. A notice drawn before it, and its
    // button, belong to the scene that is gone. A notice raised after the change stays.
    if (m_Context.World)
    {
        const uint64_t epoch = m_Context.World->GetEntityHandleEpoch();
        if (m_WorldHandleEpoch && *m_WorldHandleEpoch != epoch && Raised().Serial == m_ShownSerial)
            DropRaisedNotice();
        m_WorldHandleEpoch = epoch;
    }
    // A new notice that no Scene View can show goes to the dialog, when one is set. When a standing notice is new too,
    // its text follows there, and it waits for the Scene View with its buttons.
    const bool isRaisedForDialog = Raised().Serial != m_ShownSerial && !Raised().DialogTitle.empty();
    const StandingNotice standingForDialog = TakeNoticeForDialog();
    const bool canUseDialog =
        (isRaisedForDialog || !standingForDialog.DialogTitle.empty()) && NoticeDialog() && !IsAnyViewOnScreen();
    if (canUseDialog && !isRaisedForDialog)
        NoticeDialog()(standingForDialog.DialogTitle, standingForDialog.Text, standingForDialog.First,
                       standingForDialog.Second);
    if (canUseDialog && isRaisedForDialog)
    {
        RaisedNotice& handedOver = Raised();
        const SceneViewNoticeAction action{handedOver.ActionLabel, handedOver.ActionTooltip,
                                           std::move(handedOver.OnAction)};
        DropRaisedNotice();
        const std::string text =
            standingForDialog.Text.empty() ? handedOver.Text : handedOver.Text + " " + standingForDialog.Text;
        NoticeDialog()(handedOver.DialogTitle, text, action, {.Label = handedOver.DismissLabel});
    }
    RaisedNotice& raised = Raised();
    if (raised.Serial != 0 && !raised.Until)
        raised.Until = now + raised.Duration;
    const StandingNotices& standing = Standing();
    const bool visible = raised.Until && now < *raised.Until;
    const bool hasFirstAction = IsFirstActionShown();
    if (visible == m_Visible && raised.Serial == m_ShownSerial && standing.Serial == m_ShownStandingSerial &&
        hasFirstAction == m_HasFirstAction)
        return;
    m_Visible = visible;
    m_HasFirstAction = hasFirstAction;
    m_ShownSerial = raised.Serial;
    m_ShownStandingSerial = standing.Serial;
    const bool withAction = static_cast<bool>(raised.OnAction);
    for (const View& shown : m_Views)
    {
        Label* banner = shown.Banner.Get();
        banner->SetText(raised.Text);
        UIUtil::SetShown(*banner, visible && !withAction);
        ShowActionNotice(*shown.ActionNotice.Get(), visible && withAction);
    }
}

bool SceneViewNoticeOverlay::IsAnyViewOnScreen() const
{
    // An inactive dock tab keeps its owner but does not reach the root, so the lookup does not find it.
    return std::any_of(m_Views.begin(), m_Views.end(), [](const View& shown) {
        const Label* banner = shown.Banner.Get();
        const UIManager* owner = banner ? banner->GetOwnerManager() : nullptr;
        return owner && owner->FindElementByInstanceId(banner->GetInstanceId()) == banner;
    });
}

} // namespace GameEngine::Editor
