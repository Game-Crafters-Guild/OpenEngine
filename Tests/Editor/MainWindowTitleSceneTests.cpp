// The scene that the main window's titles were built from: a move of its path or its given name counts as a
// change, and a frame in which neither moved asks the heap for nothing.

#include <gtest/gtest.h>

#include "Editor/Application/MainWindowTitleScene.h"
#include "Memory/AllocationCountScope.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

using GameEngine::Editor::MainWindowTitleScene;

namespace
{

TEST(MainWindowTitleSceneTests, TheSceneCountsAsChangedOnlyWhenItsPathOrItsGivenNameMoves)
{
    MainWindowTitleScene scene;
    EXPECT_FALSE(scene.Update(std::nullopt, std::nullopt)) << "no document, as at the start";

    const std::filesystem::path harbor = std::filesystem::path("Scenes") / "Harbor.scene";
    EXPECT_TRUE(scene.Update(harbor, std::nullopt)) << "a scene opened from a file";
    EXPECT_FALSE(scene.Update(harbor, std::nullopt));

    EXPECT_TRUE(scene.Update(std::filesystem::path("Scenes") / "Coastline.scene", std::nullopt)) << "another scene";

    // Consecutive failed opens leave the path empty and move only the name.
    EXPECT_TRUE(scene.Update(std::nullopt, std::string("Reef.scene (LOAD FAILED)")));
    EXPECT_TRUE(scene.Update(std::nullopt, std::string("Lagoon.scene (LOAD FAILED)")));
    EXPECT_FALSE(scene.Update(std::nullopt, std::string("Lagoon.scene (LOAD FAILED)")));
    EXPECT_TRUE(scene.Update(std::nullopt, std::nullopt)) << "the failed scene closed";
    MainWindowTitleScene fresh;
    EXPECT_TRUE(fresh.Update(std::nullopt, std::string("Reef.scene (LOAD FAILED)"))) << "a failed open on a new scene";
}

// The editor reads the scene every frame, and most frames find it unchanged.
TEST(MainWindowTitleSceneTests, AFrameInWhichTheSceneDidNotChangeAsksForNoMemory)
{
    // Each longer than any inline string, so that a copy of one asks the heap for memory.
    const std::filesystem::path scenePath =
        std::filesystem::path("Projects") / "CoastlineCampaign" / "Scenes" / "HarborApproachAtDusk.scene";
    const std::optional<std::string> givenName = std::string("HarborApproachAtDusk.scene (PARTIAL LOAD)");
    MainWindowTitleScene scene;
    ASSERT_TRUE(scene.Update(scenePath, givenName));
    // Equal values in other objects, as a document hands them over.
    const std::optional<std::filesystem::path> samePath = scenePath;
    const std::optional<std::string> sameName = givenName;

    std::uint64_t requests = 0;
    bool changed = true;
    {
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        changed = scene.Update(samePath, sameName);
        requests = scope.Count();
    }
    EXPECT_FALSE(changed);
    EXPECT_EQ(requests, 0u) << "the second read of an unchanged scene";
}

} // namespace
