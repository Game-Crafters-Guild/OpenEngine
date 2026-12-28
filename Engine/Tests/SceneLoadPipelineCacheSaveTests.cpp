// The reveal of a scene load asks the render device to save its disk pipeline cache, so a game that ends without a
// clean exit keeps the pipelines of the scene. Each test steps the engine's scene loader over a headless device.

#include "HeldAssetImportFixture.h"

#include "Engine/Loading/SceneLoader.h"
#include "HeldPipelineBuilds.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "SceneLoadTrackerTestAccess.h"

#include <algorithm>
#include <chrono>
#include <cstddef>

namespace GameEngine
{
// Friended by SceneLoader: in the engine only EngineCore calls Tick.
struct SceneLoaderTestAccess
{
    static void Tick(SceneLoader& loader, std::chrono::steady_clock::time_point now)
    {
        loader.Tick(now, std::chrono::microseconds{0});
    }
};
} // namespace GameEngine

using namespace GameEngine;

namespace
{
using Testing::HeldPipelineBuilds;

class SceneLoadPipelineCacheSaveTest : public Testing::HeldAssetImportFixture
{
  protected:
    // Loads a scene of one entity and runs frames until the load is revealed.
    testing::AssertionResult Show(SceneLoadMode mode)
    {
        RegisterFile("Camp.scene", "[scene name=\"Camp\" version=1]\n[entity id=\"e\"]\nName.value = \"Tent\"\n");
        EngineCore& engine = EngineCore::GetInstance();
        SceneLoader& loader = engine.GetSceneLoader();
        bool revealed = false;
        SceneLoadOperation load = loader.Load({.Scene = "Camp.scene", .Mode = mode});
        const EventSubscription subscription = load.Revealed() += [&] { revealed = true; };
        return StepFramesUntil(
            [&]
            {
                const auto now = std::chrono::steady_clock::now();
                SceneLoadTrackerTestAccess::Tick(engine.GetSceneLoadTracker(), now);
                SceneLoaderTestAccess::Tick(loader, now);
                return revealed;
            });
    }

    // The saves that `held` got since the last call, and drops the jobs.
    static std::ptrdiff_t TakeSaves(HeldPipelineBuilds& held)
    {
        held.Jobs.clear();
        return std::ranges::count(held.TakeDispatchedNames(), "Save of the pipeline cache");
    }
};
} // namespace

TEST_F(SceneLoadPipelineCacheSaveTest, EachLoadThatReplacesTheSceneAsksForOneSaveAtItsReveal)
{
    ASSERT_NE(EnableRenderingLoop(), nullptr);
    HeldPipelineBuilds held(*m_Device, HeldPipelineBuilds::BlockingBuilds::RunWithLoadBuilds);
    ASSERT_TRUE(Show(SceneLoadMode::Single));
    EXPECT_EQ(TakeSaves(held), 1);
    ASSERT_TRUE(Show(SceneLoadMode::Single));
    EXPECT_EQ(TakeSaves(held), 1);
}

// A game that streams its world can add a scene every few seconds: none of them writes the file.
TEST_F(SceneLoadPipelineCacheSaveTest, ALoadThatAddsASceneAsksForNoSave)
{
    ASSERT_NE(EnableRenderingLoop(), nullptr);
    HeldPipelineBuilds held(*m_Device, HeldPipelineBuilds::BlockingBuilds::RunWithLoadBuilds);
    ASSERT_TRUE(Show(SceneLoadMode::Additive));
    EXPECT_EQ(TakeSaves(held), 0);
}
