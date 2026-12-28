#pragma once

#include "FileSystem/FileSystem.h"
#include "TestTempDir.h"

#include <filesystem>
#include <string_view>
#include <system_error>

namespace GameEngine::TestUtils
{

/// A new folder under the temp root (MakeUniqueTempDirectory) for a test of paths that pass the 260 characters of a
/// plain Windows path. The destructor removes the tree through its extended-length form, so the deep tree goes also
/// when an assertion stops the test early.
class ScopedDeepTempDir
{
  public:
    explicit ScopedDeepTempDir(std::string_view prefix) : m_Path(MakeUniqueTempDirectory(prefix)) {}

    ~ScopedDeepTempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(FileSystem::ExtendedLengthPath(m_Path), ec);
    }

    ScopedDeepTempDir(const ScopedDeepTempDir&) = delete;
    ScopedDeepTempDir& operator=(const ScopedDeepTempDir&) = delete;

    const std::filesystem::path& Path() const { return m_Path; }

  private:
    std::filesystem::path m_Path;
};

} // namespace GameEngine::TestUtils
