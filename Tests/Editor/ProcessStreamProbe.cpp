// Child fixture for the argv CancellableShellProcess::Run tests: each mode writes a
// known shape to its streams, so what the runner delivered can be compared with
// what the child wrote.
//
//   streams              "to-stderr" on stderr, then "to-stdout" on stdout
//   interleaved          "out 1" on stdout, "err 1" on stderr, "out 2" on stdout, each flushed
//   failed-tool <text>   <text> on stdout, an error line on stderr, one more line on stdout, each flushed; exits 3
//   line <n>             "before", a line of n 'x', "after" on stdout
//   stderr-flood <n>     n 'e' then "END" on stderr, then "done" on stdout
//   stdin                reads stdin to its end; prints "bytes=<count>" and "first=<first line>"
//   write-then-read <n>  a line of n 'o' on stdout, then reads stdin to its end and prints "bytes=<count>"
//   carriage-returns     "a<CR>b<CR><LF>c<LF>" on stdout, bytes exactly as written
//   report <names...>    prints "cwd=<working directory>", then [NAME=value] or [NAME unset] per name
//   sleep                prints "sleeping", then sleeps 30 s
//   holds <handle> <event>   Windows: "holds=1" when <handle> (a decimal handle value)
//                        names the event <event>, else "holds=0"
//   stdin-holder <ms>    Windows: starts a copy of itself in "linger <ms>" that inherits
//                        this process's stdin, prints "descendant=<process id>", then exits
//                        at once without reading stdin. macOS and Linux: the same with a forked
//                        descendant that sends its stdout and stderr to /dev/null
//   linger <ms>          sleeps <ms> milliseconds
//   stream-lines <ms>    writes "line" on stdout, flushed, then pauses for at least 1 ms, until the pipe closes or
//                        <ms> milliseconds elapse
//   child-tree <ms> <pidFile>  starts a grandchild running "linger <ms>", writes
//                        "child=<pid>\ngrandchild=<pid>\n" atomically to <pidFile>,
//                        then sleeps <ms> milliseconds
//   spawn-detached-linger <ms> <pidFile>  starts a lingering descendant that keeps stdout and stderr
//                        open, writes "child=<pid>\ngrandchild=<pid>\n" atomically to <pidFile>,
//                        prints "parent-done", and exits 0 immediately
//   spawn-stubborn-linger <ms> <pidFile>  macOS and Linux: the same with a descendant that ignores SIGTERM
//   spawn-own-group-linger <ms> <pidFile>  macOS and Linux: the same with a descendant in a process group of its own
//   folder               Windows: prints "folder=<name of the folder that holds this program>"
//   fork-exit            macOS and Linux: forks a child that ends through std::exit(0), waits for it, then prints
//                        "temp-folder-kept=1" when its temp folder still exists, else "temp-folder-kept=0"
//   echo                 writes each piece of stdin to stdout as soon as it reads it, until the end of input
//   read-then-sleep <n>  reads n bytes of stdin, prints "read=<count>", then sleeps 30 s without reading
//   pid-sleep            macOS and Linux: prints "pid=<process id>", then sleeps 30 s without reading stdin
//   stdin-closed <ms>    macOS and Linux: closes stdin unread, prints "closed", then sleeps <ms> milliseconds
//   read-then-write <n>  macOS and Linux: reads 4096 bytes of stdin with read(), then does what write-then-read <n> does
//   push / pull / update / sync / status / --no-optional-locks
//                        when GE_TEST_VCS_STUB_MODE is set: stand-in VCS command ("status" and
//                        "--no-optional-locks" exit 0; remote commands run "env" with optional
//                        GE_TEST_VCS_STUB_OUT, "auth-fail", "permission-denied", "local-permission-denied",
//                        or "linger" with GE_TEST_VCS_STUB_MS and optional GE_TEST_VCS_STUB_PIDFILE)

#include "Types/ParseNumber.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#if defined(_WIN32)
#  include <fcntl.h>
#  include <io.h>
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <fcntl.h>
#  include <signal.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace {
int Streams()
{
    std::fputs("to-stderr\n", stderr);
    std::fflush(stderr);
    std::fputs("to-stdout\n", stdout);
    return 0;
}

int Interleaved()
{
    std::fputs("out 1\n", stdout);
    std::fflush(stdout);
    std::fputs("err 1\n", stderr);
    std::fflush(stderr);
    std::fputs("out 2\n", stdout);
    std::fflush(stdout);
    return 0;
}

// The shape of a failed cmake: its first argument, its error text on stderr, one more line, exit 3.
int FailedTool(const char* text)
{
    std::printf("%s\n", text);
    std::fflush(stdout);
    std::fputs("CMake Error: no generator\n", stderr);
    std::fflush(stderr);
    std::fputs("-- Configuring incomplete\n", stdout);
    std::fflush(stdout);
    return 3;
}

int Line(std::size_t length)
{
    std::fputs("before\n", stdout);
    const std::string line(length, 'x');
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fputs("\nafter\n", stdout);
    return 0;
}

int StderrFlood(std::size_t length)
{
    const std::string flood(length, 'e');
    std::fwrite(flood.data(), 1, flood.size(), stderr);
    std::fputs("END", stderr);
    std::fflush(stderr);
    std::fputs("done\n", stdout);
    return 0;
}

int Stdin()
{
#if defined(_WIN32)
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    const std::string input((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
    std::printf("bytes=%zu\n", input.size());
    std::printf("first=%s\n", input.substr(0, input.find('\n')).c_str());
    return 0;
}

// Writes before it reads: with more than a pipe buffer on each side, a parent that
// wrote stdin on its reading thread would wait on this child forever.
int WriteThenRead(std::size_t length)
{
    const std::string line(length, 'o');
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fputs("\n", stdout);
    std::fflush(stdout);
#if defined(_WIN32)
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    const std::string input((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
    std::printf("bytes=%zu\n", input.size());
    return 0;
}

int CarriageReturns()
{
#if defined(_WIN32)
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    std::fputs("a\rb\r\nc\n", stdout);
    return 0;
}

int Report(int argc, char** argv)
{
    std::printf("cwd=%s\n", std::filesystem::current_path().generic_string().c_str());
    for (int i = 2; i < argc; ++i)
    {
        const char* value = std::getenv(argv[i]);
        if (value != nullptr)
            std::printf("[%s=%s]\n", argv[i], value);
        else
            std::printf("[%s unset]\n", argv[i]);
    }
    return 0;
}

int Sleep()
{
    std::fputs("sleeping\n", stdout);
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::seconds(30));
    return 0;
}

int Linger(unsigned long long milliseconds)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
    return 0;
}

int StreamLines(unsigned long long milliseconds)
{
    constexpr std::chrono::milliseconds kPause{1};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (std::fputs("line\n", stdout) < 0 || std::fflush(stdout) != 0)
            return 0;
        std::this_thread::sleep_for(kPause);
    }
    return 0;
}

bool WritePidFileAtomically(const std::filesystem::path& pidFile,
                            std::uint64_t childPid,
                            std::uint64_t grandchildPid)
{
    std::filesystem::path tempFile = pidFile;
    tempFile += ".tmp";
    {
        std::ofstream output(tempFile, std::ios::binary | std::ios::trunc);
        if (!output)
            return false;
        output << "child=" << childPid << "\ngrandchild=" << grandchildPid << "\n";
        output.flush();
        if (!output)
            return false;
    }
    std::error_code error;
    std::filesystem::rename(tempFile, pidFile, error);
    return !error;
}

int ChildTree(unsigned long long milliseconds, const std::filesystem::path& pidFile)
{
#if defined(_WIN32)
    wchar_t self[MAX_PATH];
    if (::GetModuleFileNameW(nullptr, self, MAX_PATH) == 0)
        return 3;
    std::wstring commandLine = L"\"" + std::wstring(self) + L"\" linger " + std::to_wstring(milliseconds);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION grandchild{};
    if (!::CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                          nullptr, nullptr, &startup, &grandchild))
        return 3;
    const std::uint64_t grandchildPid = static_cast<std::uint64_t>(grandchild.dwProcessId);
    ::CloseHandle(grandchild.hThread);
    ::CloseHandle(grandchild.hProcess);
    if (!WritePidFileAtomically(pidFile, static_cast<std::uint64_t>(::GetCurrentProcessId()), grandchildPid))
        return 3;
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
    return 0;
#else
    std::fflush(stdout);
    const pid_t grandchild = ::fork();
    if (grandchild < 0)
        return 3;
    if (grandchild == 0)
    {
        const int nullFd = ::open("/dev/null", O_WRONLY);
        if (nullFd >= 0)
        {
            ::dup2(nullFd, STDOUT_FILENO);
            ::dup2(nullFd, STDERR_FILENO);
            ::close(nullFd);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
        ::_exit(0);
    }
    if (!WritePidFileAtomically(pidFile, static_cast<std::uint64_t>(::getpid()),
                                static_cast<std::uint64_t>(grandchild)))
        return 3;
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
    int status = 0;
    while (::waitpid(grandchild, &status, 0) < 0 && errno == EINTR) {}
    return 0;
#endif
}

// Which signals to the group of the parent end the descendant of SpawnDetachedLinger.
enum class LingerEnd
{
    AnySignal,
    OnlySigkill, // it ignores SIGTERM; macOS and Linux
    None,        // it is in a group of its own; macOS and Linux
};

int SpawnDetachedLinger(unsigned long long milliseconds, const char* pidFilePath, [[maybe_unused]] LingerEnd end)
{
    const std::filesystem::path pidFile(std::u8string_view(reinterpret_cast<const char8_t*>(pidFilePath)));
#if defined(_WIN32)
    wchar_t self[MAX_PATH];
    if (::GetModuleFileNameW(nullptr, self, MAX_PATH) == 0)
        return 3;
    std::wstring commandLine = L"\"" + std::wstring(self) + L"\" linger " + std::to_wstring(milliseconds);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = ::GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = ::GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION descendant{};
    if (!::CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                          nullptr, nullptr, &startup, &descendant))
        return 3;
    const std::uint64_t descendantPid = static_cast<std::uint64_t>(descendant.dwProcessId);
    ::CloseHandle(descendant.hThread);
    ::CloseHandle(descendant.hProcess);
    if (!WritePidFileAtomically(pidFile, static_cast<std::uint64_t>(::GetCurrentProcessId()), descendantPid))
        return 3;
    std::fputs("parent-done\n", stdout);
    std::fflush(stdout);
    return 0;
#else
    std::fflush(stdout);
    std::fflush(stderr);
    if (end == LingerEnd::OnlySigkill)
        ::signal(SIGTERM, SIG_IGN); // the descendant inherits it
    const pid_t descendant = ::fork();
    if (descendant < 0)
        return 3;
    if (descendant > 0 && end == LingerEnd::None && ::setpgid(descendant, descendant) != 0)
        return 3;
    if (descendant == 0)
    {
        // Keep stdout and stderr open so the test verifies the parent returns
        // without waiting for a lingering descendant holding the pipes.
        std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
        ::_exit(0);
    }
    if (!WritePidFileAtomically(pidFile, static_cast<std::uint64_t>(::getpid()),
                                static_cast<std::uint64_t>(descendant)))
        return 3;
    std::fputs("parent-done\n", stdout);
    std::fflush(stdout);
    return 0;
#endif
}

// Writes each piece of stdin to stdout as soon as it is read, so its output fills
// while its input is still being written.
int Echo()
{
#if defined(_WIN32)
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    char buffer[4096];
    std::size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), stdin)) > 0)
    {
        std::fwrite(buffer, 1, got, stdout);
        std::fflush(stdout);
    }
    return 0;
}

// Reads `length` bytes of stdin and no more, says so, then sleeps without reading.
int ReadThenSleep(std::size_t length)
{
#if defined(_WIN32)
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    std::string input(length, '\0');
    const std::size_t got = std::fread(input.data(), 1, length, stdin);
    std::printf("read=%zu\n", got);
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::seconds(30));
    return 0;
}

#if defined(_WIN32)
// An inherited handle keeps its value in the child, so the parent passes the value
// and the event's name; CompareObjectHandles tells whether both name one object.
int Holds(const char* handleValue, const char* eventName)
{
    const std::optional<std::uint64_t> value = GameEngine::ParseUnsigned(handleValue);
    if (!value)
        return 3;
    using CompareObjectHandlesFn = BOOL(WINAPI*)(HANDLE, HANDLE);
    const auto compare = reinterpret_cast<CompareObjectHandlesFn>(
        ::GetProcAddress(::GetModuleHandleW(L"kernelbase.dll"), "CompareObjectHandles"));
    HANDLE byName = ::OpenEventA(SYNCHRONIZE, FALSE, eventName);
    if (compare == nullptr || byName == nullptr)
        return 3;
    std::printf("holds=%d\n", compare(reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(*value)), byName) ? 1 : 0);
    ::CloseHandle(byName);
    return 0;
}

// The descendant inherits this process's stdin and nothing else, and outlives it.
int StdinHolder(const char* milliseconds)
{
    wchar_t self[MAX_PATH];
    if (::GetModuleFileNameW(nullptr, self, MAX_PATH) == 0)
        return 3;
    std::wstring commandLine = L"\"" + std::wstring(self) + L"\" linger ";
    for (const char* digit = milliseconds; *digit != '\0'; ++digit)
        commandLine.push_back(static_cast<wchar_t>(*digit));

    HANDLE stdinHandle = ::GetStdHandle(STD_INPUT_HANDLE);
    SIZE_T attrSize = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::string attrStorage(attrSize, '\0');
    auto attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrStorage.data());
    if (!::InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize) ||
        !::UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &stdinHandle,
                                     sizeof(stdinHandle), nullptr, nullptr))
        return 3;
    STARTUPINFOEXW siex{};
    siex.StartupInfo.cb = sizeof(siex);
    siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    siex.StartupInfo.hStdInput = stdinHandle;
    siex.lpAttributeList = attrList;
    PROCESS_INFORMATION pi{};
    const BOOL created = ::CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, TRUE,
                                          CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                                          &siex.StartupInfo, &pi);
    ::DeleteProcThreadAttributeList(attrList);
    if (!created)
        return 3;
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    std::printf("descendant=%lu\n", pi.dwProcessId);
    std::fflush(stdout);
    return 0;
}

// Two copies of this program under one name tell which copy a search started.
int Folder()
{
    wchar_t self[MAX_PATH];
    if (::GetModuleFileNameW(nullptr, self, MAX_PATH) == 0)
        return 3;
    std::printf("folder=%s\n", std::filesystem::path(self).parent_path().filename().string().c_str());
    return 0;
}
#else
// The child runs the static destructors of its copies of this program's objects, the temp root among them.
int ForkExit()
{
    std::fflush(stdout);
    const pid_t child = ::fork();
    if (child < 0)
        return 3;
    if (child == 0)
        std::exit(0);
    int status = 0;
    if (::waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return 3;
    std::error_code error;
    const bool kept = std::filesystem::is_directory(std::filesystem::temp_directory_path(error), error);
    std::printf("temp-folder-kept=%d\n", kept ? 1 : 0);
    return 0;
}

// Prints "pid=<process id>", then sleeps 30 s without reading stdin.
int PidSleep()
{
    std::printf("pid=%d\n", static_cast<int>(::getpid()));
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::seconds(30));
    return 0;
}

// Closes stdin before anything is read from it, prints "closed", then sleeps.
int StdinClosed(unsigned long long milliseconds)
{
    ::close(STDIN_FILENO);
    std::fputs("closed\n", stdout);
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
    return 0;
}

// The descendant keeps this process's stdin and does not read it. Its stdout and stderr go to
// /dev/null, so the output pipes close when this process exits.
int StdinHolder(unsigned long long milliseconds)
{
    std::fflush(stdout);
    const pid_t descendant = ::fork();
    if (descendant < 0)
        return 3;
    if (descendant == 0)
    {
        const int null = ::open("/dev/null", O_WRONLY);
        if (null < 0 || ::dup2(null, STDOUT_FILENO) < 0 || ::dup2(null, STDERR_FILENO) < 0)
            ::_exit(3);
        ::close(null);
        std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
        ::_exit(0);
    }
    std::printf("descendant=%d\n", static_cast<int>(descendant));
    std::fflush(stdout);
    return 0;
}

// Reads 4 KiB of stdin with read(), then does what write-then-read <n> does.
int ReadThenWrite(std::size_t length)
{
    char buffer[4096];
    std::size_t got = 0;
    while (got < sizeof(buffer))
    {
        const ssize_t n = ::read(STDIN_FILENO, buffer + got, sizeof(buffer) - got);
        if (n <= 0)
            return 4;
        got += static_cast<std::size_t>(n);
    }
    return WriteThenRead(length);
}
#endif

std::string FormatEnvVarLine(const char* name)
{
    const char* value = std::getenv(name);
    if (value != nullptr)
        return "[" + std::string(name) + "=" + value + "]\n";
    return "[" + std::string(name) + " unset]\n";
}

std::optional<std::filesystem::path> ReadPathEnv(const char* narrowName, const wchar_t* wideName)
{
#if defined(_WIN32)
    (void)narrowName;
    if (const wchar_t* value = _wgetenv(wideName); value != nullptr && value[0] != L'\0')
        return std::filesystem::path(value);
#else
    (void)wideName;
    if (const char* value = std::getenv(narrowName); value != nullptr && value[0] != '\0')
        return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(value)));
#endif
    return std::nullopt;
}

// Stand-in VCS remote command for tests when GE_TEST_VCS_STUB_MODE is set.
int RunVcsStub(const std::string& mode, const char* stubMode)
{
    if (mode == "--no-optional-locks" || mode == "status")
        return 0;
    if (mode != "push" && mode != "pull" && mode != "update" && mode != "sync")
        return 2;

    const std::string_view behavior(stubMode);
    if (behavior == "env")
    {
        const std::string report = FormatEnvVarLine("GIT_TERMINAL_PROMPT") + FormatEnvVarLine("GCM_INTERACTIVE");
        std::fputs(report.c_str(), stdout);
        std::fflush(stdout);
        if (const std::optional<std::filesystem::path> outPath =
                ReadPathEnv("GE_TEST_VCS_STUB_OUT", L"GE_TEST_VCS_STUB_OUT"))
        {
            std::ofstream out(*outPath, std::ios::binary | std::ios::trunc);
            out << report;
        }
        return 0;
    }
    if (behavior == "auth-fail")
    {
        std::fputs("fatal: could not read Username for 'https://example.invalid': terminal prompts disabled\n", stderr);
        std::fflush(stderr);
        return 128;
    }
    if (behavior == "permission-denied")
    {
        std::fputs("git@example.invalid: Permission denied (publickey).\n"
                   "fatal: Could not read from remote repository.\n",
                   stderr);
        std::fflush(stderr);
        return 128;
    }
    if (behavior == "local-permission-denied")
    {
        std::fputs("error: unable to unlink old 'Assets/foo': Permission denied\n", stderr);
        std::fflush(stderr);
        return 1;
    }
    if (behavior == "linger")
    {
        unsigned long long ms = 4000;
        if (const char* msEnv = std::getenv("GE_TEST_VCS_STUB_MS"); msEnv != nullptr && msEnv[0] != '\0')
        {
            if (const auto parsed = GameEngine::ParseUnsigned(msEnv))
                ms = *parsed;
        }
        if (const std::optional<std::filesystem::path> pidFile =
                ReadPathEnv("GE_TEST_VCS_STUB_PIDFILE", L"GE_TEST_VCS_STUB_PIDFILE"))
            return ChildTree(ms, *pidFile);
        return Linger(ms);
    }
    return 2;
}
} // namespace

int main(int argc, char** argv)
{
    if (argc < 2)
        return 2;
    const std::string mode = argv[1];
    if (const char* stubMode = std::getenv("GE_TEST_VCS_STUB_MODE"); stubMode != nullptr && stubMode[0] != '\0')
    {
        if (mode == "push" || mode == "pull" || mode == "update" || mode == "sync" ||
            mode == "--no-optional-locks" || mode == "status")
            return RunVcsStub(mode, stubMode);
    }
    // The count of a mode that takes one; nullopt when the argument is missing or is not a whole number.
    const std::optional<std::uint64_t> count = argc == 3 ? GameEngine::ParseUnsigned(argv[2]) : std::nullopt;
    if (mode == "streams")
        return Streams();
    if (mode == "interleaved")
        return Interleaved();
    if (mode == "failed-tool" && argc == 3)
        return FailedTool(argv[2]);
    if (mode == "line" && count)
        return Line(*count);
    if (mode == "stderr-flood" && count)
        return StderrFlood(*count);
    if (mode == "stdin")
        return Stdin();
    if (mode == "write-then-read" && count)
        return WriteThenRead(*count);
    if (mode == "carriage-returns")
        return CarriageReturns();
    if (mode == "report")
        return Report(argc, argv);
    if (mode == "sleep")
        return Sleep();
    if (mode == "linger" && count)
        return Linger(*count);
    if (mode == "stream-lines" && count)
        return StreamLines(*count);
    if (mode == "child-tree" && argc == 4)
    {
        if (const std::optional<std::uint64_t> ms = GameEngine::ParseUnsigned(argv[2]))
        {
            const std::filesystem::path pidFile(std::u8string_view(reinterpret_cast<const char8_t*>(argv[3])));
            return ChildTree(*ms, pidFile);
        }
    }
    if (mode == "spawn-detached-linger" && argc == 4)
    {
        if (const std::optional<std::uint64_t> ms = GameEngine::ParseUnsigned(argv[2]))
            return SpawnDetachedLinger(*ms, argv[3], LingerEnd::AnySignal);
    }
    if (mode == "echo")
        return Echo();
    if (mode == "read-then-sleep" && count)
        return ReadThenSleep(static_cast<std::size_t>(*count));
#if defined(_WIN32)
    if (mode == "holds" && argc == 4)
        return Holds(argv[2], argv[3]);
    if (mode == "stdin-holder" && argc == 3)
        return StdinHolder(argv[2]);
    if (mode == "folder")
        return Folder();
#else
    if ((mode == "spawn-stubborn-linger" || mode == "spawn-own-group-linger") && argc == 4)
    {
        const LingerEnd end = mode == "spawn-stubborn-linger" ? LingerEnd::OnlySigkill : LingerEnd::None;
        if (const std::optional<std::uint64_t> ms = GameEngine::ParseUnsigned(argv[2]))
            return SpawnDetachedLinger(*ms, argv[3], end);
    }
    if (mode == "fork-exit")
        return ForkExit();
    if (mode == "pid-sleep")
        return PidSleep();
    if (mode == "stdin-closed" && count)
        return StdinClosed(*count);
    if (mode == "stdin-holder" && count)
        return StdinHolder(*count);
    if (mode == "read-then-write" && count)
        return ReadThenWrite(*count);
#endif
    return 2;
}
