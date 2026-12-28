#include "VCSIntegration/VCSStatusPoller.h"

#include "ScopedActivePollStopFlag.h"
#include "VCSIntegration/VCSStatusPollHost.h"

#include "Logger/Logger.h"

#include <exception>
#include <utility>

namespace GameEngine
{
namespace
{
// Cooldown after a wake-driven poll. Wakes that arrive during it are absorbed
// into one poll right after it instead of each running its own VCS status.
// Leading edge: the first wake in a burst still polls at the next tick.
constexpr std::chrono::milliseconds kWakeCooldown{500};

thread_local const std::atomic<bool>* s_ActivePollStopFlag = nullptr;
} // namespace

ScopedActivePollStopFlag::ScopedActivePollStopFlag(const std::atomic<bool>& stopFlag) noexcept
    : m_Previous(std::exchange(s_ActivePollStopFlag, &stopFlag))
{
}

ScopedActivePollStopFlag::~ScopedActivePollStopFlag() noexcept
{
    s_ActivePollStopFlag = m_Previous;
}

const std::atomic<bool>* ScopedActivePollStopFlag::Current() noexcept
{
    return s_ActivePollStopFlag;
}

VCSStatusPoller::~VCSStatusPoller()
{
    Stop();
}

void VCSStatusPoller::Start(VCSStatusPollHost& host, std::string name, PollFunction poll)
{
    Stop();
    m_Name = std::move(name);
    m_Poll = std::move(poll);
    m_WakeRequested = false;
    m_LastPollEnd = TimePoint{};
    m_LastWakePollEnd = TimePoint{};
    m_Stopping = false;
    m_Host = &host;
    host.AddAndPoll(*this);
}

void VCSStatusPoller::Stop()
{
    m_Stopping = true;
    m_WakeRequested = false;
    if (VCSStatusPollHost* host = std::exchange(m_Host, nullptr))
        host->Remove(*this);
}

void VCSStatusPoller::Wake()
{
    if (!m_Stopping)
        m_WakeRequested = true;
}

void VCSStatusPoller::SetIntervalSeconds(int seconds)
{
    m_IntervalSeconds = seconds > 0 ? seconds : kDefaultIntervalSeconds;
}

VCSStatusPoller::DuePoll VCSStatusPoller::TakeDuePoll(TimePoint now)
{
    // The exchange keeps a Wake that lands after it for the next poll.
    if (now >= m_LastWakePollEnd.load() + kWakeCooldown && m_WakeRequested.exchange(false))
        return DuePoll::Wake;
    if (now >= m_LastPollEnd.load() + std::chrono::seconds(m_IntervalSeconds.load()))
        return DuePoll::Interval;
    return DuePoll::None;
}

void VCSStatusPoller::RunPoll(DuePoll due)
{
    PollOnce();
    const TimePoint end = std::chrono::steady_clock::now();
    m_LastPollEnd = end;
    if (due == DuePoll::Wake)
        m_LastWakePollEnd = end;
}

void VCSStatusPoller::PollOnce()
{
    const ScopedActivePollStopFlag activeStopFlag(m_Stopping);
    try
    {
        m_Poll();
    }
    catch (const std::exception& e)
    {
        Logger::Log::Warning("{}: status poll failed: {}", m_Name, e.what());
    }
    catch (...)
    {
        Logger::Log::Warning("{}: status poll failed with an unknown error", m_Name);
    }
}

} // namespace GameEngine
