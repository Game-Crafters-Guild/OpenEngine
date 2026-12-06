#pragma once

#include "Rendering/Core/Device.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string_view>
#include <vector>

#include <vulkan/vulkan.h>

namespace GameEngine
{
namespace Rendering
{

// One validation-layer message, normalized by the debug callback before recording.
struct ValidationMessageInfo
{
    bool IsError = false;
    std::string_view Vuid;    // pMessageIdName; empty when the layer gave none
    std::string_view Message; // full layer text
    std::string_view Objects; // formatted involved-object debug names
    std::string_view Labels;  // formatted command-buffer label stack
    bool Suppressed = false;  // matched kVuidSuppressions
};

struct ValidationRecordOutcome
{
    bool FirstOccurrence = false;
    bool Overflowed = false; // arrived after the distinct-VUID cap filled (counted, not detailed)
    uint64_t Count = 0;      // per-VUID count after this record; overflow ordinal when Overflowed
};

// After the full first occurrence, a repeating VUID logs one line each time its count
// reaches a power of this base: 10, 100, 1,000 and on. N repeats cost about log10(N) lines.
inline constexpr uint64_t kValidationLogRepeatBase = 10;

// Thins the log for a repeating VUID while the store keeps counting it exactly.
//
// Cap the log, never the layer: the Khronos per-VUID cap is off by construction
// (duplicate_message_limit=0) so ValidationStatsStore sees every message, which
// makes this the only bound on log volume for a VUID that fires per-draw. Capping
// the layer instead would bound the log by making the store silently undercount —
// the instrument would lie rather than summarize.
inline bool ShouldLogValidationOccurrence(const ValidationRecordOutcome& outcome) noexcept
{
    if (outcome.FirstOccurrence)
        return true;
    uint64_t count = outcome.Count;
    if (count < kValidationLogRepeatBase)
        return false;
    while (count % kValidationLogRepeatBase == 0)
        count /= kValidationLogRepeatBase;
    return count == 1;
}

// The validation assert traps only on an unsuppressed ERROR from the validation layer.
// Loader and driver messages (GENERAL type) depend on the installed drivers, so they are logged, not trapped.
inline bool ValidationMessageTraps(VkDebugUtilsMessageSeverityFlagsEXT severity,
                                   VkDebugUtilsMessageTypeFlagsEXT type,
                                   bool suppressed) noexcept
{
    return (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0 &&
           (type & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT) != 0 && !suppressed;
}

// The validation counts of one validating device: its messenger's user data. Exact per-VUID counts with
// first-occurrence context; VUIDs past kMaxTrackedVuids count as overflow (the layer's dedup cap is off).
// Mutex-guarded: the callback formats strings on WARNING and ERROR, so the lock is in the noise.
class ValidationStatsStore
{
  public:
    static constexpr uint32_t kMaxTrackedVuids = 64;
    static constexpr size_t kMaxFirstMessageBytes = 2048;

    ValidationRecordOutcome Record(const ValidationMessageInfo& info);
    void NoteFrameBegin() { m_FrameSerial.fetch_add(1, std::memory_order_relaxed); }
    uint64_t ErrorCount() const { return m_ErrorTotal.load(std::memory_order_relaxed); }
    ValidationStats Snapshot(bool enabled) const;
    void Reset();

  private:
    mutable std::mutex m_Mutex;
    std::vector<ValidationVuidStat> m_Entries;
    uint64_t m_SuppressedTotal = 0;
    uint64_t m_OverflowTotal = 0;
    std::atomic<uint64_t> m_ErrorTotal{0};
    std::atomic<uint64_t> m_WarningTotal{0};
    std::atomic<uint64_t> m_FrameSerial{0};
};

} // namespace Rendering
} // namespace GameEngine
