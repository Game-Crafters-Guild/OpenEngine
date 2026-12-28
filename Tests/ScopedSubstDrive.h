#pragma once

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <filesystem>
#include <string>

namespace GameEngine::TestUtils
{

/// A drive letter that names `folder` while this object lives, as the command `subst` makes it. Windows only.
class ScopedSubstDrive
{
  public:
    explicit ScopedSubstDrive(const std::filesystem::path& folder) : m_Folder(folder.native())
    {
        const DWORD used = ::GetLogicalDrives();
        for (wchar_t letter = L'Z'; letter >= L'D' && m_Root.empty(); --letter)
        {
            const std::wstring name{letter, L':'};
            if ((used & (1u << (letter - L'A'))) == 0 &&
                ::DefineDosDeviceW(DDD_NO_BROADCAST_SYSTEM, name.c_str(), m_Folder.c_str()))
                m_Root = name + L'\\';
        }
    }
    ~ScopedSubstDrive()
    {
        if (!m_Root.empty())
            ::DefineDosDeviceW(DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE | DDD_NO_BROADCAST_SYSTEM,
                               m_Root.root_name().c_str(), m_Folder.c_str());
    }
    ScopedSubstDrive(const ScopedSubstDrive&) = delete;
    ScopedSubstDrive& operator=(const ScopedSubstDrive&) = delete;

    /// The drive's own folder, such as "Z:\"; empty when no letter was free.
    const std::filesystem::path& Root() const { return m_Root; }

  private:
    std::wstring m_Folder;
    std::filesystem::path m_Root;
};

} // namespace GameEngine::TestUtils

#endif
