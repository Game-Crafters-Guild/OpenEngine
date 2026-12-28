#include "FileSystem/ScopedFileLock.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"
#include "Types/PathUtils.h"

#include <cassert>
#include <cerrno>
#include <system_error>

#if defined(_WIN32)
#include <type_traits>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace GameEngine::FileSystem
{

#if defined(_WIN32)
static_assert(std::is_same_v<HANDLE, void*>, "ScopedFileLock stores the Win32 HANDLE as void*");
#endif

ScopedFileLock::ScopedFileLock(const std::filesystem::path& lockFile, Mode mode, bool wait)
{
    assert(!NoFileIoScope::IsOn() && "ScopedFileLock opens a lock file inside a NoFileIoScope mark");
#if defined(_WIN32)
    std::filesystem::path extendedLockFile;
    m_Handle = ::CreateFileW(SystemPathOf(lockFile, extendedLockFile).c_str(), GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (m_Handle == INVALID_HANDLE_VALUE)
    {
        // The error is read first: the conversion of the path can call the system.
        const DWORD openError = ::GetLastError();
        m_FailureReason = "could not open '" + PathToNativeUtf8(lockFile) + "': " +
                          std::system_category().message(static_cast<int>(openError));
    }
    else
    {
        OVERLAPPED ov{};
        const DWORD flags = (mode == Mode::Exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0) |
                            (wait ? 0 : LOCKFILE_FAIL_IMMEDIATELY);
        if (!::LockFileEx(m_Handle, flags, 0, 1, 0, &ov))
        {
            const DWORD lockError = ::GetLastError();
            m_HeldByAnotherHolder = !wait && lockError == ERROR_LOCK_VIOLATION;
            ::CloseHandle(m_Handle);
            m_Handle = INVALID_HANDLE_VALUE;
            m_FailureReason = "could not lock '" + PathToNativeUtf8(lockFile) + "': " +
                              std::system_category().message(static_cast<int>(lockError));
        }
    }
#else
    do
    {
        m_Fd = ::open(lockFile.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    } while (m_Fd < 0 && errno == EINTR);
    if (m_Fd < 0)
    {
        // The error is read first: the conversion of the path can allocate, which can set errno.
        const int openError = errno;
        m_FailureReason = "could not open '" + PathToNativeUtf8(lockFile) + "': " +
                          std::generic_category().message(openError);
    }
    else
    {
        const int flags = (mode == Mode::Exclusive ? LOCK_EX : LOCK_SH) | (wait ? 0 : LOCK_NB);
        int lockResult = 0;
        do
        {
            lockResult = ::flock(m_Fd, flags);
        } while (lockResult != 0 && errno == EINTR);
        if (lockResult != 0)
        {
            const int lockError = errno;
            m_HeldByAnotherHolder = !wait && (lockError == EWOULDBLOCK || lockError == EAGAIN);
            ::close(m_Fd);
            m_Fd = -1;
            m_FailureReason = "could not lock '" + PathToNativeUtf8(lockFile) + "': " +
                              std::generic_category().message(lockError);
        }
    }
#endif
#if defined(_WIN32)
    m_Locked = m_Handle != INVALID_HANDLE_VALUE;
#else
    m_Locked = m_Fd >= 0;
#endif
}

ScopedFileLock::~ScopedFileLock()
{
#if defined(_WIN32)
    if (m_Handle != INVALID_HANDLE_VALUE)
    {
        OVERLAPPED ov{};
        ::UnlockFileEx(m_Handle, 0, 1, 0, &ov);
        ::CloseHandle(m_Handle);
    }
#else
    if (m_Fd >= 0)
        ::close(m_Fd);
#endif
}

} // namespace GameEngine::FileSystem
