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
//   folder               Windows: prints "folder=<name of the folder that holds this program>"
//   fork-exit            macOS and Linux: forks a child that ends through std::exit(0), waits for it, then prints
//                        "temp-folder-kept=1" when its temp folder still exists, else "temp-folder-kept=0"
//   echo                 writes each piece of stdin to stdout as soon as it reads it, until the end of input
//   read-then-sleep <n>  reads n bytes of stdin, prints "read=<count>", then sleeps 30 s without reading
//   pid-sleep            macOS and Linux: prints "pid=<process id>", then sleeps 30 s without reading stdin
//   stdin-closed <ms>    macOS and Linux: closes stdin unread, prints "closed", then sleeps <ms> milliseconds
//   read-then-write <n>  macOS and Linux: reads 4096 bytes of stdin with read(), then does what write-then-read <n> does

#include "Types/ParseNumber.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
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
#  include <fcntl.h>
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
} // namespace

int main(int argc, char** argv)
{
    if (argc < 2)
        return 2;
    const std::string mode = argv[1];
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
