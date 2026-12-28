#pragma once

// Test support for the file-watching service: proving a watcher is live, and observing
// what it delivered.
//
// Watching starts asynchronously in a way a test has to account for.
// FileWatcher::StartWatching starts the watch thread and returns. That thread then opens the
// platform's change source (an FSEvents stream on macOS, a directory handle on Windows) and takes
// the first snapshot. A file written before then can be part of that snapshot, and then it is
// never reported. So a test that arms the watcher and
// immediately saves can see no watcher event at all — and a test that only counts change
// drives then passes because nothing was watching, which is the worst outcome: a green
// run that proves nothing.
//
// WaitUntilWatchingIsArmed closes the window by demonstration rather than by sleeping,
// and FileEventWitness is the positive control: assert it saw the write before drawing a
// conclusion from what the pipeline did with it.

#include "Assets/FileWatchingService.h"
#include "HangGuard.h"
#include "Types/PathUtils.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>

namespace TestUtils
{

/// Counts change events dispatched for one path or any path under it, for the life of the object
/// (a directory change may arrive as per-file events). Safe to construct before watching starts;
/// subscriptions run highest priority first, so a lower priority sees an event after subscribers handle it.
class FileEventWitness
{
  public:
    FileEventWitness(const std::filesystem::path& directory, const std::filesystem::path& path, int priority = 0)
        : m_Path(GameEngine::FoldPathCaseForCompare(GameEngine::NormalizeDirectory(path)))
    {
        GameEngine::FilePattern pattern(directory, ".*", {}, /*recursive=*/true);
        m_Subscription.emplace(GameEngine::FileWatchingService::GetInstance().Subscribe(
            pattern,
            [this](const GameEngine::FileChangeEvent& event)
            {
                if (Matches(event.Path))
                    m_Count.fetch_add(1, std::memory_order_release);
            },
            priority));
    }

    FileEventWitness(const FileEventWitness&) = delete;
    FileEventWitness& operator=(const FileEventWitness&) = delete;

    int Count() const { return m_Count.load(std::memory_order_acquire); }

  private:
    bool Matches(const std::filesystem::path& eventPath) const
    {
        const std::filesystem::path normalized =
            GameEngine::FoldPathCaseForCompare(GameEngine::NormalizeDirectory(eventPath));
        return normalized == m_Path || !GameEngine::RelativePathUnderRoot(normalized, m_Path).empty();
    }

    std::filesystem::path m_Path;
    std::optional<GameEngine::FileWatchSubscription> m_Subscription;
    std::atomic<int> m_Count{0};
};

/// Block until the watcher covering @p directory is demonstrably delivering events, by
/// rewriting a sentinel until one of its own events comes back. Call after
/// FileWatchingService::StartWatching(). The sentinel is removed before returning, so it
/// is not one of the paths a test then makes claims about.
///
/// The sentinel is rewritten rather than written once: a write lost to the arming window
/// has nothing to re-trigger it, so a single write plus a wait would decide by luck.
/// False means the watcher never delivered anything, which no amount of waiting in the
/// test body will fix.
inline bool WaitUntilWatchingIsArmed(const std::filesystem::path& directory,
                                     std::chrono::milliseconds timeout = GameEngine::Tests::kHangGuard)
{
    // Not ".tmp": FileWatcher::ShouldWatchFile drops that extension, so a .tmp sentinel
    // could never come back and this would always report a dead watcher.
    const std::filesystem::path sentinel = directory / "watcher_arm_sentinel.bin";
    FileEventWitness witness(directory, sentinel);

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    bool armed = false;
    while (!armed && std::chrono::steady_clock::now() < deadline)
    {
        {
            std::ofstream out(sentinel, std::ios::binary | std::ios::trunc);
            out << "arming";
        }

        const auto attemptDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        while (!armed && std::chrono::steady_clock::now() < attemptDeadline)
        {
            armed = witness.Count() > 0;
            if (!armed)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    std::error_code ec;
    std::filesystem::remove(sentinel, ec);
    return armed;
}

} // namespace TestUtils
