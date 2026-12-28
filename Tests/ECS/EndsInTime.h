#pragma once

#include <chrono>
#include <future>
#include <thread>
#include <utility>

namespace GameEngine::ECS
{

/// Runs `write` on a worker thread. False when it did not end in ten seconds: the worker then holds the World's lock for
/// good, so the caller must not destroy that World.
template <class Write>
bool EndsInTime(Write write)
{
    std::packaged_task<void()> task(std::move(write));
    std::future<void> done = task.get_future();
    std::thread worker(std::move(task));
    if (done.wait_for(std::chrono::seconds(10)) != std::future_status::ready)
    {
        worker.detach();
        return false;
    }
    worker.join();
    return true;
}

} // namespace GameEngine::ECS
