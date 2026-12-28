#pragma once

#include "Types/Types.h"

#include <filesystem>
#include <string>
#include <system_error>

namespace GameEngine::FileSystem
{

/// What is at a path before a write, so that a caller can take the write back without memory. The old file gets a
/// second name beside it, "<name>.old.ge-<id>.tmp": a hard link, or a copy on the web and on a volume without links. No
/// sweep of the asset folders removes that name, because after a Restore that failed it has the only copy.
class FileRestorePoint
{
  public:
    FileRestorePoint() = default;
    /// Removes the second name, but not after a Restore that failed.
    ~FileRestorePoint();
    DISALLOW_COPY_MOVE_AND_ASSIGN(FileRestorePoint);

    /// Keeps the file at `path`, or that there is none. Call it one time, before a write that replaces the file
    /// (ReplaceFileContents) and not one that writes into it. A symbolic link stands for its file. False, with the
    /// cause in `reason`, when the system does not say if there is a file or does not keep it: do not write then.
    [[nodiscard]] bool Capture(const std::filesystem::path& path, std::string& reason);

    /// True when Capture found a file.
    bool HadFile() const { return m_HadFile; }

    /// The second name of the old file; empty when there was none.
    const std::filesystem::path& GetKeptPath() const { return m_KeptPath; }

    /// After the write: gives the path its old file again, or removes the file when there was none. It allocates no
    /// memory, except on the web. False, with the cause in `error`, when the system does not do it: the path then keeps
    /// the new file, and the old one stays at GetKeptPath.
    [[nodiscard]] bool Restore(std::error_code& error);

  private:
    std::filesystem::path m_KeptPath;
    // In the form of SystemPathOf, so that Restore makes no path.
    std::filesystem::path m_SystemFile;
    std::filesystem::path m_SystemKept;
    bool m_HadFile = false;
    bool m_RemovesKept = false;
};

} // namespace GameEngine::FileSystem
