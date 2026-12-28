#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "Logger/Logger.h"
#include "Logger/LogSink.h"

#include "LogChannelTable.h"
#include "LoggerInternals.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32) || defined(_WIN64)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace Logger
{

namespace
{
// Set once at startup by RedirectToSharedState; nullptr = this module owns its
// own state (the standalone / single-module case).
Log::LoggerState* s_RedirectedState = nullptr;

// Upper bound on how long dispatched-but-unflushed output may sit in sink
// buffers (FileSink defaults to autoFlush=false, so a burst's trailing lines —
// e.g. a build-completion message — would otherwise stay invisible until later
// traffic happens to fill the stream buffer). The drain thread only arms this
// timeout while sinks are dirty; a flushed, idle logger blocks indefinitely.
constexpr std::chrono::milliseconds kMaxUnflushedSinkLatency{200};

// Poll interval for the deadline-bounded lock acquisition below.
constexpr std::chrono::milliseconds kCrashLockRetryInterval{1};

// std::mutex has no try_lock_until, and a blocking lock() is exactly what a
// death path cannot afford: the thread that holds it may be the one that died.
// Poll to the deadline instead. On success the caller owns the mutex and must
// adopt it.
bool TryLockUntil(std::mutex& mutex, std::chrono::steady_clock::time_point deadline)
{
    for (;;)
    {
        if (mutex.try_lock())
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(kCrashLockRetryInterval);
    }
}

// Call it only after Initialized reads false. While the logger is not initialized, writes "[LEVEL] message" and a
// newline to std::cout in one call and returns true. Otherwise returns false, and the caller sends the line to the
// sinks. It reads Initialized again under FallbackMutex, so a fallback line never overlaps a sink line.
bool WriteFallbackLine(Log::LoggerState& state, LogLevel level, std::string_view message)
{
    const std::string line = std::format("[{}] {}\n", LogLevelToString(level), message);
    std::lock_guard<std::mutex> lock(state.FallbackMutex);
    if (state.Initialized.load(std::memory_order_acquire))
        return false;
    std::cout.write(line.data(), static_cast<std::streamsize>(line.size()));
    return true;
}

// Sets Initialized under FallbackMutex, so a fallback line in progress ends before the change.
void SetInitialized(Log::LoggerState& state, bool initialized)
{
    std::lock_guard<std::mutex> lock(state.FallbackMutex);
    state.Initialized.store(initialized, std::memory_order_release);
}

using SinkList = Log::LoggerState::SinkList;

// The current sink list. The caller holds SinkWriteMutex while it keeps the copy, so ClearSinks and Shutdown
// destroy the sinks they remove before they return.
std::shared_ptr<const SinkList> SnapshotSinks(Log::LoggerState& state)
{
    std::lock_guard<std::mutex> lock(state.SinkListMutex);
    return state.Sinks;
}

// Locks SinkWriteMutex and names this thread in SinkWriteMutexHolder until the unlock, so a sink that logs or flushes
// from its own Write or Flush does not lock the mutex again on this thread.
class SinkWriteLock
{
  public:
    explicit SinkWriteLock(Log::LoggerState& state) : m_State(state)
    {
        m_State.SinkWriteMutex.lock();
        m_State.SinkWriteMutexHolder.store(std::this_thread::get_id());
    }

    ~SinkWriteLock()
    {
        m_State.SinkWriteMutexHolder.store({});
        m_State.SinkWriteMutex.unlock();
    }

    SinkWriteLock(const SinkWriteLock&) = delete;
    SinkWriteLock& operator=(const SinkWriteLock&) = delete;

  private:
    Log::LoggerState& m_State;
};

// True on the thread that holds SinkWriteMutex through a SinkWriteLock: a sink logs or flushes from its own call.
bool ThisThreadHoldsSinkWriteMutex(const Log::LoggerState& state)
{
    return std::this_thread::get_id() == state.SinkWriteMutexHolder.load();
}

// The caller holds SinkWriteMutex through a SinkWriteLock.
void DispatchToSinks(const SinkList& sinks, const LogMessage& message)
{
    for (const auto& sink : sinks)
    {
        if (sink && sink->IsAvailable() && sink->ShouldLog(message.Level))
        {
#if defined(_CPPUNWIND) || defined(__EXCEPTIONS)
            try { sink->Write(message); } catch (...) {}
#else
            sink->Write(message);
#endif
        }
    }
}
} // namespace

Log::LoggerState& Log::GetState()
{
    if (s_RedirectedState)
        return *s_RedirectedState;
    static LoggerState state;
    return state;
}

Log::LoggerState* Log::GetStateForSharing()
{
    return &GetState();
}

void Log::RedirectToSharedState(LoggerState* state)
{
    assert(GetState().Channels.GetCount() == 1 &&
           "a channel registered before RedirectToSharedState holds an index into a table no sink reads");
    s_RedirectedState = state;
}

std::string& Log::GetFormatBuffer()
{
    thread_local std::string buf;
    return buf;
}

void Log::Initialize(const Config& config)
{
    auto& state = GetState();

    // Initialize does not touch the queue: a running drain thread delivers the queued records,
    // and after Shutdown a record whose push raced Shutdown goes to the new drain thread.
    {
        std::lock_guard<std::mutex> lock(state.SinkListMutex);
        state.m_Config = config;

        if (state.Sinks->empty())
        {
            ConsoleSink::Config consoleConfig;
            consoleConfig.MinLevel = config.GlobalMinLevel;
            consoleConfig.IncludeSource = config.EnableSourceLocation;
            consoleConfig.UseStderr = config.ConsoleUseStderr;
            state.Sinks = std::make_shared<SinkList>(SinkList{std::make_shared<ConsoleSink>(consoleConfig)});
        }

        state.Channels.SetGlobalLevel(state.m_Config.GlobalMinLevel);
    }

    // Start drain thread. Threadless wasm cannot: std::thread construction
    // throws, and under -fno-exceptions the throw is an abort the catch below
    // never sees — so don't attempt the spawn. DrainRunning stays false, the
    // state the catch establishes, and every log call routes synchronously.
#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
    SetInitialized(state, true);
#else
    if (!state.DrainRunning.load(std::memory_order_relaxed))
    {
        state.DrainRunning.store(true, std::memory_order_release);
        SetInitialized(state, true);
        try
        {
            // A thread of its own, not a job: Logger sits below the job system, and the pool logs through
            // it. As a job, the drain could not run while the pool stalls.
            state.DrainThread = std::thread(&Log::DrainThreadFunc);
        }
        catch (const std::exception&)
        {
            state.DrainRunning.store(false, std::memory_order_relaxed);
            SetInitialized(state, true);
        }
    }
    else
    {
        SetInitialized(state, true);
    }
#endif
}

void Log::Shutdown()
{
    auto& state = GetState();

    bool wasDraining = false;
    {
        std::lock_guard<std::mutex> qLock(state.QueueMutex);
        wasDraining = state.DrainRunning.exchange(false, std::memory_order_release);
    }
    if (wasDraining)
    {
        state.QueueCV.notify_one();
    }

    if (state.DrainThread.joinable())
    {
        state.DrainThread.join();
    }

    // Dispatch any remaining owned records synchronously
    {
        SinkWriteLock writeLock(state);
        std::lock_guard<std::mutex> qLock(state.QueueMutex);
        if (!state.Queue.empty())
        {
            const std::shared_ptr<const SinkList> sinks = SnapshotSinks(state);
            for (const LogMessage& entry : state.Queue)
            {
                DispatchToSinks(*sinks, entry);
            }
            state.Queue.clear();
        }

        for (auto& p : state.FlushPromises)
        {
            p.set_value();
        }
        state.FlushPromises.clear();
    }

    // Flush and remove the sinks. The write lock waits for a write in flight, and the removed sinks are
    // destroyed before Shutdown returns.
    {
        SinkWriteLock writeLock(state);
        std::shared_ptr<const SinkList> removed;
        {
            std::lock_guard<std::mutex> listLock(state.SinkListMutex);
            removed = std::exchange(state.Sinks, std::make_shared<SinkList>());
        }
        for (const auto& sink : *removed)
        {
            if (sink)
            {
#if defined(_CPPUNWIND) || defined(__EXCEPTIONS)
                try { sink->Flush(); } catch (...) {}
#else
                sink->Flush();
#endif
            }
        }
    }

    SetInitialized(state, false);
    state.Channels.SetGlobalLevel(LogLevel::Off);
}

void Log::AddSink(std::unique_ptr<LogSink> sink)
{
    if (!sink)
        return;

    auto& state = GetState();
    std::lock_guard<std::mutex> lock(state.SinkListMutex);

    auto sinks = std::make_shared<SinkList>(*state.Sinks);
    sinks->push_back(std::move(sink));
    state.Sinks = std::move(sinks);

    state.Channels.SetGlobalLevel(state.m_Config.GlobalMinLevel);
}

void Log::ClearSinks()
{
    // Flush returns with QueueMutex released, and only then are the sink locks taken.
    Flush();

    auto& state = GetState();
    SinkWriteLock writeLock(state);
    std::shared_ptr<const SinkList> removed;
    {
        std::lock_guard<std::mutex> listLock(state.SinkListMutex);
        removed = std::exchange(state.Sinks, std::make_shared<SinkList>());
        state.Channels.SetGlobalLevel(LogLevel::Off);
    }

    for (const auto& sink : *removed)
    {
        if (sink)
        {
#if defined(_CPPUNWIND) || defined(__EXCEPTIONS)
            try { sink->Flush(); } catch (...) {}
#else
            sink->Flush();
#endif
        }
    }
}

void Log::SetLogLevel(LogLevel level)
{
    auto& state = GetState();
    std::lock_guard<std::mutex> lock(state.SinkListMutex);

    state.m_Config.GlobalMinLevel = level;
    state.Channels.SetGlobalLevel(level);
}

LogLevel Log::GetLogLevel()
{
    return GetState().Channels.GetGlobalLevel();
}

// ========================================
// CHANNELS
// ========================================

void Log::SetChannelLevel(std::uint16_t channel, std::optional<LogLevel> level)
{
    GetState().Channels.SetSetting(channel, level);
}

std::optional<LogLevel> Log::GetChannelSetting(std::uint16_t channel)
{
    return GetState().Channels.GetSetting(channel);
}

LogLevel Log::GetChannelLevel(std::uint16_t channel)
{
    return GetState().Channels.GetEffectiveLevel(channel);
}

bool Log::ShouldLog(LogLevel level)
{
    return Enabled(CoreLog(), level);
}

LogLevel Log::GetChannelLevelWithoutSetting(std::uint16_t channel)
{
    return GetState().Channels.GetLevelWithoutSetting(channel);
}

std::uint16_t Log::GetChannelCount()
{
    return GetState().Channels.GetCount();
}

std::string_view Log::GetChannelName(std::uint16_t channel)
{
    return GetState().Channels.GetName(channel);
}

LogChannel RegisterChannel(std::string_view name, LogLevel defaultLevel)
{
    LogChannelTable& table = Log::GetState().Channels;
    const std::uint16_t index = table.Register(name, defaultLevel);
    return LogChannel{table.GetName(index), table.GetDefaultLevel(index), index};
}

bool Enabled(const LogChannel& channel, LogLevel level)
{
    return Log::GetState().Channels.Enabled(channel.Index, level);
}

namespace
{
// The three spellings of the anonymous namespace: clang, GCC and MSVC.
constexpr std::string_view kAnonymousNamespaces[] = {"(anonymous namespace)::", "{anonymous}::",
                                                     "`anonymous-namespace'::"};
constexpr std::string_view kOperatorKeyword = "operator";

bool IsOpeningBracket(char character)
{
    return character == '(' || character == '<' || character == '[';
}

bool IsClosingBracket(char character)
{
    return character == ')' || character == '>' || character == ']';
}

// The '(' that opens the last bracket group at depth 0, which is the parameter list of a signature.
size_t FindParameterList(std::string_view signature)
{
    int depth = 0;
    for (size_t index = signature.size(); index-- > 0;)
    {
        const char character = signature[index];
        if (IsClosingBracket(character))
            ++depth;
        else if (IsOpeningBracket(character) && --depth == 0 && character == '(')
            return index;
    }
    return std::string_view::npos;
}

// The offset of the "operator" keyword that starts the function's own name, or npos.
size_t FindOperatorKeyword(std::string_view head)
{
    const size_t keyword = head.rfind(kOperatorKeyword);
    if (keyword == std::string_view::npos)
        return keyword;
    if (keyword > 0 && head[keyword - 1] != ':' && head[keyword - 1] != ' ')
        return std::string_view::npos;
    return keyword;
}

// The text after the last space outside brackets before `end`: the name without the return type.
std::string_view NameBefore(std::string_view head, size_t end)
{
    int depth = 0;
    for (size_t index = end; index-- > 0;)
    {
        const char character = head[index];
        if (IsClosingBracket(character))
            ++depth;
        else if (IsOpeningBracket(character))
            --depth;
        else if (character == ' ' && depth <= 0)
            return head.substr(index + 1);
    }
    return head;
}

void EraseAnonymousNamespaces(std::string& name)
{
    for (const std::string_view anonymous : kAnonymousNamespaces)
    {
        for (size_t found = name.find(anonymous); found != std::string::npos; found = name.find(anonymous))
            name.erase(found, anonymous.size());
    }
}
} // namespace

std::string QualifiedFunctionName(std::string_view signature)
{
    std::string_view name = signature;
    const size_t parameters = FindParameterList(signature);
    if (parameters != std::string_view::npos)
    {
        std::string_view head = signature.substr(0, parameters);
        while (!head.empty() && head.back() == ' ')
            head.remove_suffix(1);
        const size_t keyword = FindOperatorKeyword(head);
        // MSVC writes "operator ()" with no parameter list: the brackets are the operator's name.
        const bool operatorCallName =
            keyword != std::string_view::npos && keyword + kOperatorKeyword.size() == head.size();
        if (!operatorCallName)
            name = NameBefore(head, keyword != std::string_view::npos ? keyword : head.size());
    }
    std::string result(name);
    EraseAnonymousNamespaces(result);
    return result;
}

// ========================================
// OWNED RECORD CAPTURE
// ========================================

LogMessage Log::MakeOwnedRecord(LogLevel level)
{
    LogMessage record;
    record.Level = level;
    record.Timestamp = std::chrono::system_clock::now();
    record.SetThreadId(GetCachedThreadId());
    MaybeAttachBacktrace(record);
    return record;
}

namespace
{
// A bad format string or a throwing formatter must still produce a record: the
// failure text replaces the message rather than escaping to the caller.
void FormatRecordMessage(LogMessage& record, std::string_view format, std::format_args args)
{
#if defined(_CPPUNWIND) || defined(__EXCEPTIONS)
    try { record.Message = std::vformat(format, args); }
    catch (const std::exception& e) { record.Message = std::string("[FORMAT ERROR: ") + e.what() + "]"; }
    catch (...) { record.Message = "[FORMAT ERROR]"; }
#else
    record.Message = std::vformat(format, args);
#endif
}
} // namespace

void Log::EnqueueFormatted(LogLevel level, std::string_view format, std::format_args args)
{
    LogMessage record = MakeOwnedRecord(level);
    FormatRecordMessage(record, format, args);
    PushEntry(std::move(record));
}

// Maximum stack frames captured for Error/Critical logs. Trade-off:
//   - Capture cost is per-frame Sym{From,LineFromAddr64} PDB lookups on the
//     caller's thread (~us each on Windows / dbghelp).
//   - Memory cost is ~300-1000 B per frame in the LogMessage backtrace
//     shared_ptr, held by LogView for its retention window.
// 12 frames is enough to identify the root cause in nearly all real bugs
// (caller -> 2-3 framework layers -> main loop is fully visible) while
// halving memory + capture cost vs the original 24.
static constexpr int kBacktraceMaxFrames = 12;

/* Armed by crash/terminate handlers. backtrace_symbols walks dyld's image
   tables, and during process teardown or from a terminate handler those
   tables can be mid-destruction — symbolizing there converts the report of
   a crash into a second crash (observed: SIGILL in dyld findClosestSymbol
   under Logger::CaptureBacktrace from TerminateHandler). */
static std::atomic<bool> s_SuppressBacktraces{false};

void Log::SuppressBacktraceCapture()
{
    s_SuppressBacktraces.store(true, std::memory_order_relaxed);
}

void Log::MaybeAttachBacktrace(LogMessage& msg)
{
    if (msg.Level < LogLevel::Error)
        return;
    if (s_SuppressBacktraces.load(std::memory_order_relaxed))
        return;
    auto frames = std::make_shared<const std::vector<BacktraceFrame>>(CaptureBacktrace(kBacktraceMaxFrames, 2));
    if (!frames->empty())
        msg.Backtrace = std::move(frames);
}

void Log::EnqueueString(LogLevel level, std::string_view message)
{
    LogMessage record = MakeOwnedRecord(level);
    record.Message.assign(message.data(), message.size());
    PushEntry(std::move(record));
}

void Log::CriticalImpl(std::string_view message)
{
    auto& state = GetState();
    if (!state.Initialized.load(std::memory_order_acquire) && WriteFallbackLine(state, LogLevel::Critical, message))
        return;

    LogMessage msg(LogLevel::Critical, std::string(message.data(), message.size()));
    msg.SetThreadId(GetCachedThreadId());
    MaybeAttachBacktrace(msg);
    DispatchCritical(msg);
}

void Log::DispatchCritical(const LogMessage& msg)
{
    auto& state = GetState();
    if (!state.Initialized.load(std::memory_order_acquire) && WriteFallbackLine(state, LogLevel::Critical, msg.Message))
        return;

    // A sink logs from its own Write or Flush, and this thread holds SinkWriteMutex. Write at once.
    if (ThisThreadHoldsSinkWriteMutex(state))
    {
        DispatchToSinks(*SnapshotSinks(state), msg);
        return;
    }

    // The records queued before this one are written first, so the records of one thread keep their order.
    SinkWriteLock writeLock(state);
    std::vector<LogMessage> queued;
    bool flushRequested = false;
    {
        std::lock_guard<std::mutex> queueLock(state.QueueMutex);
        queued.swap(state.Queue);
        // The drain thread flushes the sinks after these writes, as it flushes the records it writes itself.
        flushRequested = state.DrainRunning.load(std::memory_order_acquire);
        if (flushRequested)
            state.FlushPromises.emplace_back();
    }
    if (flushRequested)
        state.QueueCV.notify_one();
    const std::shared_ptr<const SinkList> sinks = SnapshotSinks(state);
    for (const LogMessage& entry : queued)
    {
        DispatchToSinks(*sinks, entry);
    }
    DispatchToSinks(*sinks, msg);
}

void Enqueue(const LogChannel& channel, LogLevel level, const char* file, int line, const char* function,
             std::string_view format, std::format_args args)
{
    LogMessage record = Log::MakeOwnedRecord(level);
    record.Channel = channel.Index;
    // The call site's literals are alive during the call, so a plain copy is safe here.
    record.SourceFile = file;
    record.SourceLine = line;
    record.Function = QualifiedFunctionName(function);
    FormatRecordMessage(record, format, args);
    if (level >= LogLevel::Critical)
    {
        Log::DispatchCritical(record);
        return;
    }
    Log::PushEntry(std::move(record));
}

// ========================================
// ASYNC QUEUE
// ========================================

void Log::PushEntry(LogMessage&& entry)
{
    auto& state = GetState();

    // Fallback while the logger is not initialized
    if (!state.Initialized.load(std::memory_order_acquire) && WriteFallbackLine(state, entry.Level, entry.Message))
        return;

    // Async path
    if (state.DrainRunning.load(std::memory_order_acquire))
    {
        {
            std::lock_guard<std::mutex> lock(state.QueueMutex);
            state.Queue.push_back(std::move(entry));
        }
        if (state.DrainThreadWaiting.load(std::memory_order_relaxed))
        {
            state.QueueCV.notify_one();
        }
        return;
    }

    // Synchronous path (drain thread not running). A sink logs from its own Write or Flush, and this thread holds
    // SinkWriteMutex: drop the record. Writing it would lock the mutex again or recurse through a sink that logs on
    // every record.
    if (ThisThreadHoldsSinkWriteMutex(state))
    {
        return;
    }

    SinkWriteLock writeLock(state);
    const std::shared_ptr<const SinkList> sinks = SnapshotSinks(state);
    DispatchToSinks(*sinks, entry);
}

void Log::DrainThreadFunc()
{
#if defined(_WIN32) || defined(_WIN64)
    SetThreadDescription(GetCurrentThread(), L"Logger Drain");
#elif defined(__APPLE__)
    pthread_setname_np("Logger Drain");
#elif defined(__linux__)
    pthread_setname_np(pthread_self(), "Logger Drain");
#endif

    auto& state = GetState();

    std::vector<LogMessage> localBatch;
    std::vector<std::promise<void>> localPromises;
    // True while dispatched output may still sit unflushed in sink buffers; the
    // deadline is armed when sinks FIRST become dirty (not per batch), so a
    // sustained trickle of entries cannot postpone the flush indefinitely.
    bool sinksDirty = false;
    std::chrono::steady_clock::time_point flushDeadline{};

    while (true)
    {
        bool flushDue = false;
        {
            std::unique_lock<std::mutex> lock(state.QueueMutex);
            state.DrainThreadWaiting.store(true, std::memory_order_relaxed);
            const auto wakePredicate = [&state]()
            {
                return !state.Queue.empty()
                    || !state.FlushPromises.empty()
                    || !state.DrainRunning.load(std::memory_order_relaxed);
            };
            if (sinksDirty)
            {
                // Bounded-latency wait: dispatched-but-unflushed output must
                // become visible by the deadline even if no new work arrives
                // (trailing lines of a burst would otherwise sit in the sinks'
                // stream buffers until later traffic happens to fill them).
                if (!state.QueueCV.wait_until(lock, flushDeadline, wakePredicate))
                    flushDue = true;
            }
            else
            {
                state.QueueCV.wait(lock, wakePredicate);
            }
            state.DrainThreadWaiting.store(false, std::memory_order_relaxed);
        }

        // The batch is taken and written under one SinkWriteMutex hold, so no Critical record comes between.
        {
            SinkWriteLock writeLock(state);
            {
                std::lock_guard<std::mutex> lock(state.QueueMutex);
                localBatch.swap(state.Queue);
                localPromises.swap(state.FlushPromises);
            }
            if (!localBatch.empty())
            {
                const std::shared_ptr<const SinkList> sinks = SnapshotSinks(state);
                for (const LogMessage& entry : localBatch)
                {
                    DispatchToSinks(*sinks, entry);
                }
                localBatch.clear();
                if (!sinksDirty)
                {
                    sinksDirty = true;
                    flushDeadline = std::chrono::steady_clock::now() + kMaxUnflushedSinkLatency;
                }
            }
        }
        if (sinksDirty && std::chrono::steady_clock::now() >= flushDeadline)
        {
            flushDue = true;
        }

        if (!localPromises.empty() || flushDue)
        {
            {
                SinkWriteLock writeLock(state);
                const std::shared_ptr<const SinkList> sinks = SnapshotSinks(state);
                for (const auto& sink : *sinks)
                {
                    if (sink && sink->IsAvailable())
                    {
#if defined(_CPPUNWIND) || defined(__EXCEPTIONS)
                        try { sink->Flush(); } catch (...) {}
#else
                        sink->Flush();
#endif
                    }
                }
            }
            for (auto& p : localPromises)
            {
                p.set_value();
            }
            localPromises.clear();
            sinksDirty = false;
        }

        if (!state.DrainRunning.load(std::memory_order_acquire))
        {
            {
                SinkWriteLock writeLock(state);
                {
                    std::lock_guard<std::mutex> lock(state.QueueMutex);
                    localBatch.swap(state.Queue);
                    localPromises.swap(state.FlushPromises);
                }
                const std::shared_ptr<const SinkList> sinks = SnapshotSinks(state);
                for (const LogMessage& entry : localBatch)
                {
                    DispatchToSinks(*sinks, entry);
                }
                localBatch.clear();
            }

            if (!localPromises.empty())
            {
                {
                    SinkWriteLock writeLock(state);
                    const std::shared_ptr<const SinkList> sinks = SnapshotSinks(state);
                    for (const auto& sink : *sinks)
                    {
                        if (sink && sink->IsAvailable())
                        {
#if defined(_CPPUNWIND) || defined(__EXCEPTIONS)
                            try { sink->Flush(); } catch (...) {}
#else
                            sink->Flush();
#endif
                        }
                    }
                }
                for (auto& p : localPromises)
                {
                    p.set_value();
                }
                localPromises.clear();
            }
            break;
        }
    }
}

void Log::Flush()
{
    auto& state = GetState();

    if (!state.Initialized.load(std::memory_order_acquire))
    {
        return;
    }

    // A sink flushes from its own Write or Flush, and this thread holds SinkWriteMutex. A wait for the drain thread
    // or for the mutex would wait for this thread, so return.
    if (ThisThreadHoldsSinkWriteMutex(state))
    {
        return;
    }

    if (!state.DrainRunning.load(std::memory_order_acquire))
    {
        SinkWriteLock writeLock(state);
        const std::shared_ptr<const SinkList> sinks = SnapshotSinks(state);
        for (const auto& sink : *sinks)
        {
            if (sink && sink->IsAvailable())
            {
#if defined(_CPPUNWIND) || defined(__EXCEPTIONS)
                try { sink->Flush(); } catch (...) {}
#else
                sink->Flush();
#endif
            }
        }
        return;
    }

    std::future<void> fut;
    {
        std::lock_guard<std::mutex> lock(state.QueueMutex);
        if (!state.DrainRunning.load(std::memory_order_acquire))
        {
            return;
        }
        state.FlushPromises.emplace_back();
        fut = state.FlushPromises.back().get_future();
    }
    state.QueueCV.notify_one();
    fut.wait();
}

bool Log::FlushForCrash(std::chrono::milliseconds timeout)
{
    auto& state = GetState();

    // Shutdown flushes and clears the sinks before clearing this, so an
    // uninitialized logger has nothing buffered to lose.
    if (!state.Initialized.load(std::memory_order_acquire))
    {
        return true;
    }

    // This thread holds SinkWriteMutex (it died inside a sink), or it is the drain thread, which would wait for its
    // own acknowledgement. Nothing can be flushed, so report false: the tail is at risk.
    if (ThisThreadHoldsSinkWriteMutex(state) || std::this_thread::get_id() == state.DrainThread.get_id())
    {
        return false;
    }

    // Flushing the sinks directly would mean taking SinkWriteMutex, and that is the
    // one thing a death path must not do: the crashing thread may be the thread
    // holding it (it is non-recursive, so even try_lock is undefined from the
    // owner). So the entire operation is "ask the drain thread, bounded" — with
    // no drain thread there is nobody left to ask.
    if (!state.DrainRunning.load(std::memory_order_acquire))
    {
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;

    std::future<void> fut;
    if (TryLockUntil(state.QueueMutex, deadline))
    {
        std::unique_lock<std::mutex> qLock(state.QueueMutex, std::adopt_lock);
        if (!state.DrainRunning.load(std::memory_order_acquire))
        {
            return false;
        }
        state.FlushPromises.emplace_back();
        fut = state.FlushPromises.back().get_future();
    }

    if (!fut.valid())
    {
        return false;
    }

    state.QueueCV.notify_one();
    return fut.wait_until(deadline) == std::future_status::ready;
}

const char* Log::GetCachedThreadId()
{
    thread_local char buffer[16] = {};
    thread_local bool initialized = false;
    if (!initialized)
    {
#if defined(_WIN32) || defined(_WIN64)
        std::snprintf(buffer, sizeof(buffer), "%lu", static_cast<unsigned long>(GetCurrentThreadId()));
#else
        std::snprintf(buffer, sizeof(buffer), "%lu", static_cast<unsigned long>(reinterpret_cast<uintptr_t>(pthread_self())));
#endif
        initialized = true;
    }
    return buffer;
}

size_t Log::GetSinkCount()
{
    auto& state = GetState();
    std::lock_guard<std::mutex> lock(state.SinkListMutex);
    return state.Sinks->size();
}

} // namespace Logger
