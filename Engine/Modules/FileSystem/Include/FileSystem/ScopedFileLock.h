#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace GameEngine::FileSystem
{

/// A process-shared advisory lock on a stable sidecar, held for the object's lifetime.
/// Exclusive/blocking is the default for read-merge-write callers. Shared locks
/// pin resources; nonblocking exclusive locks can claim them for eviction.
/// Check IsLocked() before relying on exclusion; acquisition can fail.
///
/// A browser takes no lock at all: its filesystem's flock does not keep out
/// another tab, but it does block, and a sidecar left by a previous session
/// would then park the boot forever with no error. Use AsyncFileLock there.
class ScopedFileLock
{
  public:
    enum class Mode { Exclusive, Shared };
    explicit ScopedFileLock(const std::filesystem::path& lockFile,
                            Mode mode = Mode::Exclusive, bool wait = true);
    ~ScopedFileLock();
    /// False on unsupported platforms or acquisition failure; destructive callers must fail closed.
    bool IsLocked() const { return m_Locked; }
    /// True only when a non-blocking acquisition failed because another handle holds the lock.
    bool HeldByAnotherHolder() const { return m_HeldByAnotherHolder; }
    /// Why acquisition failed, naming the step, the lock file's path as UTF-8 and the system's error (on a platform
    /// that takes no locks, only that); empty while locked.
    const std::string& FailureReason() const { return m_FailureReason; }

    ScopedFileLock(const ScopedFileLock&) = delete;
    ScopedFileLock& operator=(const ScopedFileLock&) = delete;

  private:
    bool m_Locked = false;
    bool m_HeldByAnotherHolder = false;
    std::string m_FailureReason;
#if defined(_WIN32)
    // The Win32 HANDLE, stored as void* so this header includes no platform header.
    // The all-ones value is INVALID_HANDLE_VALUE: no file is open.
    void* m_Handle = reinterpret_cast<void*>(std::intptr_t{-1});
#elif !defined(__EMSCRIPTEN__)
    int m_Fd = -1;
#endif
};

} // namespace GameEngine::FileSystem
