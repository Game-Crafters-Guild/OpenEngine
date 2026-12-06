#pragma once

#include <filesystem>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#include <aclapi.h>
#endif

// Denies the user who runs the test the creation of files and folders in a folder while it lives, so that no exit of a
// test leaves the entry on the folder. On Windows the entry is an explicit access entry for the current user; elsewhere
// it is the folder's write permission. Use it only on a folder that the test made.
class ScopedNewFilesDenied
{
  public:
    explicit ScopedNewFilesDenied(std::filesystem::path folder)
        : m_Folder(std::move(folder)), m_Denied(SetNewFilesDenied(m_Folder, true))
    {
    }
    ~ScopedNewFilesDenied()
    {
        if (m_Denied)
            SetNewFilesDenied(m_Folder, false);
    }
    ScopedNewFilesDenied(const ScopedNewFilesDenied&) = delete;
    ScopedNewFilesDenied& operator=(const ScopedNewFilesDenied&) = delete;

    // False when the entry could not be set.
    bool IsDenied() const { return m_Denied; }

  private:
    static bool SetNewFilesDenied(const std::filesystem::path& folder, bool denied)
    {
#if defined(_WIN32)
        PACL current = nullptr;
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (GetNamedSecurityInfoW(folder.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                  &current, nullptr, &descriptor) != ERROR_SUCCESS)
            return false;
        EXPLICIT_ACCESSW entry{};
        BuildExplicitAccessWithNameW(&entry, const_cast<LPWSTR>(L"CURRENT_USER"), FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY,
                                     denied ? DENY_ACCESS : REVOKE_ACCESS, NO_INHERITANCE);
        PACL edited = nullptr;
        const bool set = SetEntriesInAclW(1, &entry, current, &edited) == ERROR_SUCCESS &&
                         SetNamedSecurityInfoW(const_cast<LPWSTR>(folder.c_str()), SE_FILE_OBJECT,
                                               DACL_SECURITY_INFORMATION, nullptr, nullptr, edited,
                                               nullptr) == ERROR_SUCCESS;
        LocalFree(edited);
        LocalFree(descriptor);
        return set;
#else
        std::error_code error;
        std::filesystem::permissions(folder, std::filesystem::perms::owner_write,
                                     denied ? std::filesystem::perm_options::remove
                                            : std::filesystem::perm_options::add,
                                     error);
        return !error;
#endif
    }

    std::filesystem::path m_Folder;
    bool m_Denied;
};
