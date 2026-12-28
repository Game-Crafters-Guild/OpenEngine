#pragma once

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <utility>
#if defined(_WIN32)
#include <share.h>
#endif

namespace GameEngine::TestUtils
{

/// Keeps other readers from opening a file for the scope, as a program that holds it does. Windows: a handle that
/// shares nothing and that no child process inherits: a child would keep the file locked after the scope.
/// Other platforms: no read permissions, which a user with every right ignores (Holds() is false).
class ScopedUnreadableFile
{
  public:
    explicit ScopedUnreadableFile(std::filesystem::path file) : m_File(std::move(file))
    {
#if defined(_WIN32)
        m_Handle = _wfsopen(m_File.c_str(), L"rbN", _SH_DENYRW);
#else
        const auto allRead = std::filesystem::perms::owner_read | std::filesystem::perms::group_read
                             | std::filesystem::perms::others_read;
        std::filesystem::permissions(m_File, allRead, std::filesystem::perm_options::remove);
#endif
    }
    ~ScopedUnreadableFile()
    {
#if defined(_WIN32)
        if (m_Handle != nullptr)
            std::fclose(m_Handle);
#else
        std::error_code ignored;
        std::filesystem::permissions(m_File, std::filesystem::perms::owner_read, std::filesystem::perm_options::add,
                                     ignored);
#endif
    }
    ScopedUnreadableFile(const ScopedUnreadableFile&) = delete;
    ScopedUnreadableFile& operator=(const ScopedUnreadableFile&) = delete;

    bool Holds() const
    {
#if defined(_WIN32)
        if (m_Handle == nullptr)
            return false;
#endif
        return !std::ifstream(m_File, std::ios::binary).is_open();
    }

  private:
    std::filesystem::path m_File;
#if defined(_WIN32)
    std::FILE* m_Handle = nullptr;
#endif
};

} // namespace GameEngine::TestUtils
