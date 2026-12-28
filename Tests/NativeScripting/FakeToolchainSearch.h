#pragma once

// Stands in for the search of the build toolchain (vswhere and vcvars, real processes whose time depends on the load
// of the PC) of each MsvcToolchain that warms while it lives. The search ends when the test says so, not after a time.

#include "NativeScripting/MsvcToolchain.h"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace GameEngine::NativeScripting::Testing
{

class FakeToolchainSearch
{
public:
    // A toolchain whose programs exist on no disk: for builds that start no real process.
    static ToolchainSearchResult Found() { return {.NinjaExe = "fake/ninja", .EnvBatch = "fake/msvc_env.bat"}; }

    enum class Start
    {
        Finished, // a search ends at once
        Held,     // a search runs until Finish or a cancel
        Throws,   // a search throws the Failure of the result
    };

    explicit FakeToolchainSearch(ToolchainSearchResult result = Found(), Start start = Start::Finished)
        : m_Result(std::move(result)), m_Finished(start == Start::Finished), m_Throws(start == Start::Throws)
    {
        MsvcToolchain::SetSearchForTests([this](const std::function<bool()>& isCanceled) { return Search(isCanceled); });
    }
    // Declare it before the pool and the toolchain or manager: a search can still run in it.
    ~FakeToolchainSearch() { MsvcToolchain::SetSearchForTests({}); }
    FakeToolchainSearch(const FakeToolchainSearch&) = delete;
    FakeToolchainSearch& operator=(const FakeToolchainSearch&) = delete;

    void Finish()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Finished = true;
        m_Changed.notify_all();
    }

    // True once a search runs; false when none started in `timeout`.
    bool WaitUntilStarted(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(m_Mutex);
        return m_Changed.wait_for(lock, timeout, [this] { return m_Started; });
    }

private:
    ToolchainSearchResult Search(const std::function<bool()>& isCanceled)
    {
        std::unique_lock<std::mutex> lock(m_Mutex);
        m_Started = true;
        m_Changed.notify_all();
        if (m_Throws)
            throw std::runtime_error(m_Result.Failure);
        while (!m_Finished && !isCanceled())
            m_Changed.wait_for(lock, std::chrono::milliseconds(5)); // a cancel does not notify
        return m_Finished && !isCanceled() ? m_Result : ToolchainSearchResult{};
    }

    ToolchainSearchResult m_Result;
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    bool m_Started = false;
    bool m_Finished = false;
    const bool m_Throws;
};

} // namespace GameEngine::NativeScripting::Testing
