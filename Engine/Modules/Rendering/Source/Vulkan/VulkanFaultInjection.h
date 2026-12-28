#pragma once

#include "Rendering/Core/Device.h"
#include "Types/ParseNumber.h"

#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

// Device-lost / hung / swapchain fault injection (Q6 slice 5, design §10). A device-layer
// hook — Vulkan validation layers offer no device-fault injection, so these env
// vars are the only way to drive the recovery machinery deterministically.
//
//   GE_VK_FORCE_DEVICE_LOST=<N>          classify the graphics submit on
//                                        BeginFrame #N as VK_ERROR_DEVICE_LOST
//   GE_VK_FORCE_DEVICE_LOST=<N1,N2,...>  same, but re-arm at each later (increasing)
//                                        frame after recovery — repeat-loss / re-entry
//   GE_VK_FORCE_DEVICE_LOST=submit:<N>   classify the Nth graphics submit as lost
//   GE_VK_FORCE_DEVICE_LOST=idle:<N>     classify the first global idle wait (WaitForIdle,
//                                        Shutdown) at or after BeginFrame #N as lost
//   GE_VK_FORCE_BEGINFRAME_TIMEOUT=<N>   synthesize one BeginFrame fence timeout
//                                        on frame #N — exercises the Hung path on
//                                        any platform, including Windows where the
//                                        real fence wait is infinite (test-only).
//   GE_VK_FORCE_BEGINFRAME_TIMEOUT=<N>:<K>   with K > 0, K consecutive timeouts from frame #N
//   GE_VK_FORCE_GPU_HANG=<N>             submit a genuinely non-terminating compute
//                                        dispatch on frame #N — a REAL Windows TDR
//                                        (adapter reset -> genuine VK_ERROR_DEVICE_LOST),
//                                        unlike the fake-submit hooks above which
//                                        classify a still-healthy submit. Exercises
//                                        recovery against a truly reset device.
//   GE_VK_FORCE_ACQUIRE_SUBOPTIMAL=<N>   report every Nth successful swapchain acquire,
//                                        and the present that follows it, as
//                                        VK_SUBOPTIMAL_KHR. The real acquire succeeded,
//                                        so the image and its semaphore signal are
//                                        exactly what a driver's SUBOPTIMAL hands over.
//   GE_VK_FORCE_ACQUIRE_SUBOPTIMAL=<N>:acquire  same, but the present reports the
//                                        driver's own result (a driver that flags only
//                                        the acquire).
//   GE_VK_FORCE_ACQUIRE_TIMEOUT=<N>      the Nth swapchain acquire returns VK_TIMEOUT
//                                        without the driver call, so BeginFrame skips
//                                        that one frame as after a real timeout.
//   GE_VK_FORCE_ZERO_SURFACE_SIZE=<N>    while the swapchain has not followed a VSync
//                                        change, the first N reads of the surface size
//                                        give 0x0, as for a minimized window. Another
//                                        recreation does not use them up.
//   GE_VK_FORCE_IMAGE_VIEW_FAILURE=<name>  fail the image view create of every
//                                        texture whose debug name is <name>.
//   GE_VK_FORCE_SWAPCHAIN_CREATE_FAILURE=<N>  with N > 0, fail every swapchain create, in the
//                                        job and on the calling thread, without the driver call.
//
// The device reads the variables once at Initialize, and only when its host sets
// DeviceDesc::allowFaultInjectionFromEnvironment; an exported game never sets it.
// Each injecting site reads the cached config; no env read on any hot path.
// The frame, submit and acquire counters advance only while their hook is set.
// Frame and submit ordinals are 1-based (first BeginFrame / first graphics
// submit is #1), so a target of 0 (unset / malformed) never fires.
struct VulkanFaultInjection
{
    enum class LostMode : uint8_t
    {
        None,
        AtFrame,
        AtSubmit,
        AtIdleWait
    };

    LostMode lostMode = LostMode::None;
    uint64_t lostTarget = 0;
    // Additional AtFrame targets (GE_VK_FORCE_DEVICE_LOST=N1,N2,...): after the loss
    // at lostTarget fires + recovers, the next queued target arms. Enables repeat-loss
    // (re-entry) testing in one process. Must be strictly increasing — the frame
    // counter climbs monotonically (it is never reset by a rebuild).
    std::vector<uint64_t> lostExtraTargets;
    bool timeoutEnabled = false;
    uint64_t timeoutFrame = 0;
    // Number of consecutive frames to force the BeginFrame timeout (GE_VK_FORCE_BEGINFRAME_TIMEOUT=N:K).
    // K>1 sustains the Hung state across frames so the >250ms "GPU busy" surfacing / editor
    // recovery toast can be observed before it resumes. Default 1 (single-frame Hung).
    uint64_t timeoutFrames = 1;
    bool hangEnabled = false;
    uint64_t hangFrame = 0;
    // GE_VK_FORCE_ACQUIRE_SUBOPTIMAL: 0 = off; otherwise every Nth successful acquire.
    uint64_t acquireSuboptimalEvery = 0;
    // False for the ":acquire" form: the forced acquire's present is left untouched.
    bool acquireSuboptimalAlsoPresent = true;
    // GE_VK_FORCE_ACQUIRE_TIMEOUT: 0 = off; otherwise the 1-based acquire ordinal that times out.
    uint64_t acquireTimeoutAt = 0;
    // GE_VK_FORCE_ZERO_SURFACE_SIZE: 0 = off; otherwise the count of reads that give 0x0.
    uint64_t zeroSurfaceSizeReads = 0;
    // GE_VK_FORCE_IMAGE_VIEW_FAILURE: empty = off.
    std::string imageViewFailureName;
    // GE_VK_FORCE_SWAPCHAIN_CREATE_FAILURE: false = off.
    bool swapchainCreateFailure = false;

    bool Active() const noexcept
    {
        return lostMode != LostMode::None || timeoutEnabled || hangEnabled || acquireSuboptimalEvery > 0 ||
               acquireTimeoutAt > 0 || zeroSurfaceSizeReads > 0 || !imageViewFailureName.empty() || swapchainCreateFailure;
    }

    // Frame mode fires on the first graphics submit at or after the target frame
    // ("next submit on frame N"): a frame can legitimately lack a graphics submit
    // (acquire-skipped / compute-only), so an exact match would miss. The loss
    // then latches, so it fires exactly once regardless.
    bool ShouldForceLostAtFrame(uint64_t frameOrdinal) const noexcept
    {
        return lostMode == LostMode::AtFrame && frameOrdinal >= lostTarget;
    }
    bool ShouldForceLostAtSubmit(uint64_t submitOrdinal) const noexcept
    {
        return lostMode == LostMode::AtSubmit && submitOrdinal == lostTarget;
    }
    // Idle mode counts frames, not waits: device creation runs idle waits of its own
    // before the first frame, and frame #N names a wait that a test can place.
    bool ShouldForceLostAtIdleWait(uint64_t frameOrdinal) const noexcept
    {
        return lostMode == LostMode::AtIdleWait && frameOrdinal >= lostTarget;
    }
    bool ShouldForceTimeoutAtFrame(uint64_t frameOrdinal) const noexcept
    {
        return timeoutEnabled && frameOrdinal >= timeoutFrame &&
               frameOrdinal < timeoutFrame + (timeoutFrames == 0 ? 1 : timeoutFrames);
    }
    // Fires on the first frame at or after the target (mirrors the AtFrame loss
    // rule: a frame may lack a graphics submit, so an exact match could miss).
    bool ShouldForceGpuHangAtFrame(uint64_t frameOrdinal) const noexcept
    {
        return hangEnabled && frameOrdinal >= hangFrame;
    }
    // acquireOrdinal counts successful acquires, 1-based.
    bool ShouldForceAcquireSuboptimal(uint64_t acquireOrdinal) const noexcept
    {
        return acquireSuboptimalEvery > 0 && acquireOrdinal % acquireSuboptimalEvery == 0;
    }
    // acquireOrdinal counts every acquire call, 1-based.
    bool ShouldForceAcquireTimeout(uint64_t acquireOrdinal) const noexcept
    {
        return acquireTimeoutAt > 0 && acquireOrdinal == acquireTimeoutAt;
    }
    // readOrdinal counts the reads, 1-based.
    bool ShouldForceZeroSurfaceSize(uint64_t readOrdinal) const noexcept
    {
        return readOrdinal <= zeroSurfaceSizeReads;
    }
    bool ShouldForceImageViewFailure(const std::string& textureName) const noexcept
    {
        return !imageViewFailureName.empty() && textureName == imageViewFailureName;
    }
    // Consume the fired lost target (any mode): arm the next queued frame target if
    // any (repeat-loss), else disarm. Called once per fired loss.
    void ConsumeLostTarget() noexcept
    {
        if (lostMode == LostMode::AtFrame && !lostExtraTargets.empty())
        {
            lostTarget = lostExtraTargets.front();
            lostExtraTargets.erase(lostExtraTargets.begin());
        }
        else
        {
            lostMode = LostMode::None;
        }
    }
};

// One ordinal of an entry: the whole text is a decimal number (ParseUnsigned). Any other
// text gives 0, and an ordinal of 0 leaves its entry off.
inline uint64_t ParseFaultOrdinal(std::string_view text)
{
    return ParseUnsigned(text).value_or(0);
}

// Pure parse (unit-testable). The arguments are the raw env strings (nullptr when
// unset). Each entry is split at its separators first; an entry with a part that is
// not an ordinal above 0 stays off.
inline VulkanFaultInjection ParseFaultInjection(const char* forceLost, const char* forceTimeout,
                                                const char* forceHang = nullptr,
                                                const char* forceAcquireSuboptimal = nullptr,
                                                const char* forceImageViewFailure = nullptr,
                                                const char* forceSwapchainCreateFailure = nullptr,
                                                const char* forceAcquireTimeout = nullptr,
                                                const char* forceZeroSurfaceSize = nullptr)
{
    VulkanFaultInjection cfg;
    if (forceLost != nullptr && forceLost[0] != '\0')
    {
        const std::string_view text = forceLost;
        constexpr std::string_view kSubmitPrefix = "submit:";
        constexpr std::string_view kIdlePrefix = "idle:";
        if (text.substr(0, kSubmitPrefix.size()) == kSubmitPrefix)
        {
            const uint64_t n = ParseFaultOrdinal(text.substr(kSubmitPrefix.size()));
            if (n > 0)
            {
                cfg.lostMode = VulkanFaultInjection::LostMode::AtSubmit;
                cfg.lostTarget = n;
            }
        }
        else if (text.substr(0, kIdlePrefix.size()) == kIdlePrefix)
        {
            const uint64_t n = ParseFaultOrdinal(text.substr(kIdlePrefix.size()));
            if (n > 0)
            {
                cfg.lostMode = VulkanFaultInjection::LostMode::AtIdleWait;
                cfg.lostTarget = n;
            }
        }
        else
        {
            // Comma-separated frame targets (N1,N2,...): the first arms the loss, the rest
            // queue for repeat-loss (re-entry) testing. A strictly-increasing sequence is expected.
            std::vector<uint64_t> targets;
            for (const std::string_view part : Split(text, ','))
            {
                const uint64_t n = ParseFaultOrdinal(part);
                if (n == 0)
                {
                    targets.clear();
                    break;
                }
                targets.push_back(n);
            }
            if (!targets.empty())
            {
                cfg.lostMode = VulkanFaultInjection::LostMode::AtFrame;
                cfg.lostTarget = targets.front();
                cfg.lostExtraTargets.assign(targets.begin() + 1, targets.end());
            }
        }
    }
    if (forceTimeout != nullptr && forceTimeout[0] != '\0')
    {
        // "N" or "N:K" — K consecutive frames of forced timeout (sustained Hung).
        const std::string_view text = forceTimeout;
        const size_t colon = text.find(':');
        const uint64_t n = ParseFaultOrdinal(text.substr(0, colon));
        const uint64_t k = colon == std::string_view::npos ? 1 : ParseFaultOrdinal(text.substr(colon + 1));
        if (n > 0 && k > 0)
        {
            cfg.timeoutEnabled = true;
            cfg.timeoutFrame = n;
            cfg.timeoutFrames = k;
        }
    }
    if (forceHang != nullptr)
    {
        const uint64_t n = ParseFaultOrdinal(forceHang);
        if (n > 0)
        {
            cfg.hangEnabled = true;
            cfg.hangFrame = n;
        }
    }
    if (forceAcquireSuboptimal != nullptr)
    {
        // Exactly "N" or "N:acquire"; any other text leaves the hook off.
        const std::string_view text = forceAcquireSuboptimal;
        const size_t colon = text.find(':');
        const uint64_t n = ParseFaultOrdinal(text.substr(0, colon));
        const bool acquireOnly = colon != std::string_view::npos && text.substr(colon + 1) == "acquire";
        if (n > 0 && (colon == std::string_view::npos || acquireOnly))
        {
            cfg.acquireSuboptimalEvery = n;
            cfg.acquireSuboptimalAlsoPresent = !acquireOnly;
        }
    }
    if (forceImageViewFailure != nullptr)
        cfg.imageViewFailureName = forceImageViewFailure;
    if (forceSwapchainCreateFailure != nullptr)
        cfg.swapchainCreateFailure = ParseFaultOrdinal(forceSwapchainCreateFailure) > 0;
    if (forceAcquireTimeout != nullptr)
        cfg.acquireTimeoutAt = ParseFaultOrdinal(forceAcquireTimeout);
    if (forceZeroSurfaceSize != nullptr)
        cfg.zeroSurfaceSizeReads = ParseFaultOrdinal(forceZeroSurfaceSize);
    return cfg;
}

// The config a device runs with: the environment's when its host allows it, else none.
inline VulkanFaultInjection FaultInjectionFromEnv(const DeviceDesc& desc)
{
    if (!desc.allowFaultInjectionFromEnvironment)
        return {};
    return ParseFaultInjection(std::getenv("GE_VK_FORCE_DEVICE_LOST"),
                               std::getenv("GE_VK_FORCE_BEGINFRAME_TIMEOUT"),
                               std::getenv("GE_VK_FORCE_GPU_HANG"),
                               std::getenv("GE_VK_FORCE_ACQUIRE_SUBOPTIMAL"),
                               std::getenv("GE_VK_FORCE_IMAGE_VIEW_FAILURE"),
                               std::getenv("GE_VK_FORCE_SWAPCHAIN_CREATE_FAILURE"),
                               std::getenv("GE_VK_FORCE_ACQUIRE_TIMEOUT"),
                               std::getenv("GE_VK_FORCE_ZERO_SURFACE_SIZE"));
}

} // namespace Rendering
} // namespace GameEngine
