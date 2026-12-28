#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <string>

namespace GameEngine
{

class VCSStatusPollHost;

// A VCS provider's status poll, as jobs that a VCSStatusPollHost submits: one at Start, then one
// per interval and one at the next tick after a Wake. Wakes in the cooldown after a woken poll
// collapse into one poll. A poll that throws is logged, and the next poll runs as scheduled.
class VCSStatusPoller
{
public:
    using PollFunction = std::function<void()>;

    static constexpr int kDefaultIntervalSeconds = 10;

    VCSStatusPoller() = default;
    ~VCSStatusPoller();
    VCSStatusPoller(const VCSStatusPoller&) = delete;
    VCSStatusPoller& operator=(const VCSStatusPoller&) = delete;

    // Starts polling on host, stopping first when started. name prefixes
    // poll-failure logs. host must outlive the poller or stop it first.
    void Start(VCSStatusPollHost& host, std::string name, PollFunction poll);
    // Stops polling: a queued poll never runs, and a running poll ends before
    // Stop returns. Safe when it is not started.
    void Stop();
    // Requests a poll at the next tick instead of at the next interval. Safe
    // from any thread; ignored while stopped.
    void Wake();
    // True from Stop until the next Start. A poll in progress reads it to
    // abandon long work early.
    bool IsStopping() const { return m_Stopping.load(); }

    // Seconds between polls; a non-positive value restores the default. Takes
    // effect from the next tick.
    void SetIntervalSeconds(int seconds);
    int GetIntervalSeconds() const { return m_IntervalSeconds.load(); }

private:
    friend class VCSStatusPollHost;
    using TimePoint = std::chrono::steady_clock::time_point;
    enum class DuePoll
    {
        None,
        Interval,
        Wake,
    };

    // Which poll is due at now; consumes the pending wake when it returns Wake.
    DuePoll TakeDuePoll(TimePoint now);
    // The job body: runs the poll and records when it ended.
    void RunPoll(DuePoll due);
    void PollOnce();

    VCSStatusPollHost* m_Host = nullptr; // set from Start to Stop; no other Start or Stop of this poller runs at the same time
    std::string m_Name;
    PollFunction m_Poll;
    std::atomic<bool> m_Stopping{false};
    std::atomic<bool> m_WakeRequested{false};
    std::atomic<int> m_IntervalSeconds{kDefaultIntervalSeconds};
    std::atomic<TimePoint> m_LastPollEnd{};
    std::atomic<TimePoint> m_LastWakePollEnd{};
};

} // namespace GameEngine
