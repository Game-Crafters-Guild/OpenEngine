#pragma once

// The Logger module's private declarations. Its tests include them; nothing outside the module does.

#include "LogChannelTable.h"
#include "Logger/Logger.h"
#include "Logger/LogSink.h"

#include <atomic>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace Logger
{

// One logger: the sinks, the channel levels and the queue the drain thread empties. Tests hold its
// SinkWriteMutex to keep the drain thread from dispatching.
struct Log::LoggerState
{
    using SinkList = std::vector<std::shared_ptr<LogSink>>;

    Config m_Config;
    /// Never null. Initialize, AddSink, ClearSinks and Shutdown replace the list; a writer's copy of the pointer
    /// keeps its list alive.
    std::shared_ptr<const SinkList> Sinks = std::make_shared<SinkList>();
    /// Guards Sinks and m_Config only. It is held to copy or replace the list, never across a call into a sink.
    std::mutex SinkListMutex;
    /// Lets one writer at a time call Write or Flush on the sinks. QueueMutex and SinkListMutex nest inside it.
    /// Records leave Queue only under this lock and are written before it is released, so a Critical writer that
    /// writes Queue first keeps the order of one thread's records.
    std::mutex SinkWriteMutex;
    /// The thread that holds SinkWriteMutex through the logger's own lock, or none. A sink that logs or flushes from
    /// its Write or Flush runs on this thread, and the logger does not lock SinkWriteMutex again for it.
    std::atomic<std::thread::id> SinkWriteMutexHolder{};
    /// Lets one thread at a time write its line to std::cout while Initialized is false; Initialized changes only
    /// under this lock. No other lock is taken while a thread holds it.
    std::mutex FallbackMutex;
    std::atomic<bool> Initialized{false};
    /// The global level and every channel's level; the global level is Off until Initialize.
    LogChannelTable Channels;

    // Async drain infrastructure
    std::vector<LogMessage> Queue;
    std::mutex QueueMutex;
    std::condition_variable QueueCV;
    std::thread DrainThread;
    std::atomic<bool> DrainRunning{false};
    std::atomic<bool> DrainThreadWaiting{false};
    std::vector<std::promise<void>> FlushPromises;

    ~LoggerState()
    {
        if (DrainThread.joinable())
        {
            DrainRunning.store(false, std::memory_order_release);
            QueueCV.notify_one();
            DrainThread.join();
        }
    }
};

/// Cuts the compiler's function text to the qualified name a record keeps: "Ns::Class::Name". The input is
/// MSVC's __FUNCTION__ or the __PRETTY_FUNCTION__ signature of clang and GCC. The anonymous namespace is dropped
/// on every compiler, so "(anonymous namespace)::Helper(int)" gives "Helper".
std::string QualifiedFunctionName(std::string_view signature);

} // namespace Logger
