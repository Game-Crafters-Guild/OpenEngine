// The editor constructs its PolyhavenDownloadManager before the engine initializes, so the manager creates its
// "Polyhaven" channel on the first transfer, never at construction or after Shutdown. Its download pills stack below
// the Scene View's overlay layer wherever that layer is laid out.

#include <gtest/gtest.h>

#include "Assets/DownloadPillOverlay.h"
#include "Assets/Polyhaven/PolyhavenDownloadManager.h"
#include "Core/Engine.h"
#include "UI/Internal/LayoutAccess.h"
#include "UI/UIElement.h"

namespace GameEngine
{
struct DownloadPillOverlayTestAccess
{
    static float StackTop(const UIElement& host, const UIElement* stackBanner)
    {
        return DownloadPillOverlay::StackTop(host, stackBanner);
    }
};
} // namespace GameEngine

namespace
{
constexpr float kHostTop = 136.0f;
constexpr float kHostWidth = 345.0f;
constexpr float kHostHeight = 398.0f;
} // namespace

// The engine is never initialized in this process, so the engine's job system does not
// exist: a channel created here would register with no pool and crash.
TEST(PolyhavenDownloadManager, ConstructionAndShutdownCreateNoChannel)
{
    ASSERT_FALSE(GameEngine::EngineCore::GetInstance().IsInitialized())
        << "This suite needs a process whose engine never initializes; the test proves nothing otherwise";

    GameEngine::PolyhavenDownloadManager manager;
    manager.Shutdown();
    EXPECT_EQ(manager.Transfers(), nullptr) << "Transfers() created a channel after Shutdown";
}

// The view overlay host moves the overlay layer below the view's controls (152 px down a short pane with the rulers):
// the pills start below the layer where it is, not below where it sits in an empty view.
TEST(DownloadPillOverlay, ThePillsStackBelowTheOverlayLayerWhereTheLayerIsLaidOut)
{
    constexpr float kLayerTop = 152.0f;
    constexpr float kLayerHeight = 34.0f;
    constexpr float kBannerGap = 22.0f;
    GameEngine::UIElement host;
    GameEngine::UIElement layer;
    GameEngine::UILayoutAccess::SetLastLayoutRect(host, 386.0f, kHostTop, kHostWidth, kHostHeight);
    GameEngine::UILayoutAccess::SetLastLayoutRect(layer, 488.0f, kHostTop + kLayerTop, 141.0f, kLayerHeight);
    EXPECT_FLOAT_EQ(GameEngine::DownloadPillOverlayTestAccess::StackTop(host, &layer),
                    kLayerTop + kLayerHeight + kBannerGap)
        << "the pills draw over the layer's banners";
}

// Before the overlay layer's first layout its box reads 0: the pills start at the top they have with no layer, not
// above the view.
TEST(DownloadPillOverlay, BeforeTheLayersFirstLayoutThePillsStartAtTheirOwnTop)
{
    constexpr float kStackTopNoBanner = 16.0f;
    GameEngine::UIElement host;
    GameEngine::UIElement layer;
    GameEngine::UILayoutAccess::SetLastLayoutRect(host, 386.0f, kHostTop, kHostWidth, kHostHeight);
    EXPECT_FLOAT_EQ(GameEngine::DownloadPillOverlayTestAccess::StackTop(host, &layer),
                    GameEngine::DownloadPillOverlayTestAccess::StackTop(host, nullptr))
        << "the pills start above the view";
    EXPECT_FLOAT_EQ(GameEngine::DownloadPillOverlayTestAccess::StackTop(host, nullptr), kStackTopNoBanner);
}
