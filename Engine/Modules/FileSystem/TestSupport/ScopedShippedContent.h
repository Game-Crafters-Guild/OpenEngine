#pragma once

#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/Content/ContentSources.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::FileSystem
{

/// Mounts the packed file at `archiveFile` alone at `game`, as a shipped run mounts its content, until the scope ends.
/// A failed mount fails the test.
class ScopedShippedContent
{
  public:
    using Files = std::vector<std::pair<std::string, std::vector<std::uint8_t>>>;

    /// Writes the packed file first: it holds `files`, each an entry path under `game` and its bytes; a failed write
    /// fails the test.
    ScopedShippedContent(const std::filesystem::path& archiveFile, const std::filesystem::path& game,
                         const Files& files)
    {
        ContentArchiveWriter writer;
        for (const auto& [entry, bytes] : files)
            writer.Add(entry, {bytes});
        std::string error;
        EXPECT_TRUE(writer.Write(archiveFile, error)) << error;
        Mount(archiveFile, game);
    }
    /// Mounts a packed file that exists, as an export wrote it.
    ScopedShippedContent(const std::filesystem::path& archiveFile, const std::filesystem::path& game)
    {
        Mount(archiveFile, game);
    }
    ~ScopedShippedContent() { MountContent({}); }
    ScopedShippedContent(const ScopedShippedContent&) = delete;
    ScopedShippedContent& operator=(const ScopedShippedContent&) = delete;

  private:
    static void Mount(const std::filesystem::path& archiveFile, const std::filesystem::path& game)
    {
        ContentSources sources;
        std::string error;
        EXPECT_TRUE(sources.AddArchive(archiveFile, game, error)) << error;
        MountContent(std::move(sources));
    }
};

} // namespace GameEngine::FileSystem
