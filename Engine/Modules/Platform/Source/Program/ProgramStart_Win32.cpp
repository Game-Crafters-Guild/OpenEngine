#include "Platform/ProgramStart.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

namespace GameEngine::Platform
{
namespace
{
bool IsInheritable(HANDLE handle)
{
    DWORD flags = 0;
    return handle != nullptr && handle != INVALID_HANDLE_VALUE && ::GetHandleInformation(handle, &flags) &&
           (flags & HANDLE_FLAG_INHERIT) != 0;
}

// The attribute of a start that names the only handles that the program inherits. The system reads them at the start.
class InheritedHandles
{
public:
    explicit InheritedHandles(std::vector<HANDLE> handles) : m_Handles(std::move(handles))
    {
        SIZE_T size = 0;
        ::InitializeProcThreadAttributeList(nullptr, 1, 0, &size); // gives the size and fails
        m_Storage.resize(size);
        const auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(m_Storage.data());
        if (!::InitializeProcThreadAttributeList(list, 1, 0, &size))
            return;
        m_List = list;
        m_IsValid = ::UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, m_Handles.data(),
                                                m_Handles.size() * sizeof(HANDLE), nullptr, nullptr) != 0;
    }
    ~InheritedHandles()
    {
        if (m_List)
            ::DeleteProcThreadAttributeList(m_List);
    }
    InheritedHandles(const InheritedHandles&) = delete;
    InheritedHandles& operator=(const InheritedHandles&) = delete;

    bool IsValid() const { return m_IsValid; }
    LPPROC_THREAD_ATTRIBUTE_LIST List() const { return m_List; }

private:
    std::vector<HANDLE> m_Handles;
    std::vector<std::byte> m_Storage;
    LPPROC_THREAD_ATTRIBUTE_LIST m_List = nullptr;
    bool m_IsValid = false;
};

// The system's error of the start; ERROR_SUCCESS when the program runs.
DWORD ErrorOfStart(ProgramStart& start, PROCESS_INFORMATION& started)
{
    // The system refuses a list that names a handle twice, names one that is not inheritable, or names none.
    std::vector<HANDLE> handles;
    for (void** stream : {&start.Stdin, &start.Stdout, &start.Stderr})
    {
        if (!IsInheritable(*stream))
            *stream = nullptr;
        else if (std::find(handles.begin(), handles.end(), *stream) == handles.end())
            handles.push_back(*stream);
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup.StartupInfo);
    DWORD flags = start.CreationFlags;
    std::optional<InheritedHandles> inherited;
    if (!handles.empty())
    {
        inherited.emplace(std::move(handles));
        if (!inherited->IsValid())
            return ::GetLastError();
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = start.Stdin;
        startup.StartupInfo.hStdOutput = start.Stdout;
        startup.StartupInfo.hStdError = start.Stderr;
        startup.lpAttributeList = inherited->List();
        flags |= EXTENDED_STARTUPINFO_PRESENT;
    }

    const bool hasEnvironment = !start.EnvironmentBlock.empty();
    if (hasEnvironment)
        flags |= CREATE_UNICODE_ENVIRONMENT;
    const BOOL isStarted = ::CreateProcessW(nullptr, start.CommandLine.data(), nullptr, nullptr,
                                            /*bInheritHandles=*/inherited.has_value(), flags,
                                            hasEnvironment ? start.EnvironmentBlock.data() : nullptr,
                                            start.WorkingDirectory.empty() ? nullptr : start.WorkingDirectory.c_str(),
                                            &startup.StartupInfo, &started);
    return isStarted ? ERROR_SUCCESS : ::GetLastError();
}
} // namespace

bool StartProgram(ProgramStart start, _PROCESS_INFORMATION& started)
{
    // Set again here: the end of the handle list may change it.
    const DWORD error = ErrorOfStart(start, started);
    ::SetLastError(error);
    return error == ERROR_SUCCESS;
}
} // namespace GameEngine::Platform

#endif // _WIN32
