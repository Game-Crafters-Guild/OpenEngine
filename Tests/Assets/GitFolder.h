#pragma once

#include "Engine/Build/CancellableShellProcess.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine::TestUtils
{

/// A folder in which a test runs the git executable.
class GitFolder
{
  public:
    explicit GitFolder(std::filesystem::path folder) : m_Folder(std::move(folder)) {}

    /// Makes the objects of the repository writable: git writes them read-only, and Windows deletes no such file.
    ~GitFolder()
    {
        std::error_code error;
        for (std::filesystem::recursive_directory_iterator file(m_Folder / ".git" / "objects", error), end;
             !error && file != end; file.increment(error))
        {
            std::error_code ignored;
            std::filesystem::permissions(file->path(), std::filesystem::perms::owner_write,
                                         std::filesystem::perm_options::add, ignored);
        }
    }
    GitFolder(const GitFolder&) = delete;
    GitFolder& operator=(const GitFolder&) = delete;

    static bool IsGitInstalled()
    {
        return RunProcessCaptured("git", {"--version"}).exitCode == 0;
    }

    /// Runs git in the folder and returns its output. Fails the test when git does.
    std::string Run(std::vector<std::string> arguments) const
    {
        arguments.insert(arguments.begin(), {"-C", PathToUtf8(m_Folder)});
        const ShellProcessResult result = RunProcessCaptured("git", arguments);
        EXPECT_EQ(result.exitCode, 0) << "git " << arguments[2] << ": " << result.output;
        return result.output;
    }

    /// Makes a repository on the branch "one" that leaves out the asset caches.
    void Init() const
    {
        std::ofstream(m_Folder / ".gitignore", std::ios::binary) << ".Cache/\n";
        Run({"init", "-q"});
        Run({"checkout", "-q", "-b", "one"});
        for (const auto& [key, value] : {std::pair{"user.name", "Test"}, std::pair{"user.email", "test@example.invalid"},
                                         std::pair{"commit.gpgsign", "false"}, std::pair{"core.autocrlf", "false"}})
            Run({"config", key, value});
    }

    void CommitAll(const char* message) const
    {
        Run({"add", "-A"});
        Run({"commit", "-q", "--no-verify", "-m", message});
    }

  private:
    std::filesystem::path m_Folder;
};

} // namespace GameEngine::TestUtils
