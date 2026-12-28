#include "Platform/Shell.h"
#if !defined(_WIN32) && !defined(__APPLE__)
#include "LinuxDialogPaths.h"
#endif

#include "Logger/Logger.h"
#include "Platform/Process.h"
#include "Platform/ProgramStart.h"
#include "Platform/WideText.h"
#include "Program/ProgramLaunch_Win32.h"
#include "Types/PathUtils.h"

#include <atomic>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

// Windows headers must be included before shellapi/shlwapi so that
// macros like EXTERN_C and DECLSPEC_IMPORT are defined correctly.
#include <windows.h>

#include <shellapi.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cwctype>
#else
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

namespace GameEngine
{
namespace Platform
{

namespace
{

#if defined(_WIN32)
// Find a sensible owner HWND for native modal dialogs. GetActiveWindow()
// returns NULL when the calling thread doesn't own a window directly —
// common with GLFW-backed windows where the message thread is GLFW's,
// not the caller's. GetForegroundWindow() is also unreliable. As a
// fallback, enumerate top-level windows belonging to the current
// process and pick the largest visible one (the editor main window).
struct OwnerHwndScan
{
    HWND best = nullptr;
    LONG bestArea = 0;
    DWORD pid = 0;
};

BOOL CALLBACK PickLargestWindowProc(HWND hwnd, LPARAM param)
{
    auto* scan = reinterpret_cast<OwnerHwndScan*>(param);
    if (!IsWindowVisible(hwnd))
        return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != scan->pid)
        return TRUE;
    RECT rect{};
    if (!GetWindowRect(hwnd, &rect))
        return TRUE;
    const LONG w = rect.right - rect.left;
    const LONG h = rect.bottom - rect.top;
    if (w <= 0 || h <= 0)
        return TRUE;
    const LONG area = w * h;
    if (area > scan->bestArea)
    {
        scan->bestArea = area;
        scan->best = hwnd;
    }
    return TRUE;
}

HWND ResolveDialogOwnerHwnd()
{
    HWND hwnd = GetActiveWindow();
    const char* source = "GetActiveWindow";
    if (!hwnd)
    {
        hwnd = GetForegroundWindow();
        source = "GetForegroundWindow";
        if (hwnd)
        {
            // Only trust GetForegroundWindow if it belongs to us.
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid != ::GetCurrentProcessId())
                hwnd = nullptr;
        }
    }
    if (!hwnd)
    {
        OwnerHwndScan scan;
        scan.pid = ::GetCurrentProcessId();
        EnumWindows(&PickLargestWindowProc, reinterpret_cast<LPARAM>(&scan));
        hwnd = scan.best;
        source = "EnumWindows";
    }
    Logger::Log::Info("Shell: dialog owner HWND={} via {}", reinterpret_cast<void*>(hwnd), source);
    return hwnd;
}

void PrepareDialogForeground(HWND ownerHwnd)
{
    if (!ownerHwnd)
        return;
    AllowSetForegroundWindow(ASFW_ANY);
    if (IsIconic(ownerHwnd))
        ShowWindow(ownerHwnd, SW_RESTORE);
    SetForegroundWindow(ownerHwnd);
    BringWindowToTop(ownerHwnd);
}

// Worker that runs while pfd->Show() is blocking the calling thread.
// Polls for the modal dialog window owned by our process (any new
// top-level window created after Show() begins) and forces it to the
// foreground. Without this the dialog can render behind the editor's
// Vulkan swapchain on some setups (occurs intermittently — likely a
// Z-order race between SetForegroundWindow and the swapchain present).
struct DialogPromoteContext
{
    DWORD Pid = 0;
    HWND OwnerHwnd = nullptr;
    std::atomic<bool> Stop{false};
};

// The promoter looks for the dialog window once per interval, at most kPromoterAttemptCount times (3 s in total).
constexpr int kPromoterAttemptIntervalMs = 50;
constexpr int kPromoterAttemptCount = 60;
// The longest time that a closed dialog waits for its promoter to end.
constexpr DWORD kPromoterExitWaitMs = 1000;

DWORD WINAPI PromoteDialogToForegroundThread(LPVOID lpParam)
{
    auto* ctx = static_cast<DialogPromoteContext*>(lpParam);

    // Snapshot of windows already owned by our process (and the owner)
    // so we can pick out the dialog when it appears as a *new* window.
    struct Snapshot
    {
        DWORD pid;
        std::vector<HWND> existing;
    };
    Snapshot before{ctx->Pid, {}};
    EnumWindows([](HWND hwnd, LPARAM param) -> BOOL
    {
        auto* s = reinterpret_cast<Snapshot*>(param);
        DWORD windowPid = 0;
        GetWindowThreadProcessId(hwnd, &windowPid);
        if (windowPid == s->pid)
            s->existing.push_back(hwnd);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&before));

    HWND promoted = nullptr;
    int promoteAttemptMs = 0;
    // The dialog usually opens 100 to 300 ms after Show() starts.
    for (int attempt = 0; attempt < kPromoterAttemptCount && !ctx->Stop.load(); ++attempt)
    {
        Sleep(kPromoterAttemptIntervalMs);
        promoteAttemptMs = (attempt + 1) * kPromoterAttemptIntervalMs;
        struct Scan
        {
            DWORD pid;
            HWND owner;
            const std::vector<HWND>* existing;
            HWND found;
            wchar_t foundClassName[64];
        };
        Scan scan{ctx->Pid, ctx->OwnerHwnd, &before.existing, nullptr, {}};
        EnumWindows([](HWND hwnd, LPARAM param) -> BOOL
        {
            auto* s = reinterpret_cast<Scan*>(param);
            if (hwnd == s->owner)
                return TRUE;
            DWORD windowPid = 0;
            GetWindowThreadProcessId(hwnd, &windowPid);
            if (windowPid != s->pid)
                return TRUE;
            if (!IsWindowVisible(hwnd))
                return TRUE;
            // Skip windows that already existed before Show() was called.
            for (HWND existing : *s->existing)
            {
                if (existing == hwnd)
                    return TRUE;
            }
            // Skip 0×0 / invisible windows.
            RECT rect{};
            if (!GetWindowRect(hwnd, &rect))
                return TRUE;
            if (rect.right - rect.left <= 1 || rect.bottom - rect.top <= 1)
                return TRUE;
            GetClassNameW(hwnd, s->foundClassName, 64);
            s->found = hwnd;
            return FALSE;
        }, reinterpret_cast<LPARAM>(&scan));
        if (scan.found)
        {
            promoted = scan.found;
            // Some IFileDialog implementations create the visible dialog
            // window with WS_EX_TOOLWINDOW or behind the swapchain; force
            // it to top + foreground.
            SetWindowPos(promoted, HWND_TOP, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE);
            SetForegroundWindow(promoted);
            BringWindowToTop(promoted);
            Logger::Log::Info("Shell: promoted dialog HWND={} class='{}' after {}ms",
                              reinterpret_cast<void*>(promoted), WideToUtf8(scan.foundClassName), promoteAttemptMs);
            break;
        }
    }
    if (!promoted)
        Logger::Log::Warning("Shell: dialog promote thread timed out after {}ms (no new visible window appeared in our process)", promoteAttemptMs);
    return 0;
}

// Shows `dialog` owned by the editor window and returns what Show() returns. The promoter runs on a thread of its own:
// Show() holds this thread in the modal loop of the dialog until the dialog closes, and Platform cannot get the
// engine's job pool. An inline pool would run the promoter before Show() and hold the caller for its full 3 s.
HRESULT ShowDialogInForeground(IFileDialog& dialog)
{
    const HWND ownerHwnd = ResolveDialogOwnerHwnd();
    PrepareDialogForeground(ownerHwnd);
    DialogPromoteContext promoteContext;
    promoteContext.Pid = ::GetCurrentProcessId();
    promoteContext.OwnerHwnd = ownerHwnd;
    HANDLE promoteThread = CreateThread(nullptr, 0, PromoteDialogToForegroundThread, &promoteContext, 0, nullptr);
    const HRESULT shown = dialog.Show(ownerHwnd);
    promoteContext.Stop.store(true);
    if (promoteThread)
    {
        WaitForSingleObject(promoteThread, kPromoterExitWaitMs);
        CloseHandle(promoteThread);
    }
    return shown;
}
#endif

#if !defined(_WIN32)
// The fire-and-forget detached children not reaped yet (including any unpolled ChildProcess handed off on destroy). No
// thread waits on them: an ended one stays a zombie until the next detached start reaps it; the ones left at exit pass
// to init. Only these ids are waited on; other code waits on its own children.
std::mutex s_DetachedChildrenMutex;
std::vector<pid_t> s_DetachedChildren;

// True when the child ended and is reaped here, or when waitpid finds no such child of this process.
bool ReapIfEnded(pid_t pid)
{
    int status = 0;
    pid_t result = 0;
    do
    {
        result = waitpid(pid, &status, WNOHANG);
    } while (result == -1 && errno == EINTR);
    return result != 0;
}

void KeepDetachedChildForReaping(pid_t pid)
{
    if (pid <= 0)
    {
        return;
    }

    const std::lock_guard<std::mutex> lock(s_DetachedChildrenMutex);
    std::erase_if(s_DetachedChildren, ReapIfEnded);
    s_DetachedChildren.push_back(pid);
}

// Hands `arguments` to the program of the system that opens a URL, a file or a folder in its default application.
bool StartSystemOpener(const std::vector<std::string>& arguments)
{
#if defined(__APPLE__)
    const std::filesystem::path opener = "/usr/bin/open";
#else
    const std::filesystem::path opener = FindNativeProgramOnPath("xdg-open");
    if (opener.empty())
        Logger::Log::Warning("Platform: xdg-open is in no PATH folder, so nothing opens; install xdg-utils");
#endif
    return LaunchDetached(opener, arguments);
}

#if !defined(__APPLE__)

std::string ShellQuote(const std::string& s)
{
    std::string result = "'";
    for (char c : s)
    {
        if (c == '\'')
            result += "'\\''";
        else
            result += c;
    }
    result += "'";
    return result;
}

enum class LinuxDialogTool
{
    None,
    Zenity,
    KDialog,
    Yad
};

LinuxDialogTool FindDialogTool()
{
    if (std::system("command -v zenity >/dev/null 2>&1") == 0)
        return LinuxDialogTool::Zenity;
    if (std::system("command -v kdialog >/dev/null 2>&1") == 0)
        return LinuxDialogTool::KDialog;
    if (std::system("command -v yad >/dev/null 2>&1") == 0)
        return LinuxDialogTool::Yad;
    return LinuxDialogTool::None;
}

std::string RunAndCapture(const std::string& command)
{
    FILE* pipe = popen(command.c_str(), "r");
    if (!pipe)
        return {};

    std::string output;
    char buffer[1024];
    while (std::fgets(buffer, sizeof(buffer), pipe) != nullptr)
        output += buffer;

    int status = pclose(pipe);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return {};

    while (!output.empty() && (output.back() == '\n' || output.back() == '\r'))
        output.pop_back();

    return output;
}

std::string ResolveInitialDir(const std::filesystem::path& initialPath)
{
    if (initialPath.empty())
        return {};

    std::error_code ec;
    if (std::filesystem::is_directory(initialPath, ec))
        return initialPath.string();
    if (std::filesystem::exists(initialPath, ec))
        return initialPath.parent_path().string();
    return {};
}

std::string ResolveInitialSavePath(const std::filesystem::path& initialPath)
{
    if (initialPath.empty())
        return {};

    std::error_code ec;
    if (std::filesystem::is_directory(initialPath, ec))
        return initialPath.string();

    const auto parent = initialPath.parent_path();
    if (!parent.empty() && std::filesystem::exists(parent, ec))
        return initialPath.string();

    const auto filename = initialPath.filename();
    return filename.empty() ? std::string{} : filename.string();
}

#endif // !defined(__APPLE__)

#else

enum class ScriptEditorKind
{
    Unknown,
    VisualStudio,
    VSCode,
    Rider
};

// Query the executable associated with a given file extension (e.g. L".csproj").
// Returns an empty string on failure.
std::wstring GetAssociatedExecutable(const wchar_t* extension)
{
    if (!extension || *extension == L'\0')
    {
        return std::wstring();
    }

    WCHAR buffer[1024] = {};
    DWORD size = static_cast<DWORD>(sizeof(buffer) / sizeof(WCHAR));
    HRESULT hr = AssocQueryStringW(ASSOCF_NONE,
                                   ASSOCSTR_EXECUTABLE,
                                   extension,
                                   nullptr,
                                   buffer,
                                   &size);
    if (FAILED(hr) || size == 0 || buffer[0] == L'\0')
    {
        return std::wstring();
    }

    return std::wstring(buffer);
}

ScriptEditorKind ClassifyScriptEditorExecutable(const std::wstring& exePath)
{
    if (exePath.empty())
    {
        return ScriptEditorKind::Unknown;
    }

    std::wstring lower = exePath;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](wchar_t c)
                   { return static_cast<wchar_t>(std::towlower(c)); });

    if (lower.find(L"devenv.exe") != std::wstring::npos ||
        lower.find(L"vslauncher.exe") != std::wstring::npos)
    {
        return ScriptEditorKind::VisualStudio;
    }

    // A command script (such as code.cmd) is no kind: the file then opens through its own association.
    if (lower.find(L"code.exe") != std::wstring::npos)
    {
        return ScriptEditorKind::VSCode;
    }

    if (lower.find(L"rider64.exe") != std::wstring::npos ||
        lower.find(L"rider.exe") != std::wstring::npos)
    {
        return ScriptEditorKind::Rider;
    }

    return ScriptEditorKind::Unknown;
}

// ShellExecuteW returns a value above this one when it starts the program; this value and the ones below are errors.
constexpr INT_PTR kShellExecuteLastError = 32;

// Starts the program that ProgramToLaunch gives for `executable` with `arguments`, and returns at once. Each argument
// is quoted so that the program reads it back as written; an empty working directory keeps this process's.
bool ShellExecuteProgram(const std::filesystem::path& executable, std::span<const std::wstring> arguments,
                         const std::filesystem::path& workingDirectory)
{
    const std::filesystem::path program = ProgramToLaunch(executable);
    if (program.empty())
        return false;
    std::wstring parameters;
    for (const std::wstring& argument : arguments)
    {
        if (!parameters.empty())
            parameters.push_back(L' ');
        parameters += QuoteWindowsArgument(argument);
    }
    const std::wstring file = program.wstring();
    const std::wstring folder = workingDirectory.wstring();
    HINSTANCE result = ::ShellExecuteW(nullptr, L"open", file.c_str(),
                                       parameters.empty() ? nullptr : parameters.c_str(),
                                       folder.empty() ? nullptr : folder.c_str(), SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(result) > kShellExecuteLastError;
}

#endif // !defined(_WIN32)

#if !defined(_WIN32)
// Each stream is /dev/null. With a stream closed, the first file that the program opens gets its number, and what the
// program prints goes into that file.
pid_t SpawnPosixExecutable(const std::filesystem::path& executable,
                           const std::vector<std::string>& arguments,
                           const std::filesystem::path& workingDirectory)
{
    if (executable.empty())
    {
        return 0;
    }

    std::error_code ec;
    const std::filesystem::path absExe = executable.is_absolute() ? executable : std::filesystem::absolute(executable, ec);
    const std::string exeUtf8 = ec ? executable.string() : absExe.string();

    ProgramStart start{.Program = exeUtf8,
                       .Arguments = {exeUtf8},
                       .Environment = BuildChildEnvironment({}).value(),
                       .WorkingDirectory = workingDirectory.string(),
                       .Stdin = kNullStream,
                       .Stdout = kNullStream,
                       .Stderr = kNullStream};
    start.Arguments.insert(start.Arguments.end(), arguments.begin(), arguments.end());
    const StartedProgram started = StartProgram(start);
    if (started.Error != 0)
    {
        Logger::Log::Warning("Platform: Failed to launch '{}': {}", exeUtf8, started.Error);
        return 0;
    }
    return started.Id;
}
#else
std::optional<std::vector<std::wstring>> ConvertUtf8ArgumentsToWide(
    const std::filesystem::path& executable, const std::vector<std::string>& arguments)
{
    std::vector<std::wstring> wideArguments;
    wideArguments.reserve(arguments.size());
    for (const std::string& argument : arguments)
    {
        const std::optional<std::filesystem::path> text = PathFromUtf8IfValid(argument);
        if (!text)
        {
            Logger::Log::Warning("Platform: did not launch '{}': an argument is not UTF-8 text; pass text as UTF-8",
                                 PathToUtf8(executable));
            return std::nullopt;
        }
        wideArguments.push_back(text->native());
    }
    return wideArguments;
}
#endif

} // namespace

bool OpenUrl(const std::string& url)
{
    if (url.empty())
        return false;

#if defined(_WIN32)
    const std::wstring wUrl(url.begin(), url.end());
    HINSTANCE res = ::ShellExecuteW(nullptr, L"open", wUrl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(res) > 32;
#else
    return StartSystemOpener({url});
#endif
}

bool OpenPath(const std::filesystem::path& path)
{
    if (path.empty())
    {
        return false;
    }

#if defined(_WIN32)
    std::error_code ec;
    if (!std::filesystem::exists(path, ec))
    {
        return false;
    }

    const std::wstring wPath = path.wstring();
    HINSTANCE res = ::ShellExecuteW(nullptr,
                                    L"open",
                                    wPath.c_str(),
                                    nullptr,
                                    nullptr,
                                    SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(res) > 32;
#else
    std::error_code ec;
    if (!std::filesystem::exists(path, ec))
    {
        return false;
    }
    return StartSystemOpener({path.string()});
#endif
}

bool ShowInFileManager(const std::filesystem::path& path)
{
    if (path.empty())
    {
        return false;
    }

    std::error_code ec;

#if defined(_WIN32)
    if (!std::filesystem::exists(path, ec))
    {
        return false;
    }

    const bool isDirectory = std::filesystem::is_directory(path, ec);
    if (!isDirectory)
    {
        // Select the file in Explorer, started by its full path: the search for a bare name reads the current folder.
        const std::filesystem::path explorer = WindowsFolderProgram(L"explorer.exe");
        if (explorer.empty())
            return false;
        const std::wstring explorerW = explorer.wstring();
        const std::wstring param = L"/select,\"" + path.wstring() + L"\"";
        HINSTANCE result = ::ShellExecuteW(nullptr,
                                           nullptr,
                                           explorerW.c_str(),
                                           param.c_str(),
                                           nullptr,
                                           SW_SHOWNORMAL);
        return reinterpret_cast<INT_PTR>(result) > kShellExecuteLastError;
    }

    // Directory case: open the directory itself.
    {
        const std::wstring folder = path.wstring();
        HINSTANCE result = ::ShellExecuteW(nullptr,
                                           L"open",
                                           folder.c_str(),
                                           nullptr,
                                           nullptr,
                                           SW_SHOWNORMAL);
        return reinterpret_cast<INT_PTR>(result) > kShellExecuteLastError;
    }

#elif defined(__APPLE__)
    if (!std::filesystem::exists(path, ec))
    {
        return false;
    }

    // Ensure the path is absolute and normalized for macOS
    std::filesystem::path absPath = path.is_absolute() ? path : std::filesystem::absolute(path, ec);
    if (ec)
    {
        return false;
    }
    
    // Normalize the path (resolve . and .., remove redundant separators)
    absPath = absPath.lexically_normal();
    
    // Convert to string - use native() to get the proper format for the OS
    // On macOS this gives us forward slashes which is what 'open' expects
    const std::string utf8 = absPath.native();
    const bool isDirectory = std::filesystem::is_directory(absPath, ec);

    if (isDirectory)
        return StartSystemOpener({utf8});
    return StartSystemOpener({"-R", utf8}); // reveals the file in Finder

#else
    // On Linux and other Unix-like systems, fall back to opening the
    // containing folder (or the path itself if already a directory).
    std::filesystem::path folder = path;
    if (!std::filesystem::is_directory(folder, ec))
    {
        folder = path.parent_path();
    }

    if (folder.empty() || !std::filesystem::exists(folder, ec))
    {
        return false;
    }

    return StartSystemOpener({folder.string()});
#endif
}

bool LaunchDetached(const std::filesystem::path& executable,
                    const std::vector<std::string>& arguments,
                    const std::filesystem::path& workingDirectory)
{
    if (executable.empty())
        return false;

#if defined(_WIN32)
    const std::optional<std::vector<std::wstring>> wideArguments = ConvertUtf8ArgumentsToWide(executable, arguments);
    if (!wideArguments)
        return false;
    return ShellExecuteProgram(executable, *wideArguments, workingDirectory);
#else
    const pid_t pid = SpawnPosixExecutable(executable, arguments, workingDirectory);
    if (pid <= 0)
        return false;

    KeepDetachedChildForReaping(pid);
    return true;
#endif
}

bool IsProcessRunning(int pid)
{
    if (pid <= 0)
    {
        return false;
    }
#if defined(_WIN32)
    // An exited process stays openable while anyone holds a handle to it; its
    // handle is signaled from the moment it exits.
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!process)
    {
        // Denied means the process exists and belongs to another user or session.
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    const bool running = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    return running;
#else
    // kill(pid, 0) probes the process without sending a signal: 0 when it exists and may be
    // signalled, EPERM when it exists and belongs to another user.
    return kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}

ChildProcess::~ChildProcess()
{
    Reset();
}

ChildProcess::ChildProcess(ChildProcess&& other) noexcept
#if defined(_WIN32)
    : m_Handle(other.m_Handle), m_Pid(other.m_Pid)
#else
    : m_Pid(other.m_Pid)
#endif
{
#if defined(_WIN32)
    other.m_Handle = nullptr;
#endif
    other.m_Pid = 0;
}

ChildProcess& ChildProcess::operator=(ChildProcess&& other) noexcept
{
    if (this != &other)
    {
        Reset();
#if defined(_WIN32)
        m_Handle = other.m_Handle;
        other.m_Handle = nullptr;
#endif
        m_Pid = other.m_Pid;
        other.m_Pid = 0;
    }
    return *this;
}

ChildProcess ChildProcess::Launch(const std::filesystem::path& executable,
                                  const std::vector<std::string>& arguments,
                                  const std::filesystem::path& workingDirectory)
{
    if (executable.empty())
    {
        return {};
    }
#if defined(_WIN32)
    const std::optional<std::vector<std::wstring>> wideArguments = ConvertUtf8ArgumentsToWide(executable, arguments);
    if (!wideArguments)
    {
        return {};
    }

    const std::filesystem::path program = ProgramToLaunch(executable);
    if (program.empty())
    {
        return {};
    }

    const std::wstring programW = program.native();
    std::wstring commandLine = QuoteWindowsArgument(programW);
    for (const std::wstring& argument : *wideArguments)
    {
        commandLine.push_back(L' ');
        commandLine += QuoteWindowsArgument(argument);
    }

    const std::wstring folder = workingDirectory.native();
    STARTUPINFOW startupInfo{};
    startupInfo.cb = sizeof(startupInfo);
    PROCESS_INFORMATION processInfo{};
    const BOOL created = ::CreateProcessW(
        programW.c_str(), commandLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
        folder.empty() ? nullptr : folder.c_str(), &startupInfo, &processInfo);
    if (!created)
    {
        Logger::Log::Warning("Platform: Failed to launch '{}': error {}", PathToUtf8(program), ::GetLastError());
        return {};
    }

    ::CloseHandle(processInfo.hThread);
    ChildProcess child;
    child.m_Handle = processInfo.hProcess;
    child.m_Pid = static_cast<int>(processInfo.dwProcessId);
    return child;
#else
    const pid_t pid = SpawnPosixExecutable(executable, arguments, workingDirectory);
    if (pid <= 0)
    {
        return {};
    }

    ChildProcess child;
    child.m_Pid = static_cast<int>(pid);
    return child;
#endif
}

bool ChildProcess::IsValid() const
{
#if defined(_WIN32)
    return m_Handle != nullptr;
#else
    return m_Pid > 0;
#endif
}

std::optional<ProcessExitStatus> ChildProcess::PollExit()
{
#if defined(_WIN32)
    if (!m_Handle)
    {
        return std::nullopt;
    }

    const HANDLE handle = static_cast<HANDLE>(m_Handle);
    const DWORD waitResult = ::WaitForSingleObject(handle, 0);
    if (waitResult == WAIT_TIMEOUT)
    {
        return std::nullopt;
    }

    ProcessExitStatus status{};
    if (waitResult == WAIT_OBJECT_0)
    {
        DWORD exitCode = 0;
        if (::GetExitCodeProcess(handle, &exitCode))
        {
            status.ExitCode = static_cast<int>(exitCode);
            status.Known = true;
        }
    }
    ::CloseHandle(handle);
    m_Handle = nullptr;
    m_Pid = 0;
    return status;
#else
    if (m_Pid <= 0)
    {
        return std::nullopt;
    }

    int rawStatus = 0;
    pid_t result = 0;
    do
    {
        result = waitpid(static_cast<pid_t>(m_Pid), &rawStatus, WNOHANG);
    } while (result == -1 && errno == EINTR);
    if (result == 0)
    {
        return std::nullopt;
    }

    m_Pid = 0;
    ProcessExitStatus status{};
    if (result > 0)
    {
        if (WIFEXITED(rawStatus))
        {
            status.ExitCode = WEXITSTATUS(rawStatus);
            status.Known = true;
        }
        else if (WIFSIGNALED(rawStatus))
        {
            status.Signal = WTERMSIG(rawStatus);
            status.Known = true;
        }
    }
    return status;
#endif
}

void ChildProcess::Reset()
{
#if defined(_WIN32)
    if (m_Handle)
    {
        ::CloseHandle(static_cast<HANDLE>(m_Handle));
        m_Handle = nullptr;
    }
    m_Pid = 0;
#else
    if (m_Pid > 0)
    {
        const pid_t pid = static_cast<pid_t>(m_Pid);
        m_Pid = 0;
        // Reap at once if already ended, else hand off to detached reaping so no zombie stays.
        if (!ReapIfEnded(pid))
        {
            KeepDetachedChildForReaping(pid);
        }
    }
#endif
}

#if defined(_WIN32)
// True if a process with the given executable name (e.g. L"devenv.exe") is currently running.
static bool IsProcessRunning(const wchar_t* exeName)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return false;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    if (Process32FirstW(snapshot, &entry))
    {
        do
        {
            if (lstrcmpiW(entry.szExeFile, exeName) == 0)
            {
                found = true;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
}

// Run a command line and capture its stdout, with no console window. Used to query vswhere.
static std::string CaptureProcessStdout(const std::wstring& commandLine)
{
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0))
        return {};
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = writePipe;
    si.hStdError = writePipe;

    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = commandLine; // CreateProcessW may write to its command-line buffer.
    const BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(writePipe);
    if (!ok)
    {
        CloseHandle(readPipe);
        return {};
    }

    std::string out;
    char buf[512];
    DWORD bytesRead = 0;
    while (ReadFile(readPipe, buf, sizeof(buf), &bytesRead, nullptr) && bytesRead > 0)
        out.append(buf, bytesRead);
    CloseHandle(readPipe);
    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return out;
}

// devenv.exe of the newest installed Visual Studio (including previews), via vswhere. Cached for the
// process; empty if vswhere or VS is not found. Lets us prefer e.g. VS 2026 over a 2022 that merely
// owns the file association.
static const std::wstring& LatestVisualStudioDevenv()
{
    static const std::wstring cached = []() -> std::wstring {
        wchar_t programFilesX86[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"ProgramFiles(x86)", programFilesX86, MAX_PATH) == 0)
            return {};
        std::error_code ec;
        const std::filesystem::path vswhere =
            std::filesystem::path(programFilesX86) / L"Microsoft Visual Studio" / L"Installer" / L"vswhere.exe";
        if (!std::filesystem::exists(vswhere, ec))
            return {};
        const std::wstring cmd =
            L"\"" + vswhere.wstring() + L"\" -latest -prerelease -utf8 -property productPath";
        std::string out = CaptureProcessStdout(cmd);
        out.erase(out.find_last_not_of(" \t\r\n") + 1);
        if (out.empty())
            return {};
        const std::filesystem::path devenv = PathFromUtf8(out);
        if (!std::filesystem::exists(devenv, ec))
            return {};
        return devenv.wstring();
    }();
    return cached;
}

// If the resolved editor is Visual Studio, upgrade it to the newest installed VS (e.g. 2026) rather
// than whatever version owns the file association (often an older 2022).
static void PreferLatestVisualStudio(ScriptEditorKind kind, std::wstring& editorExe)
{
    if (kind == ScriptEditorKind::VisualStudio)
        if (const std::wstring& latest = LatestVisualStudioDevenv(); !latest.empty())
            editorExe = latest;
}
#endif

bool OpenScriptWithProject(const std::filesystem::path& scriptPath,
                           const std::filesystem::path& projectPath)
{
    if (scriptPath.empty())
    {
        return false;
    }

#if defined(_WIN32)
    std::error_code ec;
    if (!std::filesystem::exists(scriptPath, ec))
    {
        return false;
    }

    // If no project is provided or it does not exist, fall back to simple
    // shell open for the script file.
    if (projectPath.empty() || !std::filesystem::exists(projectPath, ec))
    {
        return OpenPath(scriptPath);
    }

    // Try associated executable in priority order: .csproj, .sln, .cs
    std::wstring editorExe = GetAssociatedExecutable(L".csproj");
    if (editorExe.empty())
    {
        editorExe = GetAssociatedExecutable(L".sln");
    }
    if (editorExe.empty())
    {
        editorExe = GetAssociatedExecutable(L".cs");
    }

    if (editorExe.empty())
    {
        // Unknown association: just open the script normally.
        return OpenPath(scriptPath);
    }

    ScriptEditorKind kind = ClassifyScriptEditorExecutable(editorExe);
    PreferLatestVisualStudio(kind, editorExe);
    if (kind == ScriptEditorKind::Unknown)
    {
        // Some other editor we don't know how to pass both project + file to;
        // delegate back to the OS for the script file only.
        return OpenPath(scriptPath);
    }

    const std::filesystem::path projectDir = projectPath.parent_path();
    const std::filesystem::path scriptDir = scriptPath.parent_path();
    const std::wstring projectW = projectPath.wstring();
    const std::wstring scriptW = scriptPath.wstring();
    const std::filesystem::path workingDir = !projectDir.empty() ? projectDir : scriptDir;

    std::vector<std::wstring> arguments;
    switch (kind)
    {
    case ScriptEditorKind::VisualStudio:
        // devenv.exe "<project>" "<file>"
        //
        // Using /Edit causes Visual Studio to open the file as a loose
        // document outside the solution, which means it is not associated
        // with the auto-generated GameEngine.Scripts.csproj. Passing the
        // project first and the file second opens the project/solution and
        // then opens the file within that context.
        arguments = {projectW, scriptW};
        break;

    case ScriptEditorKind::VSCode:
        // code "<projectDir>" --goto "<file>:1:1"
        arguments = {(!projectDir.empty() ? projectDir : scriptDir).wstring(), L"--goto", scriptW + L":1:1"};
        break;

    case ScriptEditorKind::Rider:
        // rider64.exe "<project>" --line 1 "<file>"
        arguments = {projectW, L"--line", L"1", scriptW};
        break;

    default:
        return OpenPath(scriptPath);
    }

    if (!ShellExecuteProgram(editorExe, arguments, workingDir))
    {
        // Best-effort: if the specialised launch fails, fall back to the
        // default shell open for the script file.
        return OpenPath(scriptPath);
    }

    return true;
#else
    // For non-Windows platforms we currently don't try to detect editor CLI
    // arguments. Fall back to the standard shell open behaviour for scripts.
    (void)projectPath;
    return OpenPath(scriptPath);
#endif
}

bool OpenSourceWithProject(const std::filesystem::path& sourcePath,
                           const std::filesystem::path& projectDir)
{
    if (sourcePath.empty())
    {
        return false;
    }

#if defined(_WIN32)
    std::error_code ec;
    if (!std::filesystem::exists(sourcePath, ec))
    {
        return false;
    }

    // Find the C/C++ IDE. Prefer native project associations, then the source file's own type,
    // then C# (the same IDE usually handles both).
    std::wstring editorExe = GetAssociatedExecutable(L".sln");
    if (editorExe.empty())
        editorExe = GetAssociatedExecutable(L".vcxproj");
    if (editorExe.empty())
        editorExe = GetAssociatedExecutable(sourcePath.extension().wstring().c_str());
    if (editorExe.empty())
        editorExe = GetAssociatedExecutable(L".cpp");
    if (editorExe.empty())
        editorExe = GetAssociatedExecutable(L".csproj");

    if (editorExe.empty())
    {
        return OpenPath(sourcePath);
    }

    const ScriptEditorKind kind = ClassifyScriptEditorExecutable(editorExe);
    PreferLatestVisualStudio(kind, editorExe);
    const std::wstring fileW = sourcePath.wstring();
    const std::filesystem::path folder = !projectDir.empty() ? projectDir : sourcePath.parent_path();
    const std::wstring folderW = folder.wstring();

    std::vector<std::wstring> arguments;
    switch (kind)
    {
    case ScriptEditorKind::VisualStudio:
        // VS can't open-folder + focus-file + reuse a window in one CLI call, so pick by state:
        //  - cold start (no VS running): open the project FOLDER and the file together — one new
        //    instance with the CMake Solution Explorer tree + IntelliSense set up.
        //  - VS already running: /Edit reuses that window and focuses the file (the cold open above
        //    loaded the folder, so the file lands in that workspace). Avoids a new window per open.
        if (IsProcessRunning(L"devenv.exe"))
            arguments = {L"/Edit", fileW};
        else
            arguments = {folderW, fileW};
        break;

    case ScriptEditorKind::VSCode:
        // code -r "<folder>" --goto "<file>:1:1"  (reuse the window, open the folder, jump to file)
        arguments = {L"-r", folderW, L"--goto", fileW + L":1:1"};
        break;

    case ScriptEditorKind::Rider:
        // Rider reuses its running instance by default; open the file at line 1.
        arguments = {L"--line", L"1", fileW};
        break;

    default:
        return OpenPath(sourcePath);
    }

    if (!ShellExecuteProgram(editorExe, arguments, folder))
    {
        return OpenPath(sourcePath);
    }

    return true;
#else
    (void)projectDir;
    return OpenPath(sourcePath);
#endif
}

bool SupportsFolderPicker(FolderPurpose /*purpose*/)
{
    return true;
}

std::filesystem::path SelectFolder(FolderPurpose /*purpose*/, const std::filesystem::path& initialPath,
                                   std::string* /*failure*/)
{
#if defined(_WIN32)
    // Use IFileDialog for folder selection on Windows
    std::filesystem::path result;
    
    // Initialize COM if needed
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool comInitialized = SUCCEEDED(hr);
    if (hr == RPC_E_CHANGED_MODE)
    {
        // COM already initialized with different mode, continue anyway
        comInitialized = false;
    }
    
    IFileDialog* pfd = nullptr;
    hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(&pfd));
    
    if (SUCCEEDED(hr))
    {
        // Set options to select folders only and allow creating new folders
        DWORD dwOptions;
        hr = pfd->GetOptions(&dwOptions);
        if (SUCCEEDED(hr))
        {
            DWORD options = dwOptions | FOS_PICKFOLDERS;
#if defined(FOS_ALLOWCREATEPROMPT)
            options |= FOS_ALLOWCREATEPROMPT;
#endif
            hr = pfd->SetOptions(options);
        }
        
        // Set initial folder if provided
        if (SUCCEEDED(hr) && !initialPath.empty())
        {
            std::error_code ec;
            std::filesystem::path pathToUse = initialPath;
            if (std::filesystem::is_directory(pathToUse, ec))
            {
                // Use the directory directly
            }
            else if (std::filesystem::exists(pathToUse, ec))
            {
                // Use parent directory
                pathToUse = pathToUse.parent_path();
            }
            else
            {
                // Path doesn't exist, try to use parent if it exists
                pathToUse = pathToUse.parent_path();
                if (!std::filesystem::exists(pathToUse, ec))
                {
                    pathToUse.clear();
                }
            }
            
            if (!pathToUse.empty())
            {
                IShellItem* psi = nullptr;
                const std::wstring wPath = pathToUse.wstring();
                hr = SHCreateItemFromParsingName(wPath.c_str(), nullptr, IID_PPV_ARGS(&psi));
                if (SUCCEEDED(hr))
                {
                    pfd->SetFolder(psi);
                    psi->Release();
                }
            }
        }
        
        // Show the dialog. Pass an owner HWND so the dialog stays modal
        // and on top of the editor window — without this the dialog can
        // disappear behind the editor and the main thread hangs in Show().
        if (SUCCEEDED(hr))
        {
            hr = ShowDialogInForeground(*pfd);
            if (SUCCEEDED(hr))
            {
                IShellItem* psi = nullptr;
                hr = pfd->GetResult(&psi);
                if (SUCCEEDED(hr))
                {
                    PWSTR pszPath = nullptr;
                    hr = psi->GetDisplayName(SIGDN_FILESYSPATH, &pszPath);
                    if (SUCCEEDED(hr))
                    {
                        result = std::filesystem::path(pszPath);
                        CoTaskMemFree(pszPath);
                    }
                    psi->Release();
                }
            }
        }

        pfd->Release();
    }
    
    if (comInitialized)
    {
        CoUninitialize();
    }
    
    return result;
    
#elif defined(__APPLE__)
    // macOS implementation is in Shell_mac.mm
    // Forward declaration to avoid including Objective-C in C++ file
    extern std::filesystem::path SelectFolder_macOS(const std::filesystem::path& initialPath);
    return SelectFolder_macOS(initialPath);
    
#else
    std::string initialDir = ResolveInitialDir(initialPath);
    LinuxDialogTool tool = FindDialogTool();
    std::string output;

    switch (tool)
    {
    case LinuxDialogTool::Zenity:
    {
        std::string cmd = "zenity --file-selection --directory --title='Select Project Folder'";
        if (!initialDir.empty())
            cmd += " --filename=" + ShellQuote(initialDir + "/");
        cmd += " 2>/dev/null";
        output = RunAndCapture(cmd);
        break;
    }
    case LinuxDialogTool::KDialog:
    {
        std::string cmd = "kdialog --getexistingdirectory";
        cmd += " " + ShellQuote(initialDir.empty() ? "." : initialDir);
        cmd += " --title 'Select Project Folder' 2>/dev/null";
        output = RunAndCapture(cmd);
        break;
    }
    case LinuxDialogTool::Yad:
    {
        std::string cmd = "yad --file --directory --title='Select Project Folder'";
        if (!initialDir.empty())
            cmd += " --filename=" + ShellQuote(initialDir + "/");
        cmd += " 2>/dev/null";
        output = RunAndCapture(cmd);
        break;
    }
    case LinuxDialogTool::None:
        break;
    }

    if (!output.empty())
        return std::filesystem::path(output);
    return {};
#endif
}

namespace
{

#if defined(_WIN32)
std::vector<std::filesystem::path> OpenFileDialogWin32(const std::filesystem::path& initialPath,
                                                       const char* filterName,
                                                       const char* filterPattern,
                                                       bool allowMultiple)
{
    std::vector<std::filesystem::path> result;

    // IFileOpenDialog requires STA — if the calling thread was already
    // initialized in MTA (e.g. .NET CoreCLR scripting host), CoInitializeEx
    // returns RPC_E_CHANGED_MODE and the dialog can hang or render off-screen.
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool comInitialized = SUCCEEDED(hr);
    if (hr == RPC_E_CHANGED_MODE)
    {
        Logger::Log::Warning("Shell::SelectFiles: COM already in MTA on this thread — dialog may misbehave");
        comInitialized = false;
    }

    IFileOpenDialog* pfd = nullptr;
    hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(&pfd));
    Logger::Log::Info("Shell::SelectFiles: CoCreateInstance hr=0x{:x}", static_cast<unsigned>(hr));

    if (SUCCEEDED(hr))
    {
        DWORD dwOptions = 0;
        hr = pfd->GetOptions(&dwOptions);
        if (SUCCEEDED(hr))
        {
            DWORD options = dwOptions | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST;
            if (allowMultiple)
                options |= FOS_ALLOWMULTISELECT;
            hr = pfd->SetOptions(options);
        }

        std::wstring wFilterName;
        std::wstring wFilterPattern;
        COMDLG_FILTERSPEC spec{};
        if (SUCCEEDED(hr) && filterName && *filterName && filterPattern && *filterPattern)
        {
            wFilterName = Utf8ToWide(filterName);
            wFilterPattern = Utf8ToWide(filterPattern);
            if (!wFilterName.empty() && !wFilterPattern.empty())
            {
                spec.pszName = wFilterName.c_str();
                spec.pszSpec = wFilterPattern.c_str();
                (void)pfd->SetFileTypes(1, &spec);
                (void)pfd->SetFileTypeIndex(1);
            }
        }

        if (SUCCEEDED(hr) && !initialPath.empty())
        {
            std::error_code ec;
            std::filesystem::path pathToUse = initialPath;
            if (std::filesystem::is_directory(pathToUse, ec))
            {
                // Use directory directly.
            }
            else if (std::filesystem::exists(pathToUse, ec))
            {
                pathToUse = pathToUse.parent_path();
            }
            else
            {
                pathToUse = pathToUse.parent_path();
                if (!std::filesystem::exists(pathToUse, ec))
                    pathToUse.clear();
            }

            if (!pathToUse.empty())
            {
                IShellItem* psi = nullptr;
                const std::wstring wPath = pathToUse.wstring();
                hr = SHCreateItemFromParsingName(wPath.c_str(), nullptr, IID_PPV_ARGS(&psi));
                if (SUCCEEDED(hr))
                {
                    (void)pfd->SetFolder(psi);
                    psi->Release();
                }
            }
        }

        if (SUCCEEDED(hr))
        {
            hr = ShowDialogInForeground(*pfd);
            if (SUCCEEDED(hr))
            {
                IShellItemArray* items = nullptr;
                hr = pfd->GetResults(&items);
                if (SUCCEEDED(hr) && items)
                {
                    DWORD count = 0;
                    items->GetCount(&count);
                    for (DWORD i = 0; i < count; ++i)
                    {
                        IShellItem* item = nullptr;
                        if (FAILED(items->GetItemAt(i, &item)) || !item)
                            continue;
                        PWSTR pszPath = nullptr;
                        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath)
                        {
                            result.emplace_back(pszPath);
                            CoTaskMemFree(pszPath);
                        }
                        item->Release();
                    }
                    items->Release();
                }
            }
        }

        pfd->Release();
    }

    if (comInitialized)
        CoUninitialize();

    return result;
}
#endif

#if !defined(_WIN32) && !defined(__APPLE__)
std::vector<std::filesystem::path> OpenFileDialogLinux(const std::filesystem::path& initialPath,
                                                       const char* filterName,
                                                       const char* filterPattern,
                                                       bool allowMultiple)
{
    std::string initialDir = ResolveInitialDir(initialPath);
    LinuxDialogTool tool = FindDialogTool();
    std::string output;

    switch (tool)
    {
    case LinuxDialogTool::Zenity:
    {
        std::string cmd = "zenity --file-selection --title='Select File'";
        if (allowMultiple)
            cmd += " --multiple --separator=" + ShellQuote("\n");
        if (!initialDir.empty())
            cmd += " --filename=" + ShellQuote(initialDir + "/");
        if (filterName && *filterName && filterPattern && *filterPattern)
            cmd += " --file-filter=" + ShellQuote(std::string(filterName) + " | " + filterPattern);
        cmd += " 2>/dev/null";
        output = RunAndCapture(cmd);
        break;
    }
    case LinuxDialogTool::KDialog:
    {
        std::string cmd = "kdialog --getopenfilename";
        cmd += " " + ShellQuote(initialDir.empty() ? "." : initialDir);
        if (filterName && *filterName && filterPattern && *filterPattern)
            cmd += " " + ShellQuote(std::string(filterName) + " (" + filterPattern + ")");
        if (allowMultiple)
            cmd += " --multiple --separate-output";
        cmd += " 2>/dev/null";
        output = RunAndCapture(cmd);
        break;
    }
    case LinuxDialogTool::Yad:
    {
        std::string cmd = "yad --file --title='Select File'";
        if (allowMultiple)
            cmd += " --multiple --separator=" + ShellQuote("\n");
        if (!initialDir.empty())
            cmd += " --filename=" + ShellQuote(initialDir + "/");
        cmd += " 2>/dev/null";
        output = RunAndCapture(cmd);
        break;
    }
    case LinuxDialogTool::None:
        break;
    }

    if (output.empty())
        return {};
    if (!allowMultiple)
        return { std::filesystem::path(output) };
    return SplitLinuxDialogPaths(output, '\n');
}
#endif

} // namespace

std::filesystem::path SelectFile(const std::filesystem::path& initialPath,
                                 const char* filterName,
                                 const char* filterPattern)
{
#if defined(_WIN32)
    const auto picked = OpenFileDialogWin32(initialPath, filterName, filterPattern, false);
    return picked.empty() ? std::filesystem::path{} : picked.front();
#elif defined(__APPLE__)
    extern std::filesystem::path SelectFile_macOS(const std::filesystem::path& initialPath,
                                                  const char* filterName,
                                                  const char* filterPattern);
    return SelectFile_macOS(initialPath, filterName, filterPattern);
#else
    const auto picked = OpenFileDialogLinux(initialPath, filterName, filterPattern, false);
    return picked.empty() ? std::filesystem::path{} : picked.front();
#endif
}

std::vector<std::filesystem::path> SelectFiles(const std::filesystem::path& initialPath,
                                               const char* filterName,
                                               const char* filterPattern)
{
#if defined(_WIN32)
    return OpenFileDialogWin32(initialPath, filterName, filterPattern, true);
#elif defined(__APPLE__)
    extern std::vector<std::filesystem::path> SelectFiles_macOS(const std::filesystem::path& initialPath,
                                                                const char* filterName,
                                                                const char* filterPattern);
    return SelectFiles_macOS(initialPath, filterName, filterPattern);
#else
    return OpenFileDialogLinux(initialPath, filterName, filterPattern, true);
#endif
}

std::filesystem::path SaveFile(const std::filesystem::path& initialPath,
                               const char* filterName,
                               const char* filterPattern)
{
#if defined(_WIN32)
    std::filesystem::path result;

    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool comInitialized = SUCCEEDED(hr);
    if (hr == RPC_E_CHANGED_MODE)
        comInitialized = false;

    IFileDialog* pfd = nullptr;
    hr = CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(&pfd));

    if (SUCCEEDED(hr))
    {
        DWORD dwOptions = 0;
        hr = pfd->GetOptions(&dwOptions);
        if (SUCCEEDED(hr))
        {
            DWORD options = dwOptions | FOS_OVERWRITEPROMPT | FOS_PATHMUSTEXIST;
            hr = pfd->SetOptions(options);
        }

        // Best-effort filter.
        std::wstring wFilterName;
        std::wstring wFilterPattern;
        COMDLG_FILTERSPEC spec{};
        if (SUCCEEDED(hr) && filterName && *filterName && filterPattern && *filterPattern)
        {
            wFilterName = Utf8ToWide(filterName);
            wFilterPattern = Utf8ToWide(filterPattern);
            if (!wFilterName.empty() && !wFilterPattern.empty())
            {
                spec.pszName = wFilterName.c_str();
                spec.pszSpec = wFilterPattern.c_str();
                (void)pfd->SetFileTypes(1, &spec);
                (void)pfd->SetFileTypeIndex(1);
            }
        }

        if (SUCCEEDED(hr) && !initialPath.empty())
        {
            std::error_code ec;
            std::filesystem::path pathToUse = initialPath;
            std::filesystem::path filenameToUse;
            if (std::filesystem::is_directory(pathToUse, ec))
            {
                // Use directory directly.
            }
            else if (std::filesystem::exists(pathToUse, ec))
            {
                filenameToUse = pathToUse.filename();
                pathToUse = pathToUse.parent_path();
            }
            else
            {
                filenameToUse = pathToUse.filename();
                pathToUse = pathToUse.parent_path();
                if (!std::filesystem::exists(pathToUse, ec))
                    pathToUse.clear();
            }

            if (!pathToUse.empty())
            {
                IShellItem* psi = nullptr;
                const std::wstring wPath = pathToUse.wstring();
                hr = SHCreateItemFromParsingName(wPath.c_str(), nullptr, IID_PPV_ARGS(&psi));
                if (SUCCEEDED(hr))
                {
                    (void)pfd->SetFolder(psi);
                    psi->Release();
                }
            }

            if (!filenameToUse.empty())
                (void)pfd->SetFileName(filenameToUse.wstring().c_str());
        }

        if (SUCCEEDED(hr))
        {
            hr = ShowDialogInForeground(*pfd);
            if (SUCCEEDED(hr))
            {
                IShellItem* psi = nullptr;
                hr = pfd->GetResult(&psi);
                if (SUCCEEDED(hr))
                {
                    PWSTR pszPath = nullptr;
                    hr = psi->GetDisplayName(SIGDN_FILESYSPATH, &pszPath);
                    if (SUCCEEDED(hr))
                    {
                        result = std::filesystem::path(pszPath);
                        CoTaskMemFree(pszPath);
                    }
                    psi->Release();
                }
            }
        }

        pfd->Release();
    }

    if (comInitialized)
        CoUninitialize();

    return result;
#elif defined(__APPLE__)
    extern std::filesystem::path SaveFile_macOS(const std::filesystem::path& initialPath,
                                                const char* filterName,
                                                const char* filterPattern);
    return SaveFile_macOS(initialPath, filterName, filterPattern);
#else
    std::string initialDir = ResolveInitialDir(initialPath);
    std::string initialSavePath = ResolveInitialSavePath(initialPath);
    std::error_code initialPathEc;
    const bool initialPathIsDirectory = !initialPath.empty() && std::filesystem::is_directory(initialPath, initialPathEc);
    LinuxDialogTool tool = FindDialogTool();
    std::string output;

    switch (tool)
    {
    case LinuxDialogTool::Zenity:
    {
        std::string cmd = "zenity --file-selection --save --confirm-overwrite --title='Save File'";
        if (!initialSavePath.empty())
            cmd += " --filename=" + ShellQuote(initialSavePath + (initialPathIsDirectory ? "/" : ""));
        if (filterName && *filterName && filterPattern && *filterPattern)
            cmd += " --file-filter=" + ShellQuote(std::string(filterName) + " | " + filterPattern);
        cmd += " 2>/dev/null";
        output = RunAndCapture(cmd);
        break;
    }
    case LinuxDialogTool::KDialog:
    {
        std::string cmd = "kdialog --getsavefilename";
        cmd += " " + ShellQuote(initialSavePath.empty() ? (initialDir.empty() ? "." : initialDir) : initialSavePath);
        if (filterName && *filterName && filterPattern && *filterPattern)
            cmd += " " + ShellQuote(std::string(filterName) + " (" + filterPattern + ")");
        cmd += " 2>/dev/null";
        output = RunAndCapture(cmd);
        break;
    }
    case LinuxDialogTool::Yad:
    {
        std::string cmd = "yad --file --save --title='Save File'";
        if (!initialSavePath.empty())
            cmd += " --filename=" + ShellQuote(initialSavePath + (initialPathIsDirectory ? "/" : ""));
        cmd += " 2>/dev/null";
        output = RunAndCapture(cmd);
        break;
    }
    case LinuxDialogTool::None:
        break;
    }

    if (!output.empty())
        return std::filesystem::path(output);
    return {};
#endif
}

int ShowNativeChoiceDialog(const std::string& title, const std::string& message,
                           const std::vector<std::string>& buttons, int defaultButton)
{
    if (buttons.empty())
        return defaultButton;
#if defined(_WIN32)
    HWND owner = ResolveDialogOwnerHwnd();

    // MessageBox only. TaskDialogIndirect would give custom button captions, but it
    // lives in comctl32 v6 (WinSxS) — statically importing it forces a v6 SxS
    // dependency the editor does not declare, so the whole process fails to load
    // (LdrpSnapModule -> hard error) before any code runs. MessageBox is in user32,
    // always present with no SxS, so it cannot fail to load in this device-loss
    // emergency path. The three choices are folded into the body text since
    // MessageBox button captions are fixed.
    std::wstring wTitle = Utf8ToWide(title);
    std::wstring wMessage = Utf8ToWide(message);
    std::vector<std::wstring> wButtons;
    wButtons.reserve(buttons.size());
    for (const auto& b : buttons)
        wButtons.push_back(Utf8ToWide(b));

    const UINT defFlag = defaultButton == 1 ? MB_DEFBUTTON2
                       : defaultButton == 2 ? MB_DEFBUTTON3
                                            : MB_DEFBUTTON1;
    const UINT type = MB_ICONERROR | MB_TASKMODAL | MB_TOPMOST | defFlag;

    std::wstring body = wMessage + L"\n\n";
    if (buttons.size() >= 3)
    {
        body += L"[Yes] " + wButtons[0] + L"    [No] " + wButtons[1] + L"    [Cancel] " + wButtons[2];
        const int r = MessageBoxW(owner, body.c_str(), wTitle.c_str(), type | MB_YESNOCANCEL);
        return r == IDYES ? 0 : (r == IDNO ? 1 : 2);
    }
    if (buttons.size() == 2)
    {
        body += L"[OK] " + wButtons[0] + L"    [Cancel] " + wButtons[1];
        const int r = MessageBoxW(owner, body.c_str(), wTitle.c_str(), type | MB_OKCANCEL);
        return r == IDOK ? 0 : 1;
    }
    MessageBoxW(owner, wMessage.c_str(), wTitle.c_str(), type | MB_OK);
    return 0;
#else
    // No portable native dialog off Windows (the slice-6 real-TDR target is Windows/NVIDIA).
    // Log the options and take the default so the caller's terminal handling proceeds.
    Logger::Log::Error("ShowNativeChoiceDialog (no native dialog on this platform): {} — {}", title, message);
    for (size_t i = 0; i < buttons.size(); ++i)
        Logger::Log::Error("  [{}] {}", i, buttons[i]);
    return defaultButton;
#endif
}

std::filesystem::path GetExecutablePath()
{
#if defined(_WIN32)
    wchar_t buf[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return {};
    return std::filesystem::path(std::wstring(buf, n));
#elif defined(__APPLE__)
    char buf[4096];
    uint32_t size = sizeof(buf);
    if (_NSGetExecutablePath(buf, &size) != 0)
        return {};
    std::error_code ec;
    auto canonical = std::filesystem::canonical(buf, ec);
    return ec ? std::filesystem::path(buf) : canonical;
#else
    std::error_code ec;
    auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::filesystem::path{} : p;
#endif
}

void ReleaseTransientFiles(const std::vector<std::filesystem::path>& /*paths*/)
{
    // Picked and dropped paths are the user's own files.
}

} // namespace Platform
} // namespace GameEngine
