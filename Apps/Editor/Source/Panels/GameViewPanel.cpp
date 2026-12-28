#include "Panels/GameViewPanel.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "AssetCore/AssetTypes.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "EditorPanelIds.h"
#include "Logger/Logger.h"
#include "UI/Assets/UILayoutAsset.h"
#include "UI/Assets/UIStyleAsset.h"
#include "UI/Controls/Label.h"
#include "UI/Layout/Docking.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UiDispatcher.h"
#include "UI/ViewOverlay/ViewOverlayHost.h"
#include "UI/StyleProperties.h"

#include <algorithm>
#include <cmath>

namespace GameEngine
{
namespace
{
// True while the viewport holds the editor pointer for a press. The manager keeps the
// capture by element id, and the viewport's id is unique in its panel.
bool ViewportHoldsPointer(const UIElement& viewport)
{
    const UIManager* ui = viewport.GetOwnerManager();
    return ui && ui->IsMouseCaptured() && !viewport.GetId().empty() && ui->GetCaptureId() == viewport.GetId();
}

// The viewport takes the editor pointer for the whole press, as the Scene View does. A
// captured press moves no focus at its release, so the press gives the viewport the focus
// here: the view then holds the keyboard, and keys during play reach the game first.
void HoldPointerForPress(UIElement& viewport, UIEvent& press)
{
    press.Capture(&viewport);
    if (UIManager* ui = viewport.GetOwnerManager())
        ui->SetFocusById(viewport.GetId());
}
} // namespace

GameViewPanel::GameViewPanel()
    : DockPanel("Game View")
{
    // A .uxml hot reload can destroy and re-create the viewport and the overlay label
    // under this panel; re-resolve them from the reconciled subtree.
    RegisterEventHandler(kEventLayoutReconciled,
                         [this](UIEvent&)
                         {
                             RefreshElementPointers();
                             SetNoCameraOverlayVisible(m_NoCameraOverlayVisible);
                         });
}

GameViewPanel::~GameViewPanel()
{
    // The pending asset callbacks capture this panel; withdraw them before it goes
    // away (destroying an AssetLoadHandle does not).
    if (m_LayoutLoadHandle)
        m_LayoutLoadHandle->Cancel();
    if (m_PanelStyleLoadHandle)
        m_PanelStyleLoadHandle->Cancel();

    ClearViewportPointerHandlers();
    CancelViewportPointer();
}

bool GameViewPanel::HoldsKeyboard() const
{
    const UIElement* viewport = m_PointerViewport.Get();
    const UIManager* ui = viewport ? viewport->GetOwnerManager() : nullptr;
    if (!ui || viewport->GetId().empty() || ui->GetFocusedElementId() != viewport->GetId())
        return false;
    // An editor element that holds the pointer (a slider drag) keeps its keys, Escape among them.
    return !ui->IsMouseCaptured() || ui->GetCaptureId() == viewport->GetId();
}

bool GameViewPanel::IsUnderPointer() const
{
    const UIElement* viewport = m_PointerViewport.Get();
    const UIManager* ui = viewport ? viewport->GetOwnerManager() : nullptr;
    if (!ui)
        return false;
    if (ui->IsMouseCaptured())
        return ViewportHoldsPointer(*viewport);
    const Mathematics::Vector2 pointer = ui->GetMousePosition();
    const UIElement* element = ui->FindPointerTargetAt(pointer.x, pointer.y);
    while (element && element != viewport)
        element = element->GetParent();
    return element != nullptr;
}

void GameViewPanel::ClearViewportPointerHandlers()
{
    if (auto* viewport = m_PointerViewport.Get())
        for (const auto token : m_PointerTokens)
            viewport->UnregisterEventHandler(token);
    m_PointerTokens = {};
    m_PointerViewport = {};
}

void GameViewPanel::SetPointerCallbacks(PointerCallback position, PointerButtonCallback button)
{
    CancelViewportPointer();
    m_PointerSink = position
        ? std::make_shared<PointerSink>(PointerSink{std::move(position), std::move(button), 0})
        : nullptr;
}

void GameViewPanel::ClearPointerCallback()
{
    if (m_PointerSink)
    {
        ++m_PointerSink->Generation;
        m_PointerSink->Callback = {};
    }
    m_PointerSink.reset();
}

void GameViewPanel::CancelViewportPointer()
{
    if (m_PointerSink)
    {
        ++m_PointerSink->Generation;
        ForwardViewportPointer(false, 0.0f, 0.0f, 0);
    }
}

UI::IUiDispatcher* GameViewPanel::PointerDispatcher()
{
    if (auto* owner = GetOwnerManager())
        m_PointerDispatchOwner = UIManagerRef(owner);
    // A detached source can still terminate its delivered gesture on its last
    // live manager.
    UIManager* dispatchOwner = m_PointerDispatchOwner.Get();
    return dispatchOwner ? dispatchOwner->GetDispatcher() : nullptr;
}

void GameViewPanel::ForwardViewportPointer(bool over, float x, float y, int mods)
{
    if (!m_PointerSink)
        return;
    auto* dispatcher = PointerDispatcher();
    if (!dispatcher)
        return;
    const auto sink = m_PointerSink;
    const uint64_t generation = sink->Generation;
    // A second UIManager must not dispatch inside the editor's active bubble:
    // its scratch chain is shared. The existing dispatcher drains after that
    // bubble, before OnMouseButton returns; no render boundary samples the edges.
    // Capture values and the owned sink only, never the panel/viewport/controller.
    dispatcher->Post([sink, generation, over, x, y, mods] {
        if (sink->Generation == generation && sink->Callback)
            sink->Callback(over, x, y, mods);
    });
}

void GameViewPanel::ForwardViewportButton(int button, bool pressed, int mods)
{
    if (!m_PointerSink)
        return;
    auto* dispatcher = PointerDispatcher();
    if (!dispatcher)
        return;
    // Posted like a position, for the same reason, on the same sink and generation:
    // a revoke drops a queued button edge with it.
    const auto sink = m_PointerSink;
    const uint64_t generation = sink->Generation;
    dispatcher->Post([sink, generation, button, pressed, mods] {
        if (sink->Generation == generation && sink->ButtonCallback)
            sink->ButtonCallback(button, pressed, mods);
    });
}

void GameViewPanel::PrepareForFirstMount(UIManager* ui)
{
    // Nothing left to drive once the layout attempt is settled — applied or terminally
    // failed — and the stylesheet is on.
    if (!ui || ((m_BindApplied || m_BindFailed) && m_StyleApplied))
        return;

    m_PreMountManager = UIManagerRef(ui);

    // Inactive dock tabs are not mounted and therefore do not receive
    // OnPostLayout. Bind their cached assets during the hidden render warmup so
    // activating the tab does not expose an empty panel for its first frame.
    LoadBindAttachLayoutAndStyle(ui);
    RefreshElementPointers();
    SetNoCameraOverlayVisible(m_NoCameraOverlayVisible);
}

void GameViewPanel::OnMountVisibilityChanged(bool isVisible)
{
    // Dock activation assigns the owner manager before this notification. Bind
    // the cached layout during the mount swap so the first visible frame already
    // contains the viewport; OnPostLayout remains the async-load fallback.
    // Goes straight to the load so only the queued action releases the latch on
    // a detached panel — this entry never queued one.
    if (!isVisible)
    {
        CancelViewportPointer();
        return;
    }
    if (UIManager* ui = GetOwnerManager())
        LoadBindAttachLayoutAndStyle(ui);
}

void GameViewPanel::OnPostLayout()
{
    if (m_BindApplied || m_BindPending || m_BindFailed)
        return;
    if (!GetOwnerManager())
        return;

    m_BindPending = true;
    // A dropped action never runs, so it would never release the latch: release it here
    // instead and let the next laid-out frame try again.
    if (!this->PostAction([this]()
                          { this->BindFromAssetsDeferred(); }))
        m_BindPending = false;
}

void GameViewPanel::BindFromAssetsDeferred()
{
    UIManager* ui = GetOwnerManager();
    if (!ui)
    {
        // Detached between scheduling and draining: transient, so release the
        // latch and let the next laid-out frame schedule a fresh attempt.
        m_BindPending = false;
        return;
    }

    // m_BindPending stays set: LoadBindAttachLayoutAndStyle hands it to the async
    // load, whose completion is what resolves it — and is also where the element
    // pointers and the overlay state get applied, since the UXML children exist
    // only then.
    LoadBindAttachLayoutAndStyle(ui);
}

void GameViewPanel::MarkBindFailed(std::string_view reason)
{
    m_BindPending = false;
    m_BindFailed = true;
    Logger::Log::Error(
        "GameViewPanel: layout bind failed ({}). The panel stays unbound; "
        "check that UI/panels/GameViewPanel.uxml is staged under the editor asset mount.",
        reason);
}

void GameViewPanel::LoadBindAttachLayoutAndStyle(UIManager* ui)
{
    auto& am = EngineCore::GetInstance().GetAssetManager();
    const std::filesystem::path layoutAssetPath = std::filesystem::path("UI") / "panels" / "GameViewPanel.uxml";
    const std::filesystem::path styleAssetPath = std::filesystem::path("UI") / "panels" / "GameViewPanel.css";

    const GUID layoutGuid = am.ResolveAssetGuid(layoutAssetPath, GameEngine::kAssetSourceAliasEditor);
    const GUID styleGuid = am.ResolveAssetGuid(styleAssetPath, GameEngine::kAssetSourceAliasEditor);

    // Entered from three places and once per frame from the warmup, so the arm below is
    // itself the once-guard: it runs while no attempt has started, and every exit it takes
    // either applies the bind, fails it terminally, or hands m_BindPending to the load.
    if (!m_BindApplied && !m_BindFailed && !m_LayoutLoadHandle)
    {
        if (layoutGuid.IsNull())
        {
            MarkBindFailed("the layout guid did not resolve from the editor asset source");
        }
        else if (auto layoutAsset = am.GetAsset(layoutGuid);
                 layoutAsset && layoutAsset->GetType() == AssetType::UILayout)
        {
            // Already cached — bind now so an activating tab never shows an empty frame.
            if (!ui->BindLayoutToSubtreeChildrenFromAsset(
                    this, *static_cast<UILayoutAsset*>(layoutAsset.get())))
            {
                MarkBindFailed("binding the layout into the panel subtree was rejected");
            }
            else
            {
                m_BindApplied = true;
                m_BindPending = false;
                RefreshElementPointers();
                SetNoCameraOverlayVisible(m_NoCameraOverlayVisible);
            }
        }
        else
        {
            // The load is the rest of this attempt; its completion resolves the latch.
            m_BindPending = true;
            m_LayoutLoadHandle = std::make_unique<AssetLoadHandle>(am.LoadAsset(
                layoutGuid,
                         [this, post = GetPostHandle(), layoutGuid](Result<SharedPtr<Asset>, AssetError> r)
                         {
                             // The load completes on a worker; every latch mutation below
                             // runs on the UI thread through PostAction.
                             const bool loaded = r.IsOk() && r.Value() &&
                                                 r.Value()->GetType() == AssetType::UILayout;
                             post.Post([this, layoutGuid, loaded]()
                                              {
                                                  if (!loaded)
                                                      return MarkBindFailed("the layout asset did not load");
                                                  UIManager* ui2 = GetOwnerManager();
                                                  if (!ui2)
                                                      ui2 = m_PreMountManager.Get();
                                                  if (!ui2 || m_BindApplied)
                                                  {
                                                      m_BindPending = false;
                                                      return;
                                                  }
                                                  auto& am2 = EngineCore::GetInstance().GetAssetManager();
                                                  auto a2 = am2.GetAsset(layoutGuid);
                                                  if (!a2 || a2->GetType() != AssetType::UILayout)
                                                      return MarkBindFailed("the loaded layout asset is not a UILayout");
                                                  if (!ui2->BindLayoutToSubtreeChildrenFromAsset(
                                                          this, *static_cast<UILayoutAsset*>(a2.get())))
                                                      return MarkBindFailed("binding the layout into the panel subtree was rejected");

                                                  m_BindApplied = true;
                                                  m_BindPending = false;
                                                  // Now that the layout is actually bound, refresh pointers and
                                                  // apply any deferred visibility state (e.g. camera already exists).
                                                  RefreshElementPointers();
                                                  SetNoCameraOverlayVisible(m_NoCameraOverlayVisible);
                                              });
                         }, AssetLoadPriority::High));
        }
    }

    // The stylesheet is independent of the layout: a panel that fails to bind its .uxml
    // still wants its own styles on the root. m_PanelStyleLoadHandle is this arm's
    // once-guard; a style that never arrives leaves the panel usable, not wedged.
    if (!styleGuid.IsNull() && !m_StyleApplied)
    {
        auto styleAsset = am.GetAsset(styleGuid);
        if (styleAsset && styleAsset->GetType() == AssetType::UIStyle)
        {
            m_StyleApplied = ui->AttachStyleToSubtreeFromAsset(
                this, *static_cast<UIStyleAsset*>(styleAsset.get()));
        }
        else if (!m_PanelStyleLoadHandle)
        {
            m_PanelStyleLoadHandle = std::make_unique<AssetLoadHandle>(am.LoadAsset(
                styleGuid,
                         [this, post = GetPostHandle(), styleGuid](Result<SharedPtr<Asset>, AssetError> r)
                         {
                             if (!r.IsOk() || !r.Value() || r.Value()->GetType() != AssetType::UIStyle)
                                 return;
                             post.Post([this, styleGuid]()
                                              {
                                                  UIManager* ui3 = GetOwnerManager();
                                                  if (!ui3)
                                                      ui3 = m_PreMountManager.Get();
                                                  if (!ui3)
                                                      return;
                                                  auto& am3 = EngineCore::GetInstance().GetAssetManager();
                                                  auto a3 = am3.GetAsset(styleGuid);
                                                  if (a3 && a3->GetType() == AssetType::UIStyle)
                                                  {
                                                      m_StyleApplied = ui3->AttachStyleToSubtreeFromAsset(
                                                          this, *static_cast<UIStyleAsset*>(a3.get()));
                                                  }
                                              });
                         }, AssetLoadPriority::High));
        }
    }
}

void GameViewPanel::RefreshElementPointers()
{
    UIElement* const previous = m_PointerViewport.Get();
    UIElement* const viewport = FindById(HashStringId(EditorPanelIds::GameViewViewport));
    if (viewport != previous)
    {
        // A hot reload that recreates the viewport element needs fresh handlers.
        ClearViewportPointerHandlers();
        CancelViewportPointer();
    }
    m_NoCameraLabel = {};
    if (!viewport)
        return;
    // Hosts a world render target sized from its own rect — the rect has to
    // land on whole device pixels for the `cover` fit to stay 1:1
    // (UIElement::SetSnapRectToDevicePixels).
    viewport->SetSnapRectToDevicePixels(true);
    m_NoCameraLabel = viewport->FindById<Label>(HashStringId(EditorPanelIds::GameViewNoCameraLabel));
    RegisterViewportPointerHandlers(*viewport);
    Editor::ViewOverlayHost::Get().PublishViewport(Editor::ViewOverlayView::Game, *viewport, {});
}

void GameViewPanel::RegisterViewportPointerHandlers(UIElement& viewport)
{
    if (m_PointerViewport.Get())
        return;
    UIElement* const element = &viewport; // outlives the handlers it owns
    m_PointerViewport = UIElement::MakeWeakRef(element);
    // UIEvent x/y are window-global UI coords; the pointer goes on normalized to the viewport
    // rect (0..1), and the controller scales it by the game render extent. While the viewport
    // holds the pointer for a press, a position outside the rect still reaches the game UI.
    auto forward = [this, element](const UIEvent& e) {
        const float vpW = std::max(1.0f, element->GetLayoutWidth());
        const float vpH = std::max(1.0f, element->GetLayoutHeight());
        const float x = (e.X - element->GetLayoutX()) / vpW;
        const float y = (e.Y - element->GetLayoutY()) / vpH;
        const bool inside = x >= 0.0f && x < 1.0f && y >= 0.0f && y < 1.0f;
        if (inside || (std::isfinite(x) && std::isfinite(y) && ViewportHoldsPointer(*element)))
            ForwardViewportPointer(true, x, y, e.Mods);
        else
            CancelViewportPointer();
    };
    try
    {
        m_PointerTokens[0] = element->RegisterEventHandler(kEventMouseMove, [forward](UIEvent& e) { forward(e); });
        m_PointerTokens[1] = element->RegisterEventHandler(kEventMouseEnter, [forward](UIEvent& e) { forward(e); });
        // Every button edge is forwarded with its index. The edge's own position goes first,
        // so the host hit-tests the press or release where it happened, not where the last
        // move left the pointer.
        m_PointerTokens[2] = element->RegisterEventHandler(kEventMouseDown, [this, element, forward](UIEvent& e) {
            HoldPointerForPress(*element, e);
            forward(e);
            ForwardViewportButton(e.Button, true, e.Mods);
        });
        m_PointerTokens[3] = element->RegisterEventHandler(kEventMouseUp, [this, forward](UIEvent& e) {
            forward(e);
            ForwardViewportButton(e.Button, false, e.Mods);
        });
        m_PointerTokens[4] = element->RegisterEventHandler(kEventMouseLeave, [this](UIEvent&) {
            CancelViewportPointer();
        });
        m_PointerTokens[5] = element->RegisterEventHandler(kEventMouseCancel, [this](UIEvent&) {
            CancelViewportPointer();
        });
    }
    catch (...)
    {
        ClearViewportPointerHandlers();
        throw;
    }
}

void GameViewPanel::SetNoCameraOverlayVisible(bool visible)
{
    // Persist requested visibility even if the UI isn't bound yet.
    m_NoCameraOverlayVisible = visible;
    Label* const label = m_NoCameraLabel.Get();
    if (!label)
        return;

    if (visible)
    {
        label->Style()
            .Set(Style::Opacity, 1.0f)
            .Set(Style::PointerEvents, false);
        if (label->GetText().empty())
        {
            label->SetText("No camera in scene (add an ECS Camera component).");
        }
    }
    else
    {
        label->Style()
            .Set(Style::Opacity, 0.0f)
            .Set(Style::PointerEvents, false);
    }
}

GameViewPanel* GameViewPanel::FindDocked(const DockingManager& docking)
{
    return dynamic_cast<GameViewPanel*>(docking.GetPanel(EditorPanelIds::GameView));
}

} // namespace GameEngine
