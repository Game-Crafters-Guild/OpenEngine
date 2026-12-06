#pragma once

#include "AssetCore/AssetTypes.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <atomic>
#include <chrono>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace GameEngine::Testing
{

// The release every held decode waits for, how many decodes reached it and the job lane each ran in.
class ImportGate
{
  public:
    ImportGate() : m_Gate(m_Release.get_future().share()) {}

    void Hold(AssetType type = AssetType::Unknown)
    {
        RecordDecodeLane(type);
        m_Entered.fetch_add(1, std::memory_order_release);
        m_Gate.wait();
    }

    // The job lane of each held decode of `type`, in the order they reached the gate.
    std::vector<std::string> DecodeLanes(AssetType type) const
    {
        std::lock_guard<std::mutex> lock(m_LanesMutex);
        std::vector<std::string> lanes;
        for (const auto& [decodedType, lane] : m_DecodeLanes)
            if (decodedType == type)
                lanes.push_back(lane);
        return lanes;
    }

    void Release()
    {
        if (!m_Released.exchange(true))
            m_Release.set_value();
    }

    bool IsReleased() const { return m_Released.load(std::memory_order_acquire); }
    int Entered() const { return m_Entered.load(std::memory_order_acquire); }

    // True once `count` decodes have reached the gate, within two seconds.
    bool WaitForEntered(int count) const
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (Entered() < count && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        return Entered() >= count;
    }

    // Releases the gate after `timeout` unless the test did first.
    bool WaitForRelease(std::chrono::seconds timeout) const
    {
        return m_Gate.wait_for(timeout) == std::future_status::ready;
    }

  private:
    void RecordDecodeLane(AssetType type)
    {
        const char* lane = JobSystem::WorkStealingThreadPool::GetCurrentJobForTests();
        std::lock_guard<std::mutex> lock(m_LanesMutex);
        m_DecodeLanes.emplace_back(type, lane ? lane : "no job");
    }

    mutable std::mutex m_LanesMutex;
    std::vector<std::pair<AssetType, std::string>> m_DecodeLanes;
    std::promise<void> m_Release;
    std::shared_future<void> m_Gate;
    std::atomic<bool> m_Released{false};
    std::atomic<int> m_Entered{0};
};

} // namespace GameEngine::Testing
