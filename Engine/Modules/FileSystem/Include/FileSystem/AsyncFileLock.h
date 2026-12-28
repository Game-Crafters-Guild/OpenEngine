#pragma once

#include <filesystem>
#include <string>

namespace GameEngine::FileSystem
{

/// An exclusive lock on a stable sidecar for the web, held from the answer to the end of the object; elsewhere, use
/// ScopedFileLock. It is a Web Lock, which excludes each other tab of the origin and makes no file. The browser answers
/// and frees only while the calling thread runs its event loop, so a caller that waits must let it run, and must end
/// the wait itself: another tab can hold the lock for any time. Use an object on the thread that made it.
class AsyncFileLock
{
  public:
    explicit AsyncFileLock(const std::filesystem::path& lockFile);
    ~AsyncFileLock();
    AsyncFileLock(const AsyncFileLock&) = delete;
    AsyncFileLock& operator=(const AsyncFileLock&) = delete;

    /// False while another holder has the lock and while the browser has not answered.
    bool IsAnswered() const;
    /// False until the answer, and when the browser refuses the lock: destructive callers must fail closed.
    bool IsLocked() const;
    /// Why the browser refused the lock; empty in each other case.
    std::string FailureReason() const;

  private:
    int m_Request; // the number of the request in the page's table
};

} // namespace GameEngine::FileSystem
