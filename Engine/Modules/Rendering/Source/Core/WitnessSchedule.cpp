#include "Rendering/Core/WitnessSchedule.h"

#include <atomic>

namespace GameEngine::Rendering
{

uint64_t WitnessSchedule::NextSeed()
{
    static std::atomic<uint64_t> seeds{0};
    return seeds.fetch_add(1, std::memory_order_relaxed);
}

} // namespace GameEngine::Rendering
