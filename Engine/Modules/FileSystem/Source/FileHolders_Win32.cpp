#include "FileHolders_Win32.h"

#include "Types/PathUtils.h"

#include <atomic>
#include <cstddef>
#include <exception>
#include <memory>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// winternl.h needs windows.h first.
#include <winternl.h>

// ntifs.h of the driver kit declares it; ntdll.lib has it.
extern "C" NTSTATUS NTAPI NtQueryInformationFile(HANDLE file, IO_STATUS_BLOCK* status, void* information, ULONG size,
                                                 FILE_INFORMATION_CLASS kind);

namespace GameEngine::FileSystem
{
namespace
{
// FileProcessIdsUsingFileInformation of ntifs.h and what it gives. It is a system interface that a later Windows can
// refuse; no program is named then. The Restart Manager gives the same programs, but takes seconds on a busy machine.
const auto kProcessIdsUsingFile = static_cast<FILE_INFORMATION_CLASS>(47);
struct ProcessIdsUsingFile
{
    ULONG Count;
    ULONG_PTR Ids[1]; // Count ids
};

// True while a question exists.
std::atomic<bool> s_IsAsking{false};

// A question to Windows. The thread that asks and the save that waits own it together, and the thread uses nothing
// else, so it can go on after the save. When the process ends first, Windows ends the thread and closes its file.
struct HolderQuestion
{
    explicit HolderQuestion(const std::filesystem::path& file)
        : File(file)
        , IsOnlyOne(!s_IsAsking.exchange(true))
    {
    }
    ~HolderQuestion()
    {
        if (IsOnlyOne)
            s_IsAsking.store(false);
    }
    HolderQuestion(const HolderQuestion&) = delete;
    HolderQuestion& operator=(const HolderQuestion&) = delete;

    static constexpr std::size_t kMostHolders = 512;
    std::filesystem::path File;
    std::vector<ULONG_PTR> Answer = std::vector<ULONG_PTR>(1 + kMostHolders); // A ProcessIdsUsingFile.
    bool HasAnswer = false;
    const bool IsOnlyOne; // Last: a member before it can throw for lack of memory.
};

// Leaves HasAnswer false when Windows does not say. Asks for no memory: an exception would end the program here.
void Ask(HolderQuestion& question)
{
    // An open for the attributes alone shares with every other open, and the query does not count it. A folder is
    // refused here: a program that only works in a folder is no reason for a failed save.
    const HANDLE handle =
        ::CreateFileW(question.File.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return;
    IO_STATUS_BLOCK status{};
    const NTSTATUS result = ::NtQueryInformationFile(
        handle, &status, question.Answer.data(), static_cast<ULONG>(question.Answer.size() * sizeof(ULONG_PTR)),
        kProcessIdsUsingFile);
    ::CloseHandle(handle);
    question.HasAnswer = NT_SUCCESS(result);
}

// The processes that have `file` open now; empty when Windows does not say so within `limit`, or while the thread of an
// earlier question still runs: refused saves in a row start no second one.
std::vector<ULONG_PTR> FindHolders(const std::filesystem::path& file, std::chrono::milliseconds limit)
{
    const auto question = std::make_shared<HolderQuestion>(file);
    if (!question->IsOnlyOne)
        return {};
    // Windows looks at the open files of every process, and nothing can stop it before it has seen them all. A thread
    // and no job: this code is below the job system, and a worker must not block.
    std::thread asker([question] { Ask(*question); });
    if (::WaitForSingleObject(asker.native_handle(), static_cast<DWORD>(limit.count())) != WAIT_OBJECT_0)
    {
        asker.detach();
        return {};
    }
    asker.join();
    if (!question->HasAnswer)
        return {};
    const auto* const holders = reinterpret_cast<const ProcessIdsUsingFile*>(question->Answer.data());
    return {holders->Ids, holders->Ids + holders->Count};
}

// One program for the text: its file name and its process, or the process alone when this user may not ask for the
// name. Empty when the process has ended since the question.
std::string DescribeProgram(DWORD process)
{
    constexpr DWORD kSystemProcess = 4; // Windows holds in it the files that drivers and other PCs have open.
    const std::string number = " (process " + std::to_string(process) + ")";
    if (process == kSystemProcess)
        return "Windows itself" + number;
    std::wstring path(UNICODE_STRING_MAX_CHARS, L'\0');
    const HANDLE handle = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process);
    if (!handle)
        return ::GetLastError() == ERROR_INVALID_PARAMETER ? "" : "a program" + number;
    DWORD length = static_cast<DWORD>(path.size());
    const BOOL found = ::QueryFullProcessImageNameW(handle, 0, path.data(), &length);
    ::CloseHandle(handle);
    if (!found)
        return "a program" + number;
    path.resize(length);
    return "'" + PathToUtf8(std::filesystem::path(path).filename()) + "'" + number;
}

std::string TextOfHolders(const std::filesystem::path& file, std::chrono::milliseconds limit)
{
    constexpr std::size_t kMostNames = 3;
    std::string names;
    std::size_t named = 0;
    std::size_t more = 0;
    bool isHeldHere = false;
    for (const ULONG_PTR id : FindHolders(file, limit))
    {
        const DWORD process = static_cast<DWORD>(id);
        if (process == ::GetCurrentProcessId())
        {
            isHeldHere = true;
            continue;
        }
        if (named == kMostNames)
        {
            ++more;
            continue;
        }
        const std::string program = DescribeProgram(process);
        if (program.empty())
            continue;
        names += (named++ == 0 ? "" : ", ") + program;
    }
    if (names.empty())
        return isHeldHere ? "this program itself has the file open" : "";
    if (more > 0)
        names += " and " + std::to_string(more) + " more";
    return "the file is open in " + names + (isHeldHere ? ", and in this program itself" : "");
}
} // namespace

std::string DescribeFileHolders(const std::filesystem::path& file, std::chrono::milliseconds limit)
{
    try
    {
        return TextOfHolders(file, limit);
    }
    catch (const std::exception&)
    {
        // No memory, or no thread.
        return {}; // The caller still has to clean up after the refused save and to give its reason.
    }
}

} // namespace GameEngine::FileSystem
