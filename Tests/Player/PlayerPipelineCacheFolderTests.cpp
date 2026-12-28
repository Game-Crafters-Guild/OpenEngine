// The render device of a game keeps its pipeline cache in a folder that the game's name chooses, as the
// game's log folder does, so two games never read or replace each other's cache.

#include "Core/StandardPaths.h"
#include "Engine/Hosting/RuntimeHost.h"

#include <gtest/gtest.h>

#include <filesystem>

namespace GameEngine
{
namespace
{
TEST(PlayerPipelineCacheFolder, EachGameKeepsItsOwnCacheFolder)
{
    const std::filesystem::path first = RuntimeHost::PipelineCacheDirectory("Game One");
    EXPECT_EQ(first, RuntimeHost::PipelineCacheDirectory("Game One"));
    EXPECT_NE(first, RuntimeHost::PipelineCacheDirectory("Game Two"));
    EXPECT_EQ(first.parent_path(), StandardPaths::UserCacheRoot("Game One"));
}
} // namespace
} // namespace GameEngine
