#include <gtest/gtest.h>

#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/Content/ContentSources.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace
{

using Bytes = std::vector<std::uint8_t>;
using GameEngine::FileSystem::ContentArchiveWriter;
using GameEngine::FileSystem::ContentSources;

std::filesystem::path MakeTempDir()
{
    const auto dir = std::filesystem::temp_directory_path() /
                     ("ge_content_sources_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    return dir;
}

void WriteAll(const std::filesystem::path& file, const Bytes& bytes)
{
    std::filesystem::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// An archive at `archiveFile` that holds `entry` with `bytes`.
void WriteArchive(const std::filesystem::path& archiveFile, const std::string& entry, const Bytes& bytes)
{
    ContentArchiveWriter writer;
    writer.Add(entry, {bytes});
    std::string error;
    ASSERT_TRUE(writer.Write(archiveFile, error)) << error;
}

} // namespace

// The first source that has the file serves it: a loose file listed before the archive wins, and the archive
// serves a file the folder lacks.
TEST(ContentSources, ALookupFallsThroughItsSourcesInOrder)
{
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    WriteArchive(root / "Content.gepak", "Assets/.lod/a.gelod", Bytes{1, 2, 3});
    std::string error;
    ContentSources sources;
    sources.AddFolder(game);
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", game, error)) << error;
    const auto file = game / "Assets" / ".lod" / "a.gelod";
    Bytes read;
    EXPECT_EQ(sources.Find(file), ContentSources::Found::Archive);
    EXPECT_EQ(sources.ReadFile(file, read, error), ContentSources::Read::Done) << error;
    EXPECT_EQ(read, (Bytes{1, 2, 3}));
    EXPECT_FALSE(sources.ReadsArchivesOnly());

    WriteAll(file, Bytes{9});
    EXPECT_EQ(sources.Find(file), ContentSources::Found::Folder);
    EXPECT_EQ(sources.ReadFile(file, read, error), ContentSources::Read::Done) << error;
    EXPECT_EQ(read, (Bytes{9}));

    ContentSources archiveFirst;
    ASSERT_TRUE(archiveFirst.AddArchive(root / "Content.gepak", game, error)) << error;
    archiveFirst.AddFolder(game);
    EXPECT_EQ(archiveFirst.ReadFile(file, read, error), ContentSources::Read::Done) << error;
    EXPECT_EQ(read, (Bytes{1, 2, 3}));
    std::filesystem::remove_all(root);
}

// A path that no source holds under its folder is one error that names the path; a path under a source that no
// source has is a miss that names it too.
TEST(ContentSources, APathOutsideEverySourceIsOneClearError)
{
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    WriteArchive(root / "Content.gepak", "a.bin", Bytes{1});
    std::string error;
    ContentSources sources;
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", game, error)) << error;
    EXPECT_TRUE(sources.ReadsArchivesOnly());
    const auto outside = root / "Elsewhere" / "a.bin";
    WriteAll(outside, Bytes{7});
    Bytes read;
    EXPECT_EQ(sources.Find(outside), ContentSources::Found::Outside);
    EXPECT_EQ(sources.ReadFile(outside, read, error), ContentSources::Read::Outside);
    EXPECT_NE(error.find(outside.generic_string()), std::string::npos) << error;
    EXPECT_NE(error.find("outside the game's content"), std::string::npos) << error;

    error.clear();
    const auto missing = game / "b.bin";
    EXPECT_EQ(sources.Find(missing), ContentSources::Found::Nowhere);
    EXPECT_EQ(sources.ReadFile(missing, read, error), ContentSources::Read::Missing);
    EXPECT_NE(error.find(missing.generic_string()), std::string::npos) << error;
    std::filesystem::remove_all(root);
}

// A path that walks out of a source's folder through ".." is not under it, also when its spelling starts there.
TEST(ContentSources, APathThatWalksOutOfItsSourceIsOutside)
{
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    WriteArchive(root / "Content.gepak", "a.bin", Bytes{1});
    WriteAll(root / "a.bin", Bytes{5});
    std::string error;
    ContentSources sources;
    sources.AddFolder(game);
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", game, error)) << error;
    const auto walksOut = game / ".." / "a.bin";
    Bytes read;
    EXPECT_EQ(sources.Find(walksOut), ContentSources::Found::Outside);
    EXPECT_EQ(sources.ReadFile(walksOut, read, error), ContentSources::Read::Outside);
    EXPECT_TRUE(read.empty());
    std::filesystem::remove_all(root);
}
