#include "ScopedFileFactsDenied.h"

#if defined(_WIN32)

#include <windows.h>

ScopedFileFactsDenied::ScopedFileFactsDenied(const std::filesystem::path& file)
    : m_File(file, FILE_READ_ATTRIBUTES), m_Folder(file.parent_path(), FILE_LIST_DIRECTORY)
{
}

bool ScopedFileFactsDenied::IsDenied() const
{
    return m_File.IsDenied() && m_Folder.IsDenied();
}

#else

ScopedFileFactsDenied::ScopedFileFactsDenied(const std::filesystem::path& file)
    : m_Folder(file.parent_path(), std::filesystem::perms::owner_exec)
{
}

bool ScopedFileFactsDenied::IsDenied() const
{
    return m_Folder.IsDenied();
}

#endif
