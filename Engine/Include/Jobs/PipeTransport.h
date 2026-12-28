#pragma once

#include "Jobs/IHotReloadTransport.h"
#include <chrono>
#include <filesystem>
#include <string>

namespace GameEngine
{

class PipeTransport : public IHotReloadTransport
{
  public:
    PipeTransport();
    explicit PipeTransport(const std::string& pipeNameUtf8);
#if defined(PLATFORM_WINDOWS)
    explicit PipeTransport(const std::wstring& pipeName);
#endif
    ~PipeTransport() override;

    bool Connect() override;
    // Single-attempt, low-latency connect probe (no internal retries, no timeout logging).
    // Useful for readiness polling and "is server up?" checks.
    bool TryConnectOnce(int waitMs = 0);
    bool SendRequest(const std::string& requestJson, std::string& outResponse) override;
    void Close() override;
    // The process id of the host that held the last request for CompileReplyLimit() with no reply, or 0.
    int HostPastReplyLimit() const { return m_HostPastReplyLimit; }

#if defined(PLATFORM_LINUX) || defined(PLATFORM_MACOS)
    // Diagnostics/testing helper: populated during Connect().
    const std::string& DebugGetSocketPath() const { return m_SocketPath; }
#endif

  private:
#if defined(PLATFORM_WINDOWS)
    void* m_Handle;          // HANDLE (void* to avoid windows.h in header)
    std::wstring m_PipeName; // L"\\.\\pipe\\GE_CompileServer_<WorkspaceId>"
#elif defined(PLATFORM_LINUX) || defined(PLATFORM_MACOS)
    int m_SocketFd;               // Unix domain socket fd
    std::string m_PipeNameUtf8;   // Logical pipe name (e.g., GE_CompileServer_<WorkspaceId>)
    std::string m_SocketPath;     // Full path to the Unix domain socket (for diagnostics)
#else
#   error "PipeTransport is not supported on this platform"
#endif
    int m_HostPastReplyLimit = 0;
};

// The longest a compile request waits for its reply while its host runs.
std::chrono::milliseconds CompileReplyLimit();

#if defined(PLATFORM_LINUX) || defined(PLATFORM_MACOS)
// How a reply read ended.
enum class PipeReplyEnd
{
    Line,           // a whole line came
    NoLine,         // end of stream, an error, or the deadline with no line
    HostPastLimit,  // process busyPeerPid ran for CompileReplyLimit() and sent no whole line
};

// Reads one reply line from a connected socket. Ends at the line's end, at end of stream, or after
// idleTimeoutMs (milliseconds) with no byte. While process busyPeerPid (0: none) runs, the wait goes on,
// for CompileReplyLimit() at most.
PipeReplyEnd ReadPipeReplyLine(int socketFd, std::string& outResponse, int idleTimeoutMs, int busyPeerPid);

// The path of the Unix domain socket of a pipe.
std::filesystem::path PipeSocketPath(const std::string& pipeNameUtf8);
#endif

} // namespace GameEngine
