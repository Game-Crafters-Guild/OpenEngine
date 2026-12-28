#pragma once

#include "FileSystem/FileRestorePoint.h"

#include <filesystem>
#include <string>

namespace GameEngine::Scene
{

// What a prefab file was before a call wrote it, for a call that fails later. The words for a file that does not come
// back are made before the write, because the way back can run without memory.
class ReplacedPrefabFile
{
  public:
    // FileSystem::FileRestorePoint::Capture: do not write after a false, which has the cause in `reason`.
    [[nodiscard]] bool Capture(const std::filesystem::path& file, std::string& reason);

    // True when Capture found a file.
    bool HadFile() const { return m_File.HadFile(); }

    // Gives the path what it had. False when the system does not do it: `error`, the cause of the call that failed,
    // then also says which file has the old prefab. No std::bad_alloc leaves it.
    [[nodiscard]] bool PutBack(std::string& error);

  private:
    FileSystem::FileRestorePoint m_File;
    std::string m_NotBack;
};

} // namespace GameEngine::Scene
