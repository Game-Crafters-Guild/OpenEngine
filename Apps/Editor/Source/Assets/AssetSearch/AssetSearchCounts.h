#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace GameEngine
{

// The status counts of an asset provider's newest search. Each search and each cancel starts a
// generation; a job of an older generation adds nothing and delivers nothing.
class AssetSearchCounts
{
public:
    struct Counts
    {
        size_t Listed = 0;
        size_t HiddenMatches = 0;
    };

    // Starts a generation with no counts and returns it.
    uint64_t Restart();
    // True while `generation` is the newest search. It takes no lock: a job asks once per record.
    bool IsCurrent(uint64_t generation) const;
    // Adds `counts` when `generation` is still the newest search; returns whether it is.
    bool Add(uint64_t generation, const Counts& counts);
    Counts Read();

private:
    std::mutex m_Mutex;
    // Written under m_Mutex; IsCurrent reads it without the lock.
    std::atomic<uint64_t> m_Generation{0};
    Counts m_Counts;
};

} // namespace GameEngine
