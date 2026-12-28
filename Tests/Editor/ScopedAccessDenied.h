#pragma once

#include <filesystem>

#if !defined(_WIN32)
using DeniedRights = std::filesystem::perms;
constexpr DeniedRights kReadOfFile = std::filesystem::perms::owner_read;
#else
using DeniedRights = unsigned long;           // an access mask, such as FILE_READ_ATTRIBUTES
constexpr DeniedRights kReadOfFile = 0x0001; // FILE_READ_DATA; <windows.h> would make the engine's GUID ambiguous
#endif

// Denies the user who runs the test some rights on a file or a folder while it lives, so that no exit of a test leaves
// the entry. On Windows the entry is an explicit access entry for the current user; elsewhere it is the owner's
// permissions. Use it only on a file or a folder that the test made.
class ScopedAccessDenied
{
  public:
    ScopedAccessDenied(std::filesystem::path path, DeniedRights rights);
    ~ScopedAccessDenied();
    ScopedAccessDenied(const ScopedAccessDenied&) = delete;
    ScopedAccessDenied& operator=(const ScopedAccessDenied&) = delete;

    // False when the entry could not be set.
    bool IsDenied() const { return m_Denied; }

  private:
    std::filesystem::path m_Path;
    bool m_Denied = false;
#if defined(_WIN32)
    void* m_DescriptorBefore = nullptr; // holds the access list without the entry
#else
    DeniedRights m_Rights;
#endif
};
