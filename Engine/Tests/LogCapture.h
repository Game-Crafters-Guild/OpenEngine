#pragma once

// Capture of the log stream, for tests that assert on what a code path reports. A test
// that links Logger directly (a module's own tests) uses ScopedLogCapture; a test whose
// code logs through Engine.dll uses ScopedEngineLogCapture (EngineLogCapture.h), which
// adopts the engine's Logger state first.
//
// A capture that sees nothing is indistinguishable from a notice that was never emitted,
// so a test proves the sink live with one line of its own before reading a zero out of it.
//
// RAII: the sink holds a raw pointer to the test's vector, and a fatal assertion would
// skip a trailing ClearSinks() — the next log line would then write through a dangling
// pointer and take the whole suite down. The destructor clears on every exit path, ASSERT
// aborts included, and then puts a working logger back. The logger state is
// process-global: a scope that ends with the logger unable to log has silenced every test
// that follows it in the binary, errors included, while the suite still reports green.

#include "Logger/LogSink.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::TestLog
{

// Keeps either the text of each line or the whole record (level, thread, channel), for a
// test that asserts which thread logged a line.
class CapturingLogSink final : public Logger::LogSink
{
  public:
    explicit CapturingLogSink(std::vector<std::string>* lines) : m_Lines(lines) {}
    explicit CapturingLogSink(std::vector<Logger::LogMessage>* records) : m_Records(records) {}

    void Write(const Logger::LogMessage& message) override
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_Lines)
            m_Lines->push_back(std::string(message.Message));
        else
            m_Records->push_back(message);
    }
    void Flush() override {}
    void Clear()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_Lines)
            m_Lines->clear();
        else
            m_Records->clear();
    }
    bool ShouldLog(Logger::LogLevel) const override { return true; }
    std::string GetName() const override { return "TestCapturingLogSink"; }

  private:
    std::vector<std::string>* m_Lines = nullptr;
    std::vector<Logger::LogMessage>* m_Records = nullptr;
    std::mutex m_Mutex;
};

// Routes every log line at or above minLevel into *out for the scope's lifetime. Call
// Logger::Log::Flush() before reading inside the scope: dispatch is asynchronous. The
// destructor flushes.
class ScopedLogCapture
{
  public:
    explicit ScopedLogCapture(std::vector<std::string>* out, Logger::LogLevel minLevel = Logger::LogLevel::Info)
    {
        Install(std::make_unique<CapturingLogSink>(out), minLevel);
    }

    // Keeps whole records: a test reads LogMessage::ThreadId to tell which thread logged a line.
    explicit ScopedLogCapture(std::vector<Logger::LogMessage>* out, Logger::LogLevel minLevel = Logger::LogLevel::Info)
    {
        Install(std::make_unique<CapturingLogSink>(out), minLevel);
    }

    ~ScopedLogCapture()
    {
        // Dispatch is asynchronous: a line logged during this capture's life is delivered to it,
        // not to whatever sink a caller installs next.
        Logger::Log::Flush();
        Logger::Log::ClearSinks();
        Logger::Log::Initialize({RestoreLevel(), false});
    }

    // Drops what was logged up to now. A test that empties the list itself races the thread of the logger, which can
    // still write a line into it.
    void Clear() const
    {
        Logger::Log::Flush();
        m_Sink->Clear();
    }

    ScopedLogCapture(const ScopedLogCapture&) = delete;
    ScopedLogCapture& operator=(const ScopedLogCapture&) = delete;

  private:
    void Install(std::unique_ptr<CapturingLogSink> sink, Logger::LogLevel minLevel)
    {
        m_LevelOnEntry = Logger::Log::GetLogLevel();
        m_Sink = sink.get();
        Logger::Log::Initialize({minLevel, false});
        Logger::Log::ClearSinks();
        Logger::Log::AddSink(std::move(sink));
    }

    // The console sink Initialize() installs keeps its own copy of the minimum level and
    // is only installed when no sink is left, so coming back at Off would pin a sink that
    // drops everything and that no later Initialize can replace — worse than the state
    // being repaired. A process that had no level of its own comes back at Info, which is
    // what the shipping hosts configure when nothing else has.
    Logger::LogLevel RestoreLevel() const
    {
        return m_LevelOnEntry == Logger::LogLevel::Off ? Logger::LogLevel::Info : m_LevelOnEntry;
    }

    CapturingLogSink* m_Sink = nullptr; // of the logger, until the destructor
    Logger::LogLevel m_LevelOnEntry = Logger::LogLevel::Off;
};

// Puts the logger back in its uninitialized state when the test found it so. ScopedLogCapture
// comes back at Info in that case, so the tests that run after this one would log when they expect not to.
// Declare it before the capture, so that it runs after the capture has given its state back.
class ScopedUninitializedLoggerRestore
{
  public:
    ScopedUninitializedLoggerRestore() : m_WasOff(Logger::Log::GetLogLevel() == Logger::LogLevel::Off) {}
    ~ScopedUninitializedLoggerRestore()
    {
        if (m_WasOff)
            Logger::Log::Shutdown();
    }

    ScopedUninitializedLoggerRestore(const ScopedUninitializedLoggerRestore&) = delete;
    ScopedUninitializedLoggerRestore& operator=(const ScopedUninitializedLoggerRestore&) = delete;

  private:
    bool m_WasOff;
};

inline size_t CountLinesContaining(const std::vector<std::string>& lines, std::string_view needle)
{
    return static_cast<size_t>(std::count_if(lines.begin(), lines.end(),
        [needle](const std::string& l) { return l.find(needle) != std::string::npos; }));
}

inline std::string FirstLineContaining(const std::vector<std::string>& lines, std::string_view needle)
{
    for (const auto& l : lines)
        if (l.find(needle) != std::string::npos)
            return l;
    return {};
}

inline size_t FindLogLineIndex(const std::vector<std::string>& lines, std::string_view needle)
{
    for (size_t lineIndex = 0; lineIndex < lines.size(); ++lineIndex)
        if (lines[lineIndex].find(needle) != std::string::npos)
            return lineIndex;
    return lines.size();
}

} // namespace GameEngine::TestLog
