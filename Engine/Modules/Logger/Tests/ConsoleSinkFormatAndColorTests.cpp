#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
// Verifies zero steady-state heap allocations in LogSink::FormatMessage,
// independent stdout/stderr terminal color detection, and dynamic SetConfig updates.

#include "Logger/LogSink.h"
#include "Memory/AllocationCountScope.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>
#include <string_view>
#include <thread>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <stdlib.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace
{

using namespace Logger;

class FormatProbeSink final : public LogSink
{
  public:
    void Write(const LogMessage&) override {}
    void Flush() override {}
    bool ShouldLog(LogLevel) const override { return true; }
    std::string GetName() const override { return "FormatProbe"; }

    bool MatchesFormatted(const LogMessage& message,
                          bool includeTimestamp,
                          bool includeLevel,
                          bool includeSource,
                          std::string_view expected) const
    {
        const auto formatted = FormatMessage(message, includeTimestamp, includeLevel, includeSource);
        return formatted == expected;
    }
};

std::string BuildExpectedLine(const LogMessage& record)
{
    std::string expected;
#if LOGGER_ENABLE_TIMESTAMPS
    expected += '[';
    expected += FormatTimestamp(record.Timestamp);
    expected += "] ";
#endif
    expected += "[INFO] [T:worker] ";
    expected += record.Message;
    return expected;
}

// Matches AppendTimestamp's 00:00:00 fallback on conversion failure (on Windows, localtime_s fails before the epoch).
std::string ExpectedLocalClockText(std::time_t seconds, int milliseconds)
{
    std::tm localTm = {};
#if defined(_WIN32)
    const bool ok = localtime_s(&localTm, &seconds) == 0;
#else
    const bool ok = localtime_r(&seconds, &localTm) != nullptr;
#endif
    if (!ok)
    {
        localTm = {};
    }
    char text[16];
    std::snprintf(text, sizeof(text), "%02d:%02d:%02d.%03d",
                  localTm.tm_hour, localTm.tm_min, localTm.tm_sec, milliseconds);
    return std::string(text);
}

#if !defined(_WIN32)

class ScopedFd
{
  public:
    ScopedFd() = default;
    explicit ScopedFd(int fd) : m_Fd(fd) {}
    ~ScopedFd() { Reset(); }

    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

    int Get() const { return m_Fd; }
    bool IsValid() const { return m_Fd >= 0; }

    void Reset(int fd = -1)
    {
        if (m_Fd >= 0)
        {
            close(m_Fd);
        }
        m_Fd = fd;
    }

  private:
    int m_Fd = -1;
};

void FlushStandardStreams()
{
    std::cout.flush();
    std::cerr.flush();
    std::fflush(stdout);
    std::fflush(stderr);
}

class ScopedStandardStreams
{
  public:
    ScopedStandardStreams(int outFd, int errFd)
    {
        FlushStandardStreams();
        m_SavedOut.Reset(dup(STDOUT_FILENO));
        m_SavedErr.Reset(dup(STDERR_FILENO));
        if (m_SavedOut.IsValid() && m_SavedErr.IsValid())
        {
            m_Active = (dup2(outFd, STDOUT_FILENO) >= 0) && (dup2(errFd, STDERR_FILENO) >= 0);
        }
    }

    ~ScopedStandardStreams()
    {
        FlushStandardStreams();
        if (m_SavedOut.IsValid())
        {
            (void)dup2(m_SavedOut.Get(), STDOUT_FILENO);
        }
        if (m_SavedErr.IsValid())
        {
            (void)dup2(m_SavedErr.Get(), STDERR_FILENO);
        }
    }

    ScopedStandardStreams(const ScopedStandardStreams&) = delete;
    ScopedStandardStreams& operator=(const ScopedStandardStreams&) = delete;

    bool IsActive() const { return m_Active; }

    bool RedirectStdout(int outFd)
    {
        FlushStandardStreams();
        return dup2(outFd, STDOUT_FILENO) >= 0;
    }

  private:
    ScopedFd m_SavedOut;
    ScopedFd m_SavedErr;
    bool m_Active = false;
};

bool OpenPtyPair(ScopedFd& master, ScopedFd& slave)
{
    const int masterFd = posix_openpt(O_RDWR | O_NOCTTY);
    if (masterFd < 0)
        return false;
    master.Reset(masterFd);

    if (grantpt(masterFd) != 0 || unlockpt(masterFd) != 0)
        return false;

    const char* slavePath = ptsname(masterFd);
    if (slavePath == nullptr)
        return false;

    const int slaveFd = open(slavePath, O_RDWR | O_NOCTTY);
    if (slaveFd < 0)
        return false;
    slave.Reset(slaveFd);

    termios attrs{};
    if (tcgetattr(slaveFd, &attrs) == 0)
    {
        attrs.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        (void)tcsetattr(slaveFd, TCSANOW, &attrs);
    }
    return true;
}

bool OpenPipePair(ScopedFd& readEnd, ScopedFd& writeEnd)
{
    int fds[2] = {-1, -1};
    if (pipe(fds) != 0)
        return false;
    readEnd.Reset(fds[0]);
    writeEnd.Reset(fds[1]);
    return true;
}

std::string ReadPipeToEnd(int fd)
{
    std::string output;
    char buffer[1024];
    for (;;)
    {
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        const int ready = poll(&pfd, 1, 5000);
        if (ready < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }
        if (ready == 0)
            break;

        const ssize_t bytesRead = read(fd, buffer, sizeof(buffer));
        if (bytesRead > 0)
        {
            output.append(buffer, static_cast<std::size_t>(bytesRead));
            continue;
        }
        if (bytesRead < 0 && errno == EINTR)
            continue;
        break;
    }
    return output;
}

// Drains a PTY master while the slave stays open (closing the slave first on macOS
// discards unread output queued in the PTY buffer).
std::string DrainPtyMaster(int masterFd)
{
    std::string output;
    char buffer[1024];
    bool receivedAny = false;
    for (;;)
    {
        pollfd pfd{};
        pfd.fd = masterFd;
        pfd.events = POLLIN;
        const int timeoutMs = receivedAny ? 10 : 500;
        const int ready = poll(&pfd, 1, timeoutMs);
        if (ready < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }
        if (ready == 0 || (pfd.revents & POLLIN) == 0)
            break;

        const ssize_t bytesRead = read(masterFd, buffer, sizeof(buffer));
        if (bytesRead > 0)
        {
            output.append(buffer, static_cast<std::size_t>(bytesRead));
            receivedAny = true;
            continue;
        }
        if (bytesRead < 0 && errno == EINTR)
            continue;
        break;
    }
    return output;
}

std::string_view ExtractLineContaining(std::string_view text, std::string_view needle)
{
    const std::size_t pos = text.find(needle);
    if (pos == std::string_view::npos)
        return {};
    const std::size_t start = text.rfind('\n', pos);
    const std::size_t lineStart = (start == std::string_view::npos) ? 0u : start + 1u;
    const std::size_t lineEnd = text.find('\n', pos);
    return text.substr(lineStart, lineEnd == std::string_view::npos ? std::string_view::npos : lineEnd - lineStart);
}

#endif // !defined(_WIN32)

} // namespace

TEST(LogSinkFormat, SteadyStateFormatMessageWithTimestampAllocatesNoHeapMemory)
{
    FormatProbeSink sink;

    const std::string payload(128, 'x');
    LogMessage message(LogLevel::Info, payload);
    message.Timestamp = std::chrono::system_clock::now();
    message.SetThreadId("worker");

    LogMessage nextSecondMessage(LogLevel::Info, payload);
    nextSecondMessage.Timestamp = message.Timestamp + std::chrono::seconds(1);
    nextSecondMessage.SetThreadId("worker");

    const std::string expected = BuildExpectedLine(message);
    const std::string expectedNextSecond = BuildExpectedLine(nextSecondMessage);

    // Warm up the thread-local formatting buffer and local-time cache before measuring.
    ASSERT_TRUE(sink.MatchesFormatted(message, /*includeTimestamp=*/true, /*includeLevel=*/true,
                                      /*includeSource=*/false, expected));

    bool allMatched = true;
    std::uint64_t allocations = 0;
    {
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        for (int i = 0; i < 4; ++i)
        {
            if (!sink.MatchesFormatted(message, /*includeTimestamp=*/true, /*includeLevel=*/true,
                                       /*includeSource=*/false, expected))
            {
                allMatched = false;
            }
        }
        if (!sink.MatchesFormatted(nextSecondMessage, /*includeTimestamp=*/true, /*includeLevel=*/true,
                                   /*includeSource=*/false, expectedNextSecond))
        {
            allMatched = false;
        }
        allocations = scope.Count();
    }

    EXPECT_TRUE(allMatched);
    EXPECT_EQ(allocations, 0u);
}

TEST(LogSinkFormat, FormatTimestampFloorsPreEpochMillisecondsAndFormatsEpochInLocalTime)
{
    const TimePoint minus250Ms = TimePoint{} - std::chrono::milliseconds(250);
    const TimePoint minus1Ms = TimePoint{} - std::chrono::milliseconds(1);
    const TimePoint minus1000Ms = TimePoint{} - std::chrono::seconds(1);

    const std::string text250 = FormatTimestamp(minus250Ms);
    EXPECT_EQ(text250.size(), 12u) << text250;
    EXPECT_EQ(text250.find('-'), std::string::npos) << text250;
    EXPECT_EQ(text250, ExpectedLocalClockText(static_cast<std::time_t>(-1), 750)) << text250;

    const std::string text1 = FormatTimestamp(minus1Ms);
    EXPECT_EQ(text1.size(), 12u) << text1;
    EXPECT_EQ(text1.find('-'), std::string::npos) << text1;
    EXPECT_EQ(text1, ExpectedLocalClockText(static_cast<std::time_t>(-1), 999)) << text1;

    const std::string text1000 = FormatTimestamp(minus1000Ms);
    EXPECT_EQ(text1000.size(), 12u) << text1000;
    EXPECT_EQ(text1000.find('-'), std::string::npos) << text1000;
    EXPECT_EQ(text1000, ExpectedLocalClockText(static_cast<std::time_t>(-1), 0)) << text1000;

    // Run epoch formatting on a fresh thread so the thread-local timestamp cache starts uninitialized.
    std::string epochOnFreshThread;
    std::string formattedLineOnFreshThread;
    std::thread worker([&epochOnFreshThread, &formattedLineOnFreshThread]() {
        epochOnFreshThread = FormatTimestamp(TimePoint{});

        FormatProbeSink probe;
        LogMessage epochMessage(LogLevel::Info, "epoch-probe");
        epochMessage.Timestamp = TimePoint{};
        epochMessage.SetThreadId("worker");
        const std::string expectedLine = BuildExpectedLine(epochMessage);
        if (probe.MatchesFormatted(epochMessage, /*includeTimestamp=*/true, /*includeLevel=*/true,
                                   /*includeSource=*/false, expectedLine))
        {
            formattedLineOnFreshThread = expectedLine;
        }
    });
    worker.join();

    const std::string expectedEpoch = ExpectedLocalClockText(static_cast<std::time_t>(0), 0);
    EXPECT_EQ(epochOnFreshThread, expectedEpoch);
    EXPECT_FALSE(formattedLineOnFreshThread.empty());
}

#if !defined(_WIN32)

TEST(ConsoleSinkColor, StdoutTerminalAndStderrPipeAppliesColorOnlyToStdout)
{
    ScopedFd ptyMaster;
    ScopedFd ptySlave;
    ScopedFd pipeRead;
    ScopedFd pipeWrite;
    ASSERT_TRUE(OpenPtyPair(ptyMaster, ptySlave));
    ASSERT_TRUE(OpenPipePair(pipeRead, pipeWrite));

    {
        ScopedStandardStreams streams(ptySlave.Get(), pipeWrite.Get());
        ASSERT_TRUE(streams.IsActive());

        ConsoleSink::Config config;
        config.UseColors = true;
        config.UseStderr = true;
        config.IncludeTimestamp = false;
        config.MinLevel = LogLevel::Trace;
        ConsoleSink sink(config);

        sink.Write(LogMessage(LogLevel::Info, "stdout-terminal-line"));
        sink.Write(LogMessage(LogLevel::Warning, "stderr-pipe-line"));
        sink.Flush();
    }

    pipeWrite.Reset();

    const std::string stdoutBytes = DrainPtyMaster(ptyMaster.Get());
    ptySlave.Reset();
    const std::string stderrBytes = ReadPipeToEnd(pipeRead.Get());

    EXPECT_NE(stdoutBytes.find("[INFO] stdout-terminal-line"), std::string::npos) << stdoutBytes;
    EXPECT_NE(stdoutBytes.find(LogLevelToColorCode(LogLevel::Info)), std::string::npos) << stdoutBytes;
    EXPECT_NE(stdoutBytes.find(GetColorReset()), std::string::npos) << stdoutBytes;

    EXPECT_NE(stderrBytes.find("[WARN] stderr-pipe-line"), std::string::npos) << stderrBytes;
    EXPECT_EQ(stderrBytes.find('\x1b'), std::string::npos) << stderrBytes;
}

TEST(ConsoleSinkColor, StdoutPipeAndStderrTerminalAppliesColorOnlyToStderr)
{
    ScopedFd pipeRead;
    ScopedFd pipeWrite;
    ScopedFd ptyMaster;
    ScopedFd ptySlave;
    ASSERT_TRUE(OpenPipePair(pipeRead, pipeWrite));
    ASSERT_TRUE(OpenPtyPair(ptyMaster, ptySlave));

    {
        ScopedStandardStreams streams(pipeWrite.Get(), ptySlave.Get());
        ASSERT_TRUE(streams.IsActive());

        ConsoleSink::Config config;
        config.UseColors = true;
        config.UseStderr = true;
        config.IncludeTimestamp = false;
        config.MinLevel = LogLevel::Trace;
        ConsoleSink sink(config);

        sink.Write(LogMessage(LogLevel::Info, "stdout-pipe-line"));
        sink.Write(LogMessage(LogLevel::Warning, "stderr-terminal-line"));
        sink.Flush();
    }

    pipeWrite.Reset();

    const std::string stdoutBytes = ReadPipeToEnd(pipeRead.Get());
    const std::string stderrBytes = DrainPtyMaster(ptyMaster.Get());
    ptySlave.Reset();

    EXPECT_NE(stdoutBytes.find("[INFO] stdout-pipe-line"), std::string::npos) << stdoutBytes;
    EXPECT_EQ(stdoutBytes.find('\x1b'), std::string::npos) << stdoutBytes;

    EXPECT_NE(stderrBytes.find("[WARN] stderr-terminal-line"), std::string::npos) << stderrBytes;
    EXPECT_NE(stderrBytes.find(LogLevelToColorCode(LogLevel::Warning)), std::string::npos) << stderrBytes;
    EXPECT_NE(stderrBytes.find(GetColorReset()), std::string::npos) << stderrBytes;
}

TEST(ConsoleSinkColor, RedirectingStdoutAfterConstructionDropsColor)
{
    ScopedFd ptyMaster;
    ScopedFd ptySlave;
    ScopedFd pipeRead;
    ScopedFd pipeWrite;
    ASSERT_TRUE(OpenPtyPair(ptyMaster, ptySlave));
    ASSERT_TRUE(OpenPipePair(pipeRead, pipeWrite));

    {
        ScopedStandardStreams streams(ptySlave.Get(), ptySlave.Get());
        ASSERT_TRUE(streams.IsActive());

        ConsoleSink::Config config;
        config.UseColors = true;
        config.UseStderr = true;
        config.IncludeTimestamp = false;
        config.MinLevel = LogLevel::Trace;
        ConsoleSink sink(config);

        ASSERT_TRUE(streams.RedirectStdout(pipeWrite.Get()));
        sink.Write(LogMessage(LogLevel::Info, "redirected-after-construct"));
        sink.Flush();
    }

    pipeWrite.Reset();
    ptySlave.Reset();

    const std::string redirectedBytes = ReadPipeToEnd(pipeRead.Get());
    EXPECT_NE(redirectedBytes.find("[INFO] redirected-after-construct"), std::string::npos) << redirectedBytes;
    EXPECT_EQ(redirectedBytes.find('\x1b'), std::string::npos) << redirectedBytes;
}

TEST(ConsoleSinkColor, SetConfigTogglesColorOutputOnTerminal)
{
    ScopedFd ptyMaster;
    ScopedFd ptySlave;
    ASSERT_TRUE(OpenPtyPair(ptyMaster, ptySlave));

    {
        ScopedStandardStreams streams(ptySlave.Get(), ptySlave.Get());
        ASSERT_TRUE(streams.IsActive());

        ConsoleSink::Config config;
        config.UseColors = false;
        config.UseStderr = true;
        config.IncludeTimestamp = false;
        config.MinLevel = LogLevel::Trace;

        ConsoleSink startPlain(config);
        startPlain.Write(LogMessage(LogLevel::Info, "plain-before"));

        config.UseColors = true;
        startPlain.SetConfig(config);
        startPlain.Write(LogMessage(LogLevel::Info, "colored-middle"));

        config.UseColors = false;
        startPlain.SetConfig(config);
        startPlain.Write(LogMessage(LogLevel::Info, "plain-after"));

        ConsoleSink::Config coloredConfig = config;
        coloredConfig.UseColors = true;
        ConsoleSink startColored(coloredConfig);
        startColored.Write(LogMessage(LogLevel::Info, "start-colored"));

        coloredConfig.UseColors = false;
        startColored.SetConfig(coloredConfig);
        startColored.Write(LogMessage(LogLevel::Info, "toggled-plain"));
        startColored.Flush();
    }

    const std::string output = DrainPtyMaster(ptyMaster.Get());
    ptySlave.Reset();

    const std::string_view plainBefore = ExtractLineContaining(output, "plain-before");
    const std::string_view coloredMiddle = ExtractLineContaining(output, "colored-middle");
    const std::string_view plainAfter = ExtractLineContaining(output, "plain-after");
    const std::string_view startColoredLine = ExtractLineContaining(output, "start-colored");
    const std::string_view toggledPlainLine = ExtractLineContaining(output, "toggled-plain");

    ASSERT_FALSE(plainBefore.empty()) << output;
    ASSERT_FALSE(coloredMiddle.empty()) << output;
    ASSERT_FALSE(plainAfter.empty()) << output;
    ASSERT_FALSE(startColoredLine.empty()) << output;
    ASSERT_FALSE(toggledPlainLine.empty()) << output;

    EXPECT_EQ(plainBefore.find('\x1b'), std::string_view::npos) << plainBefore;

    EXPECT_NE(coloredMiddle.find(LogLevelToColorCode(LogLevel::Info)), std::string_view::npos) << coloredMiddle;
    EXPECT_NE(coloredMiddle.find(GetColorReset()), std::string_view::npos) << coloredMiddle;

    EXPECT_EQ(plainAfter.find('\x1b'), std::string_view::npos) << plainAfter;

    EXPECT_NE(startColoredLine.find(LogLevelToColorCode(LogLevel::Info)), std::string_view::npos) << startColoredLine;
    EXPECT_NE(startColoredLine.find(GetColorReset()), std::string_view::npos) << startColoredLine;

    EXPECT_EQ(toggledPlainLine.find('\x1b'), std::string_view::npos) << toggledPlainLine;
}

#endif // !defined(_WIN32)
