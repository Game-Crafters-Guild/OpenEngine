#pragma once

#include <filesystem>
#include <system_error>
#include <utility>

namespace GameEngine::TestUtils
{

/// Removes write permissions on a file for the lifetime of the scope and restores
/// owner write permission on destruction so temporary test trees clean up cleanly.
class ScopedReadOnlyFile
{
  public:
    explicit ScopedReadOnlyFile(std::filesystem::path file) : m_File(std::move(file))
    {
        const auto allWrite = std::filesystem::perms::owner_write | std::filesystem::perms::group_write
                              | std::filesystem::perms::others_write;
        std::filesystem::permissions(m_File, allWrite, std::filesystem::perm_options::remove);
    }

    ~ScopedReadOnlyFile()
    {
        std::error_code ignored;
        std::filesystem::permissions(m_File, std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::add, ignored);
    }

    ScopedReadOnlyFile(const ScopedReadOnlyFile&) = delete;
    ScopedReadOnlyFile& operator=(const ScopedReadOnlyFile&) = delete;

  private:
    std::filesystem::path m_File;
};

} // namespace GameEngine::TestUtils
