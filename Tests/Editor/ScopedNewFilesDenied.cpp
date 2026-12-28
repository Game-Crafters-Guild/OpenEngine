#include "ScopedNewFilesDenied.h"

#include <utility>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace
{
#if defined(_WIN32)
constexpr DeniedRights kNewEntries = FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY;
#else
constexpr DeniedRights kNewEntries = std::filesystem::perms::owner_write;
#endif
} // namespace

ScopedNewFilesDenied::ScopedNewFilesDenied(std::filesystem::path folder) : m_Folder(std::move(folder), kNewEntries) {}
