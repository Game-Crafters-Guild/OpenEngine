#include "Jobs/PipeTransport.h"
#include "Jobs/HotReloadTestHooks.h"
#include "Logger/Logger.h"
#include "Platform/Shell.h"
#include "Platform/WideText.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>

#if defined(PLATFORM_WINDOWS)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(PLATFORM_LINUX) || defined(PLATFORM_MACOS)
#include <cstring>
#include <errno.h>
#include <filesystem>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#endif

namespace GameEngine
{

// Shared helper to read integer tuning values from the environment
static int GetEnvInt(const char* k, int defv)
{
    const char* v = std::getenv(k);
    if (!v)
        return defv;
    try
    {
        return std::max(1, std::stoi(v));
    }
    catch (...)
    {
        return defv;
    }
}

// A cold full compile takes tens of seconds. A host that sends no reply in five minutes is stuck, and its
// caller (the start thread, a job, or the shutdown that waits for that job) must go on without it.
static constexpr std::chrono::milliseconds kCompileReplyLimit = std::chrono::minutes(5);
static std::atomic<int64_t> s_CompileReplyLimitForTestsMs{0};

void SetCompileReplyLimitForTests(std::chrono::milliseconds limit)
{
    s_CompileReplyLimitForTestsMs.store(limit.count(), std::memory_order_relaxed);
}

std::chrono::milliseconds CompileReplyLimit()
{
    const int64_t testLimitMs = s_CompileReplyLimitForTestsMs.load(std::memory_order_relaxed);
    return testLimitMs > 0 ? std::chrono::milliseconds(testLimitMs) : kCompileReplyLimit;
}

#if defined(PLATFORM_LINUX) || defined(PLATFORM_MACOS)
// Compute the base directory for Unix domain sockets, honoring GE_PIPE_PATH and
// using XDG_RUNTIME_DIR (Linux) or TMPDIR (macOS) with sensible fallbacks.
static std::string GetPipeBaseDirectory()
{
    if (const char* overrideDir = std::getenv("GE_PIPE_PATH"))
    {
        if (overrideDir[0] != '\0')
            return std::string(overrideDir);
    }

#if defined(PLATFORM_LINUX)
    if (const char* xdg = std::getenv("XDG_RUNTIME_DIR"))
    {
        if (xdg[0] != '\0')
        {
            std::string base(xdg);
            if (!base.empty() && base.back() != '/')
                base.push_back('/');
            base += "gameengine-compile-server";
            return base;
        }
    }

    // Fallback: per-user directory under /tmp
    uid_t uid = getuid();
    std::string base = "/tmp/gameengine-";
    base += std::to_string(static_cast<unsigned long long>(uid));
    base += "/compile_server";
    return base;
#elif defined(PLATFORM_MACOS)
    // NOTE: macOS enforces a strict ~104 byte limit on Unix domain socket paths.
    // TMPDIR is often a very long per-user path (e.g. /var/folders/...) which,
    // when combined with our pipe name, can exceed this limit and cause the
    // client to fail to connect.
    //
    // Prefer a short, stable base directory under /tmp. Callers can override
    // this via GE_PIPE_PATH if desired.
    return std::string("/tmp/gameengine-compile-server");
#endif
}
// The process id of the socket's peer, or 0 when the OS does not tell.
static int PeerProcessId(int socketFd)
{
#if defined(PLATFORM_MACOS)
    pid_t pid = 0;
    socklen_t size = sizeof(pid);
    if (::getsockopt(socketFd, SOL_LOCAL, LOCAL_PEERPID, &pid, &size) != 0)
        return 0;
    return static_cast<int>(pid);
#else
    ucred credentials{};
    socklen_t size = sizeof(credentials);
    if (::getsockopt(socketFd, SOL_SOCKET, SO_PEERCRED, &credentials, &size) != 0)
        return 0;
    return static_cast<int>(credentials.pid);
#endif
}

PipeReplyEnd ReadPipeReplyLine(int socketFd, std::string& outResponse, int idleTimeoutMs, int busyPeerPid)
{
    char buffer[4096];
    outResponse.clear();
    const auto idle = std::chrono::milliseconds(idleTimeoutMs);
    const auto start = std::chrono::steady_clock::now();
    const auto limitAt = start + CompileReplyLimit();
    auto deadline = start + idle;
    for (;;)
    {
        const auto now = std::chrono::steady_clock::now();
        if (busyPeerPid > 0 && now >= limitAt)
            return PipeReplyEnd::HostPastLimit;
        const auto waitUntil = busyPeerPid > 0 ? std::min(deadline, limitAt) : deadline;
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(waitUntil - now);
        pollfd readable{socketFd, POLLIN, 0};
        const int ready = ::poll(&readable, 1, static_cast<int>(std::max<int64_t>(0, left.count())));
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
        {
            Logger::Log::Warning("[PipeTransport] poll(response) failed (errno={})", errno);
            return PipeReplyEnd::NoLine;
        }
        if (ready == 0)
        {
            if (busyPeerPid > 0 && Platform::IsProcessRunning(busyPeerPid))
            {
                deadline = std::chrono::steady_clock::now() + idle;
                continue;
            }
            Logger::Log::Warning("[PipeTransport] Response timeout after {}ms", idleTimeoutMs);
            break;
        }
        const ssize_t n = ::recv(socketFd, buffer, sizeof(buffer), 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
        {
            Logger::Log::Warning("[PipeTransport] recv(response) failed (errno={})", errno);
            return PipeReplyEnd::NoLine;
        }
        if (n == 0)
            break;

        outResponse.append(buffer, buffer + n);
        if (outResponse.find('\n') != std::string::npos)
            return PipeReplyEnd::Line;
        if (outResponse.size() > 1'000'000)
        {
            Logger::Log::Warning("[PipeTransport] Response exceeded 1MB cap, truncating");
            break;
        }
        deadline = std::chrono::steady_clock::now() + idle;
    }
    if (outResponse.empty())
        Logger::Log::Warning("[PipeTransport] Empty response from server");
    else
        Logger::Log::Warning("[PipeTransport] Response ended without a line end ({} bytes)", outResponse.size());
    return PipeReplyEnd::NoLine;
}

std::filesystem::path PipeSocketPath(const std::string& pipeNameUtf8)
{
    return std::filesystem::path(GetPipeBaseDirectory()) / (pipeNameUtf8 + ".sock");
}
#endif // PLATFORM_LINUX || PLATFORM_MACOS

PipeTransport::PipeTransport()
{
#if defined(PLATFORM_WINDOWS)
    m_Handle = INVALID_HANDLE_VALUE;
    m_PipeName = L"\\\\.\\pipe\\GE_CompileServer_default";
#elif defined(PLATFORM_LINUX) || defined(PLATFORM_MACOS)
    m_SocketFd = -1;
    m_PipeNameUtf8 = "GE_CompileServer_default";
    m_SocketPath.clear();
#else
    // Unsupported platform; nothing to initialize.
#endif
}

PipeTransport::PipeTransport(const std::string& pipeNameUtf8)
{
#if defined(PLATFORM_WINDOWS)
    m_Handle = INVALID_HANDLE_VALUE;
    std::wstring pipeName = Platform::Utf8ToWide(pipeNameUtf8);
    if (pipeName.rfind(L"\\\\.\\pipe\\", 0) == 0)
        m_PipeName = pipeName;
    else
        m_PipeName = L"\\\\.\\pipe\\" + pipeName;
#elif defined(PLATFORM_LINUX) || defined(PLATFORM_MACOS)
    m_SocketFd = -1;
    m_PipeNameUtf8 = pipeNameUtf8;
    m_SocketPath.clear();
#else
    (void)pipeNameUtf8;
#endif
}

#if defined(PLATFORM_WINDOWS)
PipeTransport::PipeTransport(const std::wstring& pipeName)
{
    m_Handle = INVALID_HANDLE_VALUE;
    if (pipeName.rfind(L"\\\\.\\pipe\\", 0) == 0)
        m_PipeName = pipeName;
    else
        m_PipeName = L"\\\\.\\pipe\\" + pipeName;
}
#endif

PipeTransport::~PipeTransport()
{
    Close();
}

namespace
{
#if defined(PLATFORM_WINDOWS)
static bool ConnectWindowsImpl(void*& outHandle, const std::wstring& pipeName, int attempts, int waitMs, int sleepMs, bool logOnTimeout)
{
    const wchar_t* name = pipeName.empty() ? L"\\\\.\\pipe\\GE_CompileServer_default" : pipeName.c_str();

    DWORD firstErr = 0;
    for (int i = 0; i < attempts; ++i)
    {
        HANDLE h = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE)
        {
            outHandle = h;
            return true;
        }

        DWORD err = GetLastError();
        if (i == 0)
            firstErr = err;

        // Special-case: even for single-attempt probes, a busy pipe can become available
        // quickly. If we can wait briefly, retry CreateFile once after WaitNamedPipeW.
        if (err == ERROR_PIPE_BUSY && waitMs > 0)
        {
            if (WaitNamedPipeW(name, (DWORD)waitMs))
            {
                HANDLE h2 = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h2 != INVALID_HANDLE_VALUE)
                {
                    outHandle = h2;
                    return true;
                }
            }
        }

        if (i + 1 < attempts)
        {
            if (err != ERROR_PIPE_BUSY)
            {
                // For missing pipe / transient errors, sleep briefly to avoid busy-looping.
                if (sleepMs > 0)
                    Sleep((DWORD)sleepMs);
            }
        }
    }

    if (logOnTimeout)
        Logger::Log::Debug("[PipeTransport] Connect timeout (first error={})", (int)firstErr);
    return false;
}
#elif defined(PLATFORM_LINUX) || defined(PLATFORM_MACOS)
static bool ConnectUnixImpl(int& outSocketFd,
                            std::string& inOutSocketPath,
                            const std::string& pipeNameUtf8,
                            int attempts,
                            int waitMs,
                            bool logOnTimeout)
{
    if (outSocketFd != -1)
    {
        ::close(outSocketFd);
        outSocketFd = -1;
    }

    std::string baseDir = GetPipeBaseDirectory();
    std::filesystem::path basePath(baseDir);
    std::error_code ec;
    std::filesystem::create_directories(basePath, ec);
    if (ec)
    {
        // This is primarily an infra convenience; failures shouldn't be fatal for a connect probe.
        Logger::Log::Debug("[PipeTransport] Failed to create socket directory '{}': {}", baseDir, ec.message());
    }

    std::filesystem::path socketPath = PipeSocketPath(pipeNameUtf8);
    inOutSocketPath = socketPath.string();

    if (inOutSocketPath.size() >= sizeof(sockaddr_un{}.sun_path))
    {
        const size_t maxLen = sizeof(sockaddr_un{}.sun_path) - 1; // reserve NUL terminator
        Logger::Log::Warning(
            "[PipeTransport] Socket path too long (len={} max={}): '{}'. "
            "Set GE_PIPE_PATH to a shorter directory (e.g. /tmp/gameengine-compile-server).",
            inOutSocketPath.size(),
            maxLen,
            inOutSocketPath);
        return false;
    }

    int lastErr = 0;
    for (int i = 0; i < attempts; ++i)
    {
        int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd == -1)
        {
            lastErr = errno;
            Logger::Log::Warning("[PipeTransport] socket(AF_UNIX) failed (errno={})", lastErr);
            break;
        }

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::memset(addr.sun_path, 0, sizeof(addr.sun_path));
        std::memcpy(addr.sun_path, inOutSocketPath.c_str(), inOutSocketPath.size());

        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0)
        {
            outSocketFd = fd;
            return true;
        }

        lastErr = errno;
        ::close(fd);

        if (i + 1 < attempts && waitMs > 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
        }
    }

    if (logOnTimeout)
        Logger::Log::Debug("[PipeTransport] Unix socket connect timeout (errno={})", lastErr);
    return false;
}
#endif
} // namespace

bool PipeTransport::Connect()
{
#if defined(PLATFORM_WINDOWS)
    const int kAttempts = GetEnvInt("GE_PIPE_CONNECT_ATTEMPTS", 50);
    const int kWaitMs = GetEnvInt("GE_PIPE_WAIT_MS", 200);
    // Preserve legacy behavior: bounded retry loop with small waits.
    Close();
    return ConnectWindowsImpl(m_Handle, m_PipeName, kAttempts, kWaitMs, /*sleepMs=*/100, /*logOnTimeout=*/true);
#elif defined(PLATFORM_LINUX) || defined(PLATFORM_MACOS)
    const int kAttempts = GetEnvInt("GE_PIPE_CONNECT_ATTEMPTS", 50);
    const int kWaitMs = GetEnvInt("GE_PIPE_WAIT_MS", 200);
    return ConnectUnixImpl(m_SocketFd, m_SocketPath, m_PipeNameUtf8, kAttempts, kWaitMs, /*logOnTimeout=*/true);
#else
    return false;
#endif
}

bool PipeTransport::TryConnectOnce(int waitMs)
{
#if defined(PLATFORM_WINDOWS)
    Close();
    return ConnectWindowsImpl(m_Handle, m_PipeName, /*attempts=*/1, /*waitMs=*/waitMs, /*sleepMs=*/0, /*logOnTimeout=*/false);
#elif defined(PLATFORM_LINUX) || defined(PLATFORM_MACOS)
    return ConnectUnixImpl(m_SocketFd, m_SocketPath, m_PipeNameUtf8, /*attempts=*/1, /*waitMs=*/std::max(0, waitMs), /*logOnTimeout=*/false);
#else
    (void)waitMs;
    return false;
#endif
}

bool PipeTransport::SendRequest(const std::string& requestJson, std::string& outResponse)
{
    m_HostPastReplyLimit = 0;
#if defined(PLATFORM_WINDOWS)
    if (m_Handle == INVALID_HANDLE_VALUE)
    {
        Logger::Log::Warning("[PipeTransport] SendRequest called with invalid handle");
        return false;
    }
    DWORD written = 0;
    if (!WriteFile((HANDLE)m_Handle, requestJson.data(), (DWORD)requestJson.size(), &written, nullptr))
    {
        DWORD err = GetLastError();
        Logger::Log::Warning("[PipeTransport] WriteFile(request) failed (err={})", (unsigned)err);
        return false;
    }
    char nl = '\n';
    if (!WriteFile((HANDLE)m_Handle, &nl, 1, &written, nullptr))
    {
        DWORD err = GetLastError();
        Logger::Log::Warning("[PipeTransport] WriteFile(newline) failed (err={})", (unsigned)err);
        return false;
    }

    // Read a single line response (up to a cap)
    char buffer[4096];
    DWORD read = 0;
    outResponse.clear();
    const int kRespTimeoutMs = GetEnvInt("GE_PIPE_RESPONSE_TIMEOUT_MS", 15000);
    const int kPollMs = GetEnvInt("GE_PIPE_RESPONSE_POLL_MS", 10);
    // A control message (__version__, __shutdown__) has the deadline; a compile sends no byte until it ends,
    // so it waits while the host process lives, for CompileReplyLimit() at most.
    ULONG busyServerPid = 0;
    if (!requestJson.starts_with("__") && !GetNamedPipeServerProcessId((HANDLE)m_Handle, &busyServerPid))
        busyServerPid = 0;
    const ULONGLONG start = GetTickCount64();
    const ULONGLONG limitAt = start + static_cast<ULONGLONG>(CompileReplyLimit().count());
    ULONGLONG deadline = start + static_cast<ULONGLONG>(kRespTimeoutMs);
    for (;;)
    {
        // Avoid indefinite blocking if the server wedges: poll for available bytes with a timeout.
        DWORD avail = 0;
        if (!PeekNamedPipe((HANDLE)m_Handle, nullptr, 0, nullptr, &avail, nullptr))
        {
            DWORD err = GetLastError();
            Logger::Log::Warning("[PipeTransport] PeekNamedPipe failed (err={})", (unsigned)err);
            break;
        }
        if (avail == 0)
        {
            const ULONGLONG now = GetTickCount64();
            if (busyServerPid != 0 && now >= limitAt)
            {
                m_HostPastReplyLimit = static_cast<int>(busyServerPid);
                return false;
            }
            if (now >= deadline)
            {
                if (busyServerPid != 0 && Platform::IsProcessRunning(static_cast<int>(busyServerPid)))
                {
                    deadline += static_cast<ULONGLONG>(kRespTimeoutMs);
                    continue;
                }
                Logger::Log::Warning("[PipeTransport] Response timeout after {}ms", kRespTimeoutMs);
                break;
            }
            Sleep(static_cast<DWORD>(kPollMs));
            continue;
        }

        DWORD toRead = (DWORD)std::min<size_t>(sizeof(buffer), static_cast<size_t>(avail));
        if (!ReadFile((HANDLE)m_Handle, buffer, toRead, &read, nullptr))
        {
            DWORD err = GetLastError();
            Logger::Log::Warning("[PipeTransport] ReadFile failed (err={})", (unsigned)err);
            break;
        }
        if (read == 0)
            break;
        outResponse.append(buffer, buffer + read);
        if (!outResponse.empty() && outResponse.find('\n') != std::string::npos)
            break;
        if (outResponse.size() > 1'000'000)
        {
            Logger::Log::Warning("[PipeTransport] Response exceeded 1MB cap, truncating");
            break; // sanity
        }

        // We made progress; extend the deadline.
        deadline = GetTickCount64() + static_cast<ULONGLONG>(kRespTimeoutMs);
    }
    const bool wholeLine = outResponse.find('\n') != std::string::npos;
    if (outResponse.empty())
        Logger::Log::Warning("[PipeTransport] Empty response from server");
    else if (!wholeLine)
        Logger::Log::Warning("[PipeTransport] Response ended without a line end ({} bytes)", outResponse.size());
    return wholeLine;
#elif defined(PLATFORM_LINUX) || defined(PLATFORM_MACOS)
    if (m_SocketFd < 0)
    {
        Logger::Log::Warning("[PipeTransport] SendRequest called with invalid socket");
        return false;
    }

    std::string payload = requestJson;
    payload.push_back('\n');

    const char* data = payload.data();
    size_t remaining = payload.size();
    while (remaining > 0)
    {
        ssize_t n = ::send(m_SocketFd, data, remaining, 0);
        if (n <= 0)
        {
            Logger::Log::Warning("[PipeTransport] send(request) failed (errno={})", errno);
            return false;
        }
        data += n;
        remaining -= static_cast<size_t>(n);
    }

    // The host serves one connection at a time and sends no byte until a compile ends, so a compile, and a
    // __version__ behind another client's compile, wait while the host process lives, for CompileReplyLimit() at
    // most. __shutdown__ has the deadline.
    const int busyPeerPid = requestJson == "__shutdown__" ? 0 : PeerProcessId(m_SocketFd);
    const PipeReplyEnd end = ReadPipeReplyLine(m_SocketFd, outResponse, GetEnvInt("GE_PIPE_RESPONSE_TIMEOUT_MS", 15000), busyPeerPid);
    if (end == PipeReplyEnd::HostPastLimit)
        m_HostPastReplyLimit = busyPeerPid;
    return end == PipeReplyEnd::Line;
#else
    (void)requestJson;
    (void)outResponse;
    return false;
#endif
}

void PipeTransport::Close()
{
#if defined(PLATFORM_WINDOWS)
    if (m_Handle != INVALID_HANDLE_VALUE)
    {
        CloseHandle((HANDLE)m_Handle);
        m_Handle = INVALID_HANDLE_VALUE;
    }
#elif defined(PLATFORM_LINUX) || defined(PLATFORM_MACOS)
    if (m_SocketFd >= 0)
    {
        ::close(m_SocketFd);
        m_SocketFd = -1;
    }
#endif
}

} // namespace GameEngine
