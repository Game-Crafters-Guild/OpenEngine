#pragma once

#include "Types/Types.h"

#include <array>
#include <cstddef>

namespace GameEngine::PageStreaming
{

/// Why a page that a pool's streams want has no slot in the pool this frame. Its first resident ancestor
/// draws in its place.
enum class PageWentWithout : uint8
{
    /// The pool has fewer slots than its streams want: the farthest pages are left out, so the pool degrades by level.
    OverAsked,
    /// Its samples are not on the CPU: its read is in flight, waits for a retry, or its source has no page.
    NotLoaded,
    /// Its samples are not on the CPU and it may load now, but the loads in flight (PageResidencyBudget::LoadsInFlight)
    /// are spent. Counted when its field's pages change or a load of the field starts: a retry that comes due between
    /// those counts stays NotLoaded until the next.
    LoadBudget,
    /// Loaded, but its parent has no slot yet: a page takes a slot only under a resident parent.
    ParentNotPlaced,
    /// Loaded, but this frame's upload budget (PageResidencyBudget::UploadsPerFrame) is spent.
    UploadBudget,
    /// Loaded, but every slot is taken: the slot freed for it waits out the frames in flight, or no page can leave.
    NoFreeSlot,
};

/// The number of causes: NoFreeSlot stays the last.
inline constexpr std::size_t kPageWentWithoutCauses = static_cast<std::size_t>(PageWentWithout::NoFreeSlot) + 1;

/// The name of `cause` in the stats (get_terrain_stats, the Monitors panel).
constexpr const char* PageWentWithoutName(PageWentWithout cause)
{
    switch (cause)
    {
        case PageWentWithout::OverAsked: return "overAsked";
        case PageWentWithout::NotLoaded: return "notLoaded";
        case PageWentWithout::LoadBudget: return "loadBudget";
        case PageWentWithout::ParentNotPlaced: return "parentNotPlaced";
        case PageWentWithout::UploadBudget: return "uploadBudget";
        case PageWentWithout::NoFreeSlot: return "noFreeSlot";
    }
    return "unknown";
}

/// A page pool's counts for the last frame and summed since Configure: Wanted == Held + the sum of WentWithout.
struct PagePoolCounts
{
    uint32 Slots = 0;

    // The last frame.
    uint32 Wanted = 0;    ///< pages its streams want
    uint32 Held = 0;      ///< wanted pages in its slots
    uint32 Releasing = 0; ///< pages in its slots that its streams do not want: they wait out their release hold
    uint32 Placed = 0;    ///< pages given a slot
    uint32 Released = 0;  ///< pages that left a slot
    std::array<uint32, kPageWentWithoutCauses> WentWithout{}; ///< wanted pages with no slot, by cause

    // Summed over the frames since Configure: page-frames.
    uint64 Frames = 0;
    uint64 WantedTotal = 0;
    uint64 HeldTotal = 0;
    uint64 ReleasingTotal = 0;
    uint64 PlacedTotal = 0;
    uint64 ReleasedTotal = 0;
    std::array<uint64, kPageWentWithoutCauses> WentWithoutTotal{};

    uint32 WentWithoutThisFrame(PageWentWithout cause) const { return WentWithout[static_cast<std::size_t>(cause)]; }
    uint64 WentWithoutInTotal(PageWentWithout cause) const
    {
        return WentWithoutTotal[static_cast<std::size_t>(cause)];
    }
};

} // namespace GameEngine::PageStreaming
