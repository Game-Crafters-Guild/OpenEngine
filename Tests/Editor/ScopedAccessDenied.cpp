#include "ScopedAccessDenied.h"

#include <system_error>
#include <utility>

#if defined(_WIN32)

#include <windows.h>
#include <aclapi.h>

namespace
{

bool SetAccessList(const std::filesystem::path& path, PACL list)
{
    return SetNamedSecurityInfoW(const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                                 nullptr, list, nullptr) == ERROR_SUCCESS;
}

} // namespace

ScopedAccessDenied::ScopedAccessDenied(std::filesystem::path path, DeniedRights rights) : m_Path(std::move(path))
{
    PACL before = nullptr;
    if (GetNamedSecurityInfoW(m_Path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &before,
                              nullptr, &m_DescriptorBefore) != ERROR_SUCCESS)
        return;
    EXPLICIT_ACCESSW entry{};
    BuildExplicitAccessWithNameW(&entry, const_cast<LPWSTR>(L"CURRENT_USER"), rights, DENY_ACCESS, NO_INHERITANCE);
    PACL edited = nullptr;
    m_Denied = SetEntriesInAclW(1, &entry, before, &edited) == ERROR_SUCCESS && SetAccessList(m_Path, edited);
    LocalFree(edited);
}

ScopedAccessDenied::~ScopedAccessDenied()
{
    // The list from before, and not REVOKE_ACCESS: that keeps the entries that deny.
    BOOL isPresent = FALSE;
    BOOL isDefault = FALSE;
    PACL before = nullptr;
    if (m_Denied && GetSecurityDescriptorDacl(m_DescriptorBefore, &isPresent, &before, &isDefault))
        SetAccessList(m_Path, before);
    LocalFree(m_DescriptorBefore);
}

#else

ScopedAccessDenied::ScopedAccessDenied(std::filesystem::path path, DeniedRights rights)
    : m_Path(std::move(path)), m_Rights(rights)
{
    std::error_code error;
    std::filesystem::permissions(m_Path, m_Rights, std::filesystem::perm_options::remove, error);
    m_Denied = !error;
}

ScopedAccessDenied::~ScopedAccessDenied()
{
    std::error_code error;
    if (m_Denied)
        std::filesystem::permissions(m_Path, m_Rights, std::filesystem::perm_options::add, error);
}

#endif
