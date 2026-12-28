#pragma once

#include "Platform/Shell.h"
#include "Types/ParseNumber.h"

#include "../HangGuard.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <signal.h>
#endif

namespace GameEngine::VCSTestSupport
{

inline std::filesystem::path ProcessStreamProbePath()
{
    const std::filesystem::path self = Platform::GetExecutablePath();
    if (self.empty())
        return {};
#if defined(_WIN32)
    return self.parent_path() / "ProcessStreamProbe.exe";
#else
    return self.parent_path() / "ProcessStreamProbe";
#endif
}

// The run time of a child that only the code under test may end: a child that is gone before the hang guard was ended
// by it.
inline constexpr std::chrono::milliseconds kOutlivesTheHangGuard = Tests::kHangGuard * 2;

// Runs `attempt` with a time limit that doubles from `first`, until it returns true because the child came far enough
// before the limit. The limit starts with the child, and a machine with every core busy runs a new child late.
inline testing::AssertionResult ComesFarEnoughInTime(std::chrono::milliseconds first,
                                                     const std::function<bool(std::chrono::milliseconds)>& attempt)
{
    for (std::chrono::milliseconds limit = first; limit < Tests::kHangGuard; limit *= 2)
        if (attempt(limit))
            return testing::AssertionSuccess();
    return testing::AssertionFailure() << "the child did not come far enough under any time limit below the hang guard";
}

struct ChildTreePids
{
    std::uint64_t Child = 0;
    std::uint64_t Grandchild = 0;
};

inline std::optional<ChildTreePids> TryReadPidFile(const std::filesystem::path& pidFile)
{
    std::error_code error;
    if (!std::filesystem::is_regular_file(pidFile, error))
        return std::nullopt;
    std::ifstream input(pidFile);
    if (!input)
        return std::nullopt;

    ChildTreePids pids;
    std::string line;
    while (std::getline(input, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        constexpr std::string_view kChildPrefix = "child=";
        constexpr std::string_view kGrandchildPrefix = "grandchild=";
        if (line.starts_with(kChildPrefix))
        {
            if (const auto parsed = ParseUnsigned(std::string_view(line).substr(kChildPrefix.size())))
                pids.Child = *parsed;
        }
        else if (line.starts_with(kGrandchildPrefix))
        {
            if (const auto parsed = ParseUnsigned(std::string_view(line).substr(kGrandchildPrefix.size())))
                pids.Grandchild = *parsed;
        }
    }
    if (pids.Child == 0 || pids.Grandchild == 0)
        return std::nullopt;
    return pids;
}

inline std::optional<ChildTreePids> WaitForPidFile(const std::filesystem::path& pidFile,
                                                   std::chrono::milliseconds limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (const auto pids = TryReadPidFile(pidFile))
            return pids;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return TryReadPidFile(pidFile);
}

// Watches a process that a test started, and ends it with this object when it still runs. Make the object while the
// process runs: the system can give the id of an ended process to a program that no test started.
class WatchedProcess
{
public:
    explicit WatchedProcess(std::uint64_t pid)
#if !defined(_WIN32)
        : m_Pid(pid)
#endif
    {
#if defined(_WIN32)
        if (pid > 0)
        {
            m_Handle = ::OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid));
            if (m_Handle != nullptr)
            {
                m_CanTerminate = true;
            }
            else if (::GetLastError() == ERROR_ACCESS_DENIED)
            {
                // Retry with SYNCHRONIZE only so access denial never reads as already dead.
                m_Handle = ::OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
                m_AccessDenied = (m_Handle == nullptr);
            }
        }
#endif
    }

    ~WatchedProcess()
    {
#if defined(_WIN32)
        if (m_Handle != nullptr)
        {
            if (m_CanTerminate && ::WaitForSingleObject(m_Handle, 0) == WAIT_TIMEOUT)
            {
                ::TerminateProcess(m_Handle, 1);
                ::WaitForSingleObject(m_Handle, 2000);
            }
            ::CloseHandle(m_Handle);
        }
#else
        if (m_Pid > 0 && !IsDead())
        {
            ::kill(static_cast<pid_t>(m_Pid), SIGKILL);
            (void)WaitUntilDead(std::chrono::milliseconds(1000));
        }
#endif
    }

    WatchedProcess(const WatchedProcess&) = delete;
    WatchedProcess& operator=(const WatchedProcess&) = delete;

    bool IsAlive() const
    {
#if defined(_WIN32)
        return m_Handle != nullptr && ::WaitForSingleObject(m_Handle, 0) == WAIT_TIMEOUT;
#else
        return !IsDead();
#endif
    }

    bool IsDead() const
    {
#if defined(_WIN32)
        if (m_AccessDenied)
            return false;
        if (m_Handle == nullptr)
            return true;
        return ::WaitForSingleObject(m_Handle, 0) == WAIT_OBJECT_0;
#else
        m_EndSeen = m_EndSeen || m_Pid == 0 || (::kill(static_cast<pid_t>(m_Pid), 0) != 0 && errno == ESRCH);
        return m_EndSeen;
#endif
    }

    bool WaitUntilDead(std::chrono::milliseconds limit) const
    {
#if defined(_WIN32)
        if (m_AccessDenied)
            return false;
        if (m_Handle == nullptr)
            return true;
        const DWORD waitMs = limit.count() > 0 ? static_cast<DWORD>(limit.count()) : 0u;
        return ::WaitForSingleObject(m_Handle, waitMs) == WAIT_OBJECT_0;
#else
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (IsDead())
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return IsDead();
#endif
    }

private:
#if defined(_WIN32)
    HANDLE m_Handle = nullptr;
    bool m_CanTerminate = false;
    bool m_AccessDenied = false;
#else
    std::uint64_t m_Pid = 0;
    mutable bool m_EndSeen = false; // from here on, the id can belong to another process
#endif
};

// The two processes of a pid file.
struct WatchedChildTree
{
    std::optional<WatchedProcess> Child;
    std::optional<WatchedProcess> Grandchild;

    // Watches both when `pidFile` has their ids. Call it while they run, until it returns true.
    bool Open(const std::filesystem::path& pidFile)
    {
        if (Child)
            return true;
        const std::optional<ChildTreePids> pids = TryReadPidFile(pidFile);
        if (!pids)
            return false;
        Child.emplace(pids->Child);
        Grandchild.emplace(pids->Grandchild);
        return true;
    }
};

} // namespace GameEngine::VCSTestSupport
