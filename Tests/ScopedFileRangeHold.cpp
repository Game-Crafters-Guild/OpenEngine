#include "ScopedFileRangeHold.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace GameEngine::TestUtils
{

namespace
{
// The held range runs past the end of any file a test writes.
constexpr DWORD kLength = 1u << 20;

OVERLAPPED RangeStart(std::uint64_t offset)
{
    OVERLAPPED overlapped{};
    overlapped.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFu);
    overlapped.OffsetHigh = static_cast<DWORD>(offset >> 32);
    return overlapped;
}
} // namespace

ScopedFileRangeHold::ScopedFileRangeHold(const std::filesystem::path& path, std::uint64_t offset, HeldAccess denied)
    : m_Offset(offset)
{
    const HANDLE handle = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return;
    m_Handle = handle;
    // A shared lock lets every handle read the range and denies every handle a write to it.
    const DWORD exclusive = denied == HeldAccess::ReadAndWrite ? LOCKFILE_EXCLUSIVE_LOCK : 0;
    OVERLAPPED start = RangeStart(m_Offset);
    m_Held = ::LockFileEx(handle, LOCKFILE_FAIL_IMMEDIATELY | exclusive, 0, kLength, 0, &start) != 0;
}

ScopedFileRangeHold::~ScopedFileRangeHold()
{
    if (!m_Handle)
        return;
    if (m_Held)
    {
        OVERLAPPED start = RangeStart(m_Offset);
        ::UnlockFileEx(m_Handle, 0, kLength, 0, &start);
    }
    ::CloseHandle(m_Handle);
}

} // namespace GameEngine::TestUtils

#endif
