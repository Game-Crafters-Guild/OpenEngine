#include "Platform/ProcessTree.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <vector>

namespace GameEngine::Platform
{
namespace
{
constexpr UINT kTerminatedExitCode = 1;
constexpr std::size_t kFirstIds = 64; // the room for process ids of the first query

// Sets whether the end of the last handle of `job` ends the programs in it.
bool SetEndsWithItsHandle(HANDLE job, bool endsWithItsHandle)
{
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = endsWithItsHandle ? JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE : 0u;
    return ::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) != 0;
}

// The process ids in `job` now; empty when the system does not tell.
std::vector<ULONG_PTR> ProcessIdsOf(HANDLE job)
{
    constexpr std::size_t kHeaderIds = offsetof(JOBOBJECT_BASIC_PROCESS_ID_LIST, ProcessIdList) / sizeof(ULONG_PTR);
    std::vector<ULONG_PTR> buffer(kHeaderIds + kFirstIds);
    for (;;)
    {
        auto* list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buffer.data());
        const DWORD bytes = static_cast<DWORD>(buffer.size() * sizeof(ULONG_PTR));
        if (::QueryInformationJobObject(job, JobObjectBasicProcessIdList, list, bytes, nullptr))
            return {list->ProcessIdList, list->ProcessIdList + list->NumberOfProcessIdsInList};
        if (::GetLastError() != ERROR_MORE_DATA)
            return {};
        buffer.resize(buffer.size() * 2);
    }
}
} // namespace

ProcessTree::~ProcessTree()
{
    for (void* process : m_Terminated)
        ::CloseHandle(process);
    if (m_Job)
        ::CloseHandle(m_Job);
}

bool ProcessTree::Hold(void* process)
{
    assert(!m_Job && "ProcessTree::Hold: this object already holds a program");
    const HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (!job)
        return false;
    if (SetEndsWithItsHandle(job, true) && ::AssignProcessToJobObject(job, process))
    {
        m_Job = job;
        return true;
    }
    const DWORD error = ::GetLastError();
    ::CloseHandle(job);
    ::SetLastError(error);
    return false;
}

void ProcessTree::Terminate()
{
    if (!m_Job)
        return;
    // A program leaves the job before it closes its files, so the wait needs a handle of each, opened while it runs.
    for (const ULONG_PTR id : ProcessIdsOf(m_Job))
    {
        const HANDLE process =
            ::OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(id));
        BOOL isHeld = FALSE; // another program can have the id by now
        if (process && ::IsProcessInJob(process, m_Job, &isHeld) && isHeld)
            m_Terminated.push_back(process);
        else if (process)
            ::CloseHandle(process);
    }
    ::TerminateJobObject(m_Job, kTerminatedExitCode);
}

bool ProcessTree::WaitUntilEnded(std::chrono::milliseconds limit) const
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    for (void* process : m_Terminated)
    {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (::WaitForSingleObject(process, static_cast<DWORD>(std::max<long long>(left.count(), 0))) != WAIT_OBJECT_0)
            return false;
    }
    return true;
}

void ProcessTree::Release()
{
    if (!m_Job)
        return;
    SetEndsWithItsHandle(m_Job, false);
    ::CloseHandle(m_Job);
    m_Job = nullptr;
}
} // namespace GameEngine::Platform

#endif // _WIN32
