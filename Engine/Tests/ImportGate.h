#pragma once

#include "AssetCore/AssetTypes.h"
#include "HangGuard.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <mutex>
#include <string>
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

    // The type of each held decode, in the order they reached the gate.
    std::vector<AssetType> DecodeOrder() const
    {
        std::lock_guard<std::mutex> lock(m_LanesMutex);
        std::vector<AssetType> order;
        for (const auto& [decodedType, lane] : m_DecodeLanes)
            order.push_back(decodedType);
        return order;
    }

    void Release()
    {
        if (!m_Released.exchange(true))
            m_Release.set_value();
    }

    bool IsReleased() const { return m_Released.load(std::memory_order_acquire); }
    int Entered() const { return m_Entered.load(std::memory_order_acquire); }

    // True once `count` decodes have reached the gate.
    testing::AssertionResult WaitForEntered(int count) const
    {
        return Tests::HoldsBeforeHangGuard([this, count] { return Entered() >= count; });
    }

    // Opens the gate when the test did not open it within the hang guard, so that a step that waits for a held decode
    // ends, and the test then sees the gate open. Runs on a thread of its own.
    void OpenAfterHangGuard()
    {
        if (m_Gate.wait_for(Tests::kHangGuard) != std::future_status::ready)
            Release();
    }

    // Waits for the release for at most `timeout`. True when the gate is open.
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
