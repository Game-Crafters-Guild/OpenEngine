// The asset views' frame update: each view once, whether the editor stores it, the docking tree holds it,
// or both; and a frame asks the heap for nothing.

#include <gtest/gtest.h>

#include "Editor/Application/AssetViewUpdatePass.h"
#include "Memory/AllocationCountScope.h"
#include "UI/UIElement.h"

#include <cstdint>
#include <memory>
#include <vector>

using GameEngine::UIElement;
using GameEngine::Editor::UpdateAssetViewsOnce;

namespace
{

// Stands in for an asset view, which needs a device; counts its updates.
class CountingView : public UIElement
{
  public:
    void Update(float seconds)
    {
        ++Updates;
        Seconds += seconds;
    }

    int Updates = 0;
    float Seconds = 0.0f;
};

constexpr float kFrameSeconds = 1.0f / 60.0f;

TEST(AssetViewUpdatePassTests, EachViewUpdatesOnceAsViewsAreAddedAndRemoved)
{
    std::vector<std::unique_ptr<UIElement>> panels;
    panels.push_back(std::make_unique<UIElement>());
    panels.push_back(std::make_unique<CountingView>());
    auto* stored = static_cast<CountingView*>(panels.back().get());

    // The docking tree holds a view the editor also stores.
    UpdateAssetViewsOnce(panels, stored, kFrameSeconds);
    EXPECT_EQ(stored->Updates, 1);
    EXPECT_FLOAT_EQ(stored->Seconds, kFrameSeconds);

    // A view added to the store.
    panels.push_back(std::make_unique<CountingView>());
    auto* added = static_cast<CountingView*>(panels.back().get());
    UpdateAssetViewsOnce(panels, stored, kFrameSeconds);
    EXPECT_EQ(stored->Updates, 2);
    EXPECT_EQ(added->Updates, 1);

    // A view removed from the store that the docking tree still holds.
    std::unique_ptr<UIElement> removed = std::move(panels[1]);
    panels.erase(panels.begin() + 1);
    UpdateAssetViewsOnce(panels, static_cast<CountingView*>(removed.get()), kFrameSeconds);
    EXPECT_EQ(static_cast<CountingView*>(removed.get())->Updates, 3);
    EXPECT_FLOAT_EQ(static_cast<CountingView*>(removed.get())->Seconds, 3 * kFrameSeconds);
    EXPECT_EQ(added->Updates, 2);

    // No docked view.
    UpdateAssetViewsOnce<CountingView>(panels, nullptr, kFrameSeconds);
    EXPECT_EQ(added->Updates, 3);
}

// The editor runs the pass every frame.
TEST(AssetViewUpdatePassTests, AFrameAsksForNoMemory)
{
    std::vector<std::unique_ptr<UIElement>> panels;
    panels.push_back(std::make_unique<CountingView>());
    panels.push_back(std::make_unique<UIElement>());
    panels.push_back(std::make_unique<CountingView>());
    CountingView docked;
    UpdateAssetViewsOnce(panels, &docked, kFrameSeconds);

    std::uint64_t requests = 0;
    {
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        UpdateAssetViewsOnce(panels, &docked, kFrameSeconds);
        UpdateAssetViewsOnce(panels, static_cast<CountingView*>(panels.front().get()), kFrameSeconds);
        requests = scope.Count();
    }
    EXPECT_EQ(docked.Updates, 2);
    EXPECT_EQ(static_cast<CountingView*>(panels.front().get())->Updates, 3);
    EXPECT_EQ(requests, 0u) << "a frame with a docked view, stored or not";
}

} // namespace
