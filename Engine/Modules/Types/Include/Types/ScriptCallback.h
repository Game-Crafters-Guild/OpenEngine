#pragma once

// The pieces of a script API function that a module's facade shares: the handler of an event (ScriptCallback)
// and the span fill of a function that returns a list (ScriptResultScratch, WriteScriptResults).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace GameEngine
{

/// The id of an event subscription a script API hands out; 0 is none.
using SubscriptionId = std::uint64_t;

/**
 * @brief The handler a script hands an event of a script API (`SubscribeContactBegin`): two C function
 * pointers and a user word, so it crosses the C boundary as it is.
 *
 * `Invoke` runs once per event, on the event's delivery thread, with the payload and `User`. `Ended` runs
 * once, with `User`, when the subscription ends for any reason (an unsubscribe, the system shutting
 * down); after it neither pointer runs again, so the owner of `User` may release it. `Ended` may be null.
 */
template <class Payload>
struct ScriptCallback
{
    void (*Invoke)(const Payload* payload, void* user) = nullptr;
    void (*Ended)(void* user) = nullptr;
    void* User = nullptr;
};

/// The list a script function fills before WriteScriptResults copies it out: one per thread and type, and kept,
/// so a call allocates only when it finds more results than any call before it on that thread.
template <class Result>
std::vector<Result>& ScriptResultScratch()
{
    thread_local std::vector<Result> s_Results;
    return s_Results;
}

/// Copies the results that fit into `out`, each made a script record by `convert`, and returns the number of
/// results there are, clamped to std::int32_t: the return value of a script function that fills a span.
template <class Result, class Record, class Convert>
std::int32_t WriteScriptResults(const std::vector<Result>& results, std::span<Record> out, Convert convert)
{
    const std::size_t written = std::min(results.size(), out.size());
    for (std::size_t index = 0; index < written; ++index)
        out[index] = convert(results[index]);
    return static_cast<std::int32_t>(std::min<std::size_t>(results.size(), std::numeric_limits<std::int32_t>::max()));
}

} // namespace GameEngine
