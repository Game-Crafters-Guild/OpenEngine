// What a ConsoleSink shows on Windows: non-ASCII text (Latin, Cyrillic, CJK), per-stream color only on a live console,
// and SetConfig toggling color on and off. In a pseudo console, ConsoleSinkProbe reads its screen buffer back with the
// wide read call; when redirected to a pipe or files after start, the test verifies the raw bytes and absence of escapes.

#include "ConsoleSinkProbe.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace
{

namespace fs = std::filesystem;

constexpr std::chrono::milliseconds kProbeTimeout{30000};
constexpr COORD kPseudoConsoleSize{120, 30};

fs::path ProbePath()
{
    wchar_t executablePath[MAX_PATH];
    GetModuleFileNameW(nullptr, executablePath, MAX_PATH);
    return fs::path(executablePath).parent_path() / L"ConsoleSinkProbe.exe";
}

// A thread attribute list that holds one attribute.
class OneAttributeList
{
  public:
    OneAttributeList(DWORD_PTR attribute, void* value, size_t valueSize)
    {
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        m_Storage.resize(size);
        InitializeProcThreadAttributeList(Get(), 1, 0, &size);
        UpdateProcThreadAttribute(Get(), 0, attribute, value, valueSize, nullptr, nullptr);
    }
    ~OneAttributeList() { DeleteProcThreadAttributeList(Get()); }
    OneAttributeList(const OneAttributeList&) = delete;
    OneAttributeList& operator=(const OneAttributeList&) = delete;

    LPPROC_THREAD_ATTRIBUTE_LIST Get() { return reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(m_Storage.data()); }

  private:
    std::vector<std::byte> m_Storage;
};

// Starts the probe, waits for it and returns its exit code; on a timeout it ends the probe and returns STILL_ACTIVE.
DWORD StartAndWait(std::wstring commandLine, STARTUPINFOEXW& startup, BOOL inheritHandles, DWORD flags)
{
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, inheritHandles,
                        flags | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &process))
    {
        ADD_FAILURE() << "CreateProcessW failed with " << GetLastError();
        return STILL_ACTIVE;
    }
    CloseHandle(process.hThread);
    DWORD exitCode = STILL_ACTIVE;
    if (WaitForSingleObject(process.hProcess, static_cast<DWORD>(kProbeTimeout.count())) == WAIT_OBJECT_0)
        GetExitCodeProcess(process.hProcess, &exitCode);
    else
        TerminateProcess(process.hProcess, STILL_ACTIVE);
    CloseHandle(process.hProcess);
    return exitCode;
}

std::string ReadToEnd(HANDLE pipe)
{
    std::string bytes;
    char buffer[4096];
    DWORD read = 0;
    while (ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) && read > 0)
        bytes.append(buffer, read);
    return bytes;
}

std::string ReadFileBytes(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// Runs the probe with `arguments` in a new pseudo console and returns its exit code.
DWORD RunProbeInPseudoConsole(const std::wstring& arguments)
{
    HANDLE inputRead = nullptr, inputWrite = nullptr, outputRead = nullptr, outputWrite = nullptr;
    if (!CreatePipe(&inputRead, &inputWrite, nullptr, 0) || !CreatePipe(&outputRead, &outputWrite, nullptr, 0))
    {
        ADD_FAILURE() << "CreatePipe failed with " << GetLastError();
        return STILL_ACTIVE;
    }
    HPCON console = nullptr;
    const HRESULT created = CreatePseudoConsole(kPseudoConsoleSize, inputRead, outputWrite, 0, &console);
    CloseHandle(inputRead);
    CloseHandle(outputWrite);
    if (FAILED(created))
    {
        ADD_FAILURE() << "CreatePseudoConsole failed with " << created;
        CloseHandle(inputWrite);
        CloseHandle(outputRead);
        return STILL_ACTIVE;
    }
    // The pseudo console stops when nothing reads what it renders.
    std::thread drain([outputRead] { ReadToEnd(outputRead); });

    DWORD exitCode = STILL_ACTIVE;
    {
        OneAttributeList attributes(PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, console, sizeof(console));
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        // Empty standard handles: the probe gets the pseudo console's handles, not a pipe of this test program.
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.lpAttributeList = attributes.Get();
        exitCode = StartAndWait(L"\"" + ProbePath().wstring() + L"\" " + arguments, startup, FALSE, 0);
    }
    ClosePseudoConsole(console);
    drain.join();
    CloseHandle(outputRead);
    CloseHandle(inputWrite);

    EXPECT_NE(exitCode, static_cast<DWORD>(kConsoleSinkProbeNoConsole)) << "the probe's output is not the console";
    EXPECT_EQ(exitCode, 0u);
    return exitCode;
}

std::wstring ReadScreenFile(const fs::path& screenFile)
{
    const std::string bytes = ReadFileBytes(screenFile);
    return std::wstring(reinterpret_cast<const wchar_t*>(bytes.data()), bytes.size() / sizeof(wchar_t));
}

// Runs the probe in a new pseudo console and returns the screen rows that the probe wrote into `screenFile`.
std::wstring ReadProbeScreenInPseudoConsole(const fs::path& screenFile)
{
    RunProbeInPseudoConsole(L"\"" + screenFile.wstring() + L"\"");
    return ReadScreenFile(screenFile);
}

std::wstring RowAttributeForSuffix(std::wstring_view screen, std::wstring_view suffix)
{
    const std::wstring needle = std::wstring(L" ") + std::wstring(suffix) + L"\n";
    const size_t pos = screen.find(needle);
    if (pos == std::wstring_view::npos)
        return {};
    const size_t lineStart = screen.rfind(L'\n', pos);
    const size_t attrStart = (lineStart == std::wstring_view::npos) ? size_t{0} : lineStart + 1;
    return std::wstring(screen.substr(attrStart, pos - attrStart));
}

// Runs the probe with no console and its standard output and error in one pipe, and returns the pipe's bytes.
std::string RunProbeIntoPipe()
{
    SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE read = nullptr, write = nullptr;
    if (!CreatePipe(&read, &write, &inheritable, 0))
    {
        ADD_FAILURE() << "CreatePipe failed with " << GetLastError();
        return {};
    }
    SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);

    DWORD exitCode = STILL_ACTIVE;
    std::string bytes;
    {
        OneAttributeList attributes(PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &write, sizeof(write));
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdOutput = write;
        startup.StartupInfo.hStdError = write;
        startup.lpAttributeList = attributes.Get();
        std::thread reader([&bytes, read] { bytes = ReadToEnd(read); });
        exitCode = StartAndWait(L"\"" + ProbePath().wstring() + L"\"", startup, TRUE, DETACHED_PROCESS);
        CloseHandle(write);
        reader.join();
    }
    CloseHandle(read);
    EXPECT_EQ(exitCode, 0u);
    return bytes;
}

class ConsoleSinkTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Folder = fs::temp_directory_path() / ("ge_console_sink_" + std::to_string(GetCurrentProcessId()));
        std::error_code ec;
        fs::create_directories(m_Folder, ec);
        ASSERT_TRUE(fs::is_directory(m_Folder)) << ec.message();
    }

    void TearDown() override
    {
        std::error_code ec;
        fs::remove_all(m_Folder, ec);
    }

    fs::path m_Folder;
};

TEST_F(ConsoleSinkTest, ConsoleShowsTextOutsideAsciiInTheLevelColor)
{
    const std::wstring screen = ReadProbeScreenInPseudoConsole(m_Folder / L"screen.bin");

    const std::wstring text = kConsoleSinkProbeWideText;
    // The legacy attribute of the first cell: green for Info (ESC[32m), dark yellow for Warning (ESC[33m).
    const std::wstring infoRow = std::to_wstring(FOREGROUND_GREEN) + L" [INFO] " + text + L"\n";
    const std::wstring warningRow = std::to_wstring(FOREGROUND_RED | FOREGROUND_GREEN) + L" [WARN] " + text + L"\n";
    EXPECT_NE(screen.find(infoRow), std::wstring::npos) << "screen rows:\n" << ::testing::PrintToString(screen);
    EXPECT_NE(screen.find(warningRow), std::wstring::npos) << "screen rows:\n" << ::testing::PrintToString(screen);
    EXPECT_EQ(screen.find(L'\x1b'), std::wstring::npos) << "a color sequence shows as text";
}

TEST_F(ConsoleSinkTest, ConsoleShowsEveryLetterOfALineLongerThanTheSinkBuffer)
{
    const std::wstring screen = ReadProbeScreenInPseudoConsole(m_Folder / L"screen.bin");

    // The line wraps over rows; a letter that the sink splits shows as U+FFFD.
    EXPECT_EQ(std::count(screen.begin(), screen.end(), kConsoleSinkProbeLongLineWideLetter),
              kConsoleSinkProbeLongLineLetters);
    EXPECT_EQ(screen.find(L'\xFFFD'), std::wstring::npos) << ::testing::PrintToString(screen);
}

TEST_F(ConsoleSinkTest, RedirectedOutputHoldsTheUtf8BytesWithNoColor)
{
    const std::string bytes = RunProbeIntoPipe();

    const std::string text = kConsoleSinkProbeText;
    EXPECT_NE(bytes.find("[INFO] " + text + "\r\n"), std::string::npos) << ::testing::PrintToString(bytes);
    EXPECT_NE(bytes.find("[WARN] " + text + "\r\n"), std::string::npos) << ::testing::PrintToString(bytes);
    EXPECT_EQ(bytes.find('\x1b'), std::string::npos) << "a color sequence went into the pipe";
}

// The sink starts while both streams are the console. Then _dup2 points standard output and standard error at two
// files, as a log capture does: each line goes to the file of its stream as UTF-8.
TEST_F(ConsoleSinkTest, AStreamRedirectedAfterTheSinkStartsGetsEveryLine)
{
    const fs::path outputFile = m_Folder / L"output.txt";
    const fs::path errorFile = m_Folder / L"error.txt";
    RunProbeInPseudoConsole(std::wstring(kConsoleSinkProbeRedirectFlag) + L" \"" + outputFile.wstring() + L"\" \"" +
                            errorFile.wstring() + L"\"");

    const std::string text = kConsoleSinkProbeText;
    const std::string output = ReadFileBytes(outputFile);
    for (const char* level : {"TRACE", "DEBUG", "INFO"})
        EXPECT_NE(output.find(std::string("[") + level + "] " + text), std::string::npos)
            << level << " in " << ::testing::PrintToString(output);
    EXPECT_EQ(output.find('\x1b'), std::string::npos) << "a color sequence went into the redirected output";
    const std::string errors = ReadFileBytes(errorFile);
    for (const char* level : {"WARN", "ERROR", "CRITICAL"})
        EXPECT_NE(errors.find(std::string("[") + level + "] " + text), std::string::npos)
            << level << " in " << ::testing::PrintToString(errors);
    EXPECT_EQ(errors.find('\x1b'), std::string::npos) << "a color sequence went into the redirected error";
}

TEST_F(ConsoleSinkTest, RedirectingOnlyStderrKeepsStdoutColoredAndStderrPlain)
{
    const fs::path errorFile = m_Folder / L"error.txt";
    const fs::path screenFile = m_Folder / L"screen.bin";
    RunProbeInPseudoConsole(std::wstring(kConsoleSinkProbeRedirectStderrFlag) + L" \"" + errorFile.wstring() +
                            L"\" \"" + screenFile.wstring() + L"\"");

    const std::wstring screen = ReadScreenFile(screenFile);
    const std::wstring infoRow = std::to_wstring(FOREGROUND_GREEN) + L" [INFO] " + kConsoleSinkProbeWideText + L"\n";
    EXPECT_NE(screen.find(infoRow), std::wstring::npos) << "screen rows:\n" << ::testing::PrintToString(screen);
    EXPECT_EQ(screen.find(L'\x1b'), std::wstring::npos) << "a color sequence shows as text";

    const std::string errors = ReadFileBytes(errorFile);
    EXPECT_NE(errors.find(std::string("[WARN] ") + kConsoleSinkProbeText), std::string::npos)
        << ::testing::PrintToString(errors);
    EXPECT_EQ(errors.find('\x1b'), std::string::npos) << "a color sequence went into the redirected error";
}

TEST_F(ConsoleSinkTest, RedirectingOnlyStdoutKeepsStderrColoredAndStdoutPlain)
{
    const fs::path outputFile = m_Folder / L"output.txt";
    const fs::path screenFile = m_Folder / L"screen.bin";
    RunProbeInPseudoConsole(std::wstring(kConsoleSinkProbeRedirectStdoutFlag) + L" \"" + outputFile.wstring() +
                            L"\" \"" + screenFile.wstring() + L"\"");

    const std::string output = ReadFileBytes(outputFile);
    EXPECT_NE(output.find(std::string("[INFO] ") + kConsoleSinkProbeText), std::string::npos)
        << ::testing::PrintToString(output);
    EXPECT_EQ(output.find('\x1b'), std::string::npos) << "a color sequence went into the redirected output";

    const std::wstring screen = ReadScreenFile(screenFile);
    const std::wstring warningRow =
        std::to_wstring(FOREGROUND_RED | FOREGROUND_GREEN) + L" [WARN] " + kConsoleSinkProbeWideText + L"\n";
    EXPECT_NE(screen.find(warningRow), std::wstring::npos) << "screen rows:\n" << ::testing::PrintToString(screen);
    EXPECT_EQ(screen.find(L'\x1b'), std::wstring::npos) << "a color sequence shows as text";
}

TEST_F(ConsoleSinkTest, SetConfigTogglesConsoleColorsAndEnablesVirtualTerminalLazily)
{
    const fs::path screenFile = m_Folder / L"screen.bin";
    RunProbeInPseudoConsole(std::wstring(kConsoleSinkProbeToggleColorsFlag) + L" \"" + screenFile.wstring() + L"\"");

    const std::wstring screen = ReadScreenFile(screenFile);
    const std::wstring greenAttr = std::to_wstring(FOREGROUND_GREEN);
    const std::wstring plainBeforeAttr = RowAttributeForSuffix(screen, L"[INFO] plain-before");
    const std::wstring coloredMiddleAttr = RowAttributeForSuffix(screen, L"[INFO] colored-middle");
    const std::wstring plainAfterAttr = RowAttributeForSuffix(screen, L"[INFO] plain-after");

    ASSERT_FALSE(plainBeforeAttr.empty()) << "screen rows:\n" << ::testing::PrintToString(screen);
    ASSERT_FALSE(coloredMiddleAttr.empty()) << "screen rows:\n" << ::testing::PrintToString(screen);
    ASSERT_FALSE(plainAfterAttr.empty()) << "screen rows:\n" << ::testing::PrintToString(screen);

    EXPECT_NE(plainBeforeAttr, greenAttr) << "screen rows:\n" << ::testing::PrintToString(screen);
    EXPECT_EQ(coloredMiddleAttr, greenAttr) << "screen rows:\n" << ::testing::PrintToString(screen);
    EXPECT_EQ(plainAfterAttr, plainBeforeAttr) << "screen rows:\n" << ::testing::PrintToString(screen);
    EXPECT_EQ(screen.find(L'\x1b'), std::wstring::npos) << "a color sequence shows as text";
}

} // namespace
