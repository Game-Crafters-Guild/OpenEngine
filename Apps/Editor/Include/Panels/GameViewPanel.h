#pragma once

#include "UI/Controls/DockPanel.h"
#include "UI/UIManagerRef.h"

#include <array>
#include <filesystem>
#include <functional>
#include <memory>
#include <string_view>

namespace GameEngine
{
struct AssetLoadHandle;
class DockingManager;
class UIElement;
class UIManager;
class Label;
namespace UI
{
class IUiDispatcher;
}

// Game View panel:
// - displays engine("game_main") (provided by GameViewController)
// - shows a simple overlay message when no ECS camera exists
class GameViewPanel : public DockPanel
{
  public:
    std::string_view DeclaredTabIconClass() const override { return "dock-game-view-icon"; }

    GameViewPanel();
    ~GameViewPanel() override;

    UIElement* GetViewportElement() const { return m_PointerViewport.Get(); }
    /// True while the viewport has the keyboard focus of its window and no other editor element
    /// holds the pointer. A game that plays in this view then hears each key before the editor's
    /// UI does (WindowInputRouterConfig::PlaySurface::holdsKeyboard).
    bool HoldsKeyboard() const;
    /// True while the pointer is over the viewport and no other editor element holds it, and while the
    /// viewport holds it for a press. A game that plays in this view gets presses and the wheel only then
    /// (WindowInputRouterConfig::PlaySurface::isUnderPointer).
    bool IsUnderPointer() const;
    bool IsNoCameraOverlayVisible() const { return m_NoCameraOverlayVisible; }

    void SetNoCameraOverlayVisible(bool visible);

    // Forward each viewport input transition immediately, normalized to its rect.
    // The callbacks resolve the current window/controller, rather than retaining
    // a controller across tear-off/redock.
    //
    // The position callback carries hover and hit-testing; over == false ends the
    // surface's gesture. The button callback carries each button edge with its
    // index (Input::kMouseButton_*), after the position of that same edge.
    // Every call cancels the current gesture and drops anything queued for the old
    // pair. A null position callback removes the sink, buttons included.
    using PointerCallback = std::function<void(bool over, float x, float y, int mods)>;
    using PointerButtonCallback = std::function<void(int button, bool pressed, int mods)>;
    void SetPointerCallbacks(PointerCallback position, PointerButtonCallback button);
    // Final owner teardown: revoke queued callbacks without invoking the sink.
    // The owner cancels surviving hosts before calling this.
    void ClearPointerCallback();
    friend struct GameViewPanelTestAccess;

    void OnPostLayout() override;
    void OnMountVisibilityChanged(bool isVisible) override;
    void PrepareForFirstMount(UIManager* ui);

    /// The Game View docked in `docking`, or null when that window has none. The play surface of a
    /// window is this panel's viewport (GetViewportElement).
    static GameViewPanel* FindDocked(const DockingManager& docking);

  private:
    void BindFromAssetsDeferred();
    void LoadBindAttachLayoutAndStyle(UIManager* ui);
    void MarkBindFailed(std::string_view reason);
    void RefreshElementPointers();
    void RegisterViewportPointerHandlers(UIElement& viewport);
    void CancelViewportPointer();
    void ClearViewportPointerHandlers();
    void ForwardViewportPointer(bool over, float x, float y, int mods);
    void ForwardViewportButton(int button, bool pressed, int mods);
    UI::IUiDispatcher* PointerDispatcher();

  private:
    // Deferred layout bind. Three entry points reach it — the pre-mount warmup, the dock
    // mount swap, and the layout pass — so m_BindPending covers the whole attempt (the
    // queued action AND the async asset load it starts) and is cleared only by an outcome:
    // applied, failed, or "panel detached, try again". m_BindFailed is terminal, because
    // retrying an unresolvable editor-mount asset per frame never resolves it.
    bool m_BindApplied = false;
    bool m_StyleApplied = false;
    bool m_BindPending = false;
    bool m_BindFailed = false;

    // Resolved from the layout on bind and on every kEventLayoutReconciled; reads
    // null once a reconcile has destroyed the label.
    WeakRef<Label> m_NoCameraLabel;

    // Desired overlay visibility even before the UXML has been bound (when m_NoCameraLabel is null).
    bool m_NoCameraOverlayVisible = true;

    struct PointerSink
    {
        PointerCallback Callback;
        PointerButtonCallback ButtonCallback;
        uint64_t Generation = 0;
    };
    std::shared_ptr<PointerSink> m_PointerSink;
    UIManagerRef m_PointerDispatchOwner; // UI thread only
    // The viewport the handlers below are registered on; non-null exactly while
    // they are live, so it is also the "already registered" test.
    WeakRef<UIElement> m_PointerViewport;
    std::array<EventHandlerToken, 6> m_PointerTokens{};

    std::unique_ptr<AssetLoadHandle> m_LayoutLoadHandle;
    std::unique_ptr<AssetLoadHandle> m_PanelStyleLoadHandle;
    // The manager PrepareForFirstMount last bound through; the load completions fall back
    // to it while the panel is unmounted. Panels are app-owned and move between windows,
    // so the window that owns this manager can close while the panel lives on.
    UIManagerRef m_PreMountManager;
};

} // namespace GameEngine
