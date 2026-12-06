#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Rendering/Core/Device.h"
#include "Types/ParseNumber.h"
#include "Types/StringUtils.h"

#ifdef _MSC_VER
#pragma warning(push)
// VMA is a 3rd-party header; MSVC /analyze emits noisy warnings inside it.
#pragma warning(disable : 6326 6386 6387)
#endif
#include <vk_mem_alloc.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace GameEngine::Rendering
{

/**
 * @brief VMA allocation parameters for one buffer.
 *
 * Usage selects which branch of VMA's resolver runs; Flags carry the
 * host-access intent that steers it.
 */
struct BufferResidencyPolicy
{
    VmaMemoryUsage Usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VmaAllocationCreateFlags Flags = 0;
};

/**
 * @brief True when the GPU touches the buffer through something other than a
 *        transfer command.
 *
 * A buffer that declares no usage is created as a storage + uniform buffer, so
 * it counts as direct access. Mirrors VMA's own VmaBufferImageUsage::
 * ContainsDeviceAccess(), but reads the engine's declared usage rather than the
 * final VkBufferUsageFlags, which cannot answer the question: CreateBuffer
 * always adds TRANSFER_SRC | TRANSFER_DST, and adds SHADER_DEVICE_ADDRESS to
 * every buffer while the descriptor-buffer path is active, so VMA's own
 * predicate reads true for even a pure staging buffer there. That is harmless
 * inside VMA — the host preference this policy passes for staging still lands
 * on notPreferred |= DEVICE_LOCAL down both of VMA's branches — but a
 * vkUsage-based predicate *here* would classify staging as GPU-read and spend a
 * BAR window on bytes that are copied out once.
 */
inline bool BufferHasDirectDeviceAccess(uint32_t bufferUsage)
{
    constexpr uint32_t kTransferOnly = static_cast<uint32_t>(BufferUsage::TransferSrc) |
                                       static_cast<uint32_t>(BufferUsage::TransferDst);
    return bufferUsage == 0 || (bufferUsage & ~kTransferOnly) != 0;
}

/**
 * @brief True when one host-writable window covers every byte of device-local
 *        memory the device declares.
 *
 * This is the gate for BufferMemoryUsage::UploadDeviceLocalPreferred, and it is
 * a saturation test rather than a threshold: it asks whether the CPU-writable
 * device-local window *is* the device's VRAM, not whether it is "big enough".
 * There is no size constant here to guess, and that is the point — the question
 * a size constant would be answering is how much of a scarce aperture one
 * allocation class may spend, and that question only exists while the aperture
 * is scarce.
 *
 * Both sides of the comparison are chosen so that stays true on every heap
 * declaration a driver can produce, because drivers disagree about how to
 * declare the same hardware:
 *
 *  - The numerator is a MAX over host-visible device-local heaps: one
 *    allocation cannot span two heaps, so the widest single window is the most
 *    a mesh pool can ever be given.
 *  - The denominator is a SUM over device-local heaps. RADV and ANV CARVE the
 *    mappable aperture out of the VRAM total and declare the remainder as its
 *    own device-local heap; NVIDIA's reports declare the aperture as an extra
 *    heap overlapping a full-size VRAM heap. Compared against the largest heap
 *    instead of the total, the carve-out declaration would reduce this gate to
 *    "aperture >= half the card" — a threshold, with an invisible constant, that
 *    grants a genuinely scarce 256 MB BAR on any card small enough.
 *
 * The two real populations then sit on either side of saturation rather than
 * either side of a chosen cut:
 *
 *  - Resizable BAR / Smart Access Memory: the host-visible device-local type
 *    points at a heap that IS the device's device-local memory, so the
 *    comparison holds exactly. A host write competes for VRAM, which every
 *    device-local allocation already does, and VMA's next-best-type fallback
 *    handles exhaustion the same way it does for them.
 *  - A classic ~256 MB BAR: the host-visible device-local heap is a small
 *    fraction of the declared total, whichever way the driver declares it. The
 *    window is then a scarce shared aperture — per-frame ring buffers grow into
 *    it at runtime (FrameBufferAllocator recreates a ring to grow it), so a
 *    large write-once allocation class that filled it would demote a later
 *    per-frame ring to system RAM. Refusing the preference keeps those devices
 *    byte-identical.
 *
 * Conservative by construction, in both directions. A partially-resized BAR
 * (some firmware exposes 512 MB / 1 GB / 2 GB steps) leaves device-local memory
 * the window cannot reach and is refused on every declaration. An overlapping
 * declaration double-counts its aperture into the total and is refused a shade
 * earlier than strictly necessary; forgoing a win is the safe direction and
 * needs no per-vendor special case to stay safe.
 *
 * Scoped to what the device DECLARES, which is the strongest available scope:
 * RADV suppresses an invisible remainder under a ninth of the aperture, so such
 * a device declares slightly less device-local memory than it physically has —
 * and the suppressed bytes are not allocatable through any Vulkan path either.
 *
 * Disengaged topology is NOT eligible: a backend that does not walk its heaps
 * must keep today's behaviour, never be read as a device whose numbers happen
 * to compare equal at zero.
 */
inline bool DeviceLocalMemoryIsFullyHostWritable(const std::optional<DeviceMemoryTopology>& topology)
{
    if (!topology.has_value())
        return false;
    // Unified memory has one physical pool, so there is no device-local heap to
    // move bytes closer to — and the comparison below would read true for every
    // such device. Wider than the integrated-GPU test the Upload arm uses: a
    // CPU or paravirtualized device is unified too.
    if (topology->isUnifiedMemory)
        return false;
    if (topology->deviceLocalHeapBytesTotal == 0)
        return false;
    return topology->largestHostVisibleDeviceLocalHeapBytes >= topology->deviceLocalHeapBytesTotal;
}

/**
 * @brief The gate's decision in one clause, for the startup log.
 *
 * Lives beside the gate so the sentence a reader is asked to trust and the
 * predicate that produced it cannot drift apart, and so the wording is
 * assertable without capturing log output.
 */
inline const char* DescribeResidencyGateDecision(const std::optional<DeviceMemoryTopology>& topology)
{
    if (!topology.has_value())
        return "this backend does not report memory topology";
    if (topology->isUnifiedMemory)
        return "unified memory - no separate device-local heap to prefer";
    if (topology->deviceLocalHeapBytesTotal == 0)
        return "the device declares no device-local memory";
    if (DeviceLocalMemoryIsFullyHostWritable(topology))
        return "the host-visible device-local window covers all declared device-local memory";
    return "the host-visible device-local window is a smaller, separate aperture";
}

/**
 * @brief Map an engine memory class onto VMA's memory-type resolver.
 *
 * `Upload` states that the CPU writes the buffer. It does not state where the
 * bytes live — VMA decides that from the usage class plus the host-access
 * flags (vk_mem_alloc.h, FindMemoryPreferences):
 *
 *  - AUTO_PREFER_HOST + SEQUENTIAL_WRITE marks DEVICE_LOCAL *not preferred*,
 *    which removes BAR / resizable-BAR VRAM from the candidate set. On a
 *    discrete GPU the mapped write then always lands in system RAM and the GPU
 *    re-reads it across PCIe on every access.
 *  - Plain AUTO keeps HOST_VISIBLE *required* and marks DEVICE_LOCAL
 *    *preferred*, so the same buffer lands in BAR VRAM where one exists and
 *    falls back to system RAM where it does not. VMA retries the next-best
 *    memory type when an allocation fails, so a small BAR window fills and then
 *    spills instead of failing.
 *
 * Host-visibility is a hard requirement in every branch, so a buffer the engine
 * maps is always mappable. HOST_ACCESS_ALLOW_TRANSFER_INSTEAD is deliberately
 * never set: it demotes HOST_VISIBLE from required to preferred, and every
 * Upload caller in this engine maps.
 *
 * Two cases keep the host preference:
 *  - Transfer-only staging. Its bytes are copied out once, so BAR residency
 *    buys no repeat reads and spends a scarce heap.
 *  - Integrated GPUs. One physical memory pool, so preferring DEVICE_LOCAL
 *    cannot win bandwidth and can only steer the allocation into a smaller
 *    device-local carve-out where the driver exposes one. VMA applies its own
 *    integrated-GPU guard only on the ALLOW_TRANSFER_INSTEAD path, which this
 *    engine never takes, so the policy applies it here.
 *
 * `UploadDeviceLocalPreferred` is Upload plus a caller-declared shape
 * (write-once, GPU-re-read for many frames), and it is the one arm that reads
 * the device's memory topology. The device preference is granted only where
 * DeviceLocalMemoryIsFullyHostWritable holds; everywhere else — including every
 * backend that does not report a topology — it resolves exactly as Upload does
 * for the same usage bits. Both arms keep HOST_VISIBLE required, so the value
 * cannot cost a caller its mapping either way.
 */
inline BufferResidencyPolicy ResolveBufferResidencyPolicy(
    BufferMemoryUsage memoryUsage,
    uint32_t bufferUsage,
    bool isIntegratedGpu,
    const std::optional<DeviceMemoryTopology>& memoryTopology)
{
    BufferResidencyPolicy policy{};
    switch (memoryUsage)
    {
    case BufferMemoryUsage::Upload:
    {
        const bool preferDeviceHeap = BufferHasDirectDeviceAccess(bufferUsage) && !isIntegratedGpu;
        policy.Usage = preferDeviceHeap ? VMA_MEMORY_USAGE_AUTO : VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        policy.Flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
        break;
    }
    case BufferMemoryUsage::UploadDeviceLocalPreferred:
        policy.Usage = DeviceLocalMemoryIsFullyHostWritable(memoryTopology)
                           ? VMA_MEMORY_USAGE_AUTO
                           : VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        policy.Flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
        break;
    case BufferMemoryUsage::Readback:
        // HOST_ACCESS_RANDOM asks VMA for a HOST_CACHED type. The CPU reads
        // these buffers, and reading uncached write-combined memory is roughly
        // an order of magnitude slower than reading cached memory.
        policy.Usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        policy.Flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
        break;
    case BufferMemoryUsage::DeviceLocal:
    case BufferMemoryUsage::Auto:
        policy.Usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        policy.Flags = 0;
        break;
    }
    return policy;
}

/**
 * @brief The memory property flags that VMA requires, prefers and avoids for one buffer.
 */
struct MemoryTypePreferences
{
    VkMemoryPropertyFlags Required = 0;
    VkMemoryPropertyFlags Preferred = 0;
    VkMemoryPropertyFlags NotPreferred = 0;
};

/// The preferences that FindMemoryPreferences (vk_mem_alloc.h) derives from a policy. Like VMA, it reads
/// device access from the final VkBufferUsageFlags. The policy never sets ALLOW_TRANSFER_INSTEAD.
inline MemoryTypePreferences ResolveMemoryTypePreferences(const BufferResidencyPolicy& policy,
                                                          VkBufferUsageFlags vkUsage)
{
    constexpr VkBufferUsageFlags kTransferOnly = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    const bool deviceAccess = (vkUsage & ~kTransferOnly) != 0;
    const bool preferDevice = policy.Usage == VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    const bool preferHost = policy.Usage == VMA_MEMORY_USAGE_AUTO_PREFER_HOST;

    MemoryTypePreferences preferences{};
    if ((policy.Flags & VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT) != 0)
    {
        preferences.Required |= VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        preferences.Preferred |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    }
    else if ((policy.Flags & VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT) != 0)
    {
        preferences.Required |= VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        preferences.NotPreferred |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        // With device access, only a host preference turns DEVICE_LOCAL away.
        // Without it, only a device preference asks for DEVICE_LOCAL.
        const bool wantDeviceLocal = deviceAccess ? !preferHost : preferDevice;
        if (wantDeviceLocal)
            preferences.Preferred |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        else
            preferences.NotPreferred |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    }
    else if (preferHost)
    {
        preferences.NotPreferred |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    }
    else
    {
        preferences.Preferred |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    }
    preferences.NotPreferred |= VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD;
    return preferences;
}

/// Cost of a memory type that lacks a required flag. VMA never selects such a type.
inline constexpr uint32_t kUnusableMemoryTypeCost = UINT32_MAX;

/// VMA's cost of one memory type: the preferred flags it lacks plus the not-preferred flags it has.
inline uint32_t MemoryTypeCost(const MemoryTypePreferences& preferences, VkMemoryPropertyFlags typeFlags)
{
    if ((preferences.Required & ~typeFlags) != 0)
        return kUnusableMemoryTypeCost;
    return static_cast<uint32_t>(std::popcount(preferences.Preferred & ~typeFlags) +
                                 std::popcount(typeFlags & preferences.NotPreferred));
}

/**
 * @brief Where one buffer landed against where VMA tried to put it first.
 */
struct BufferPlacement
{
    /// The type that VMA tries first: the lowest cost, and the lowest index on a tie.
    uint32_t FirstChoiceType = UINT32_MAX;
    uint32_t ReceivedType = UINT32_MAX;
    /// Preferred flags that the received type does not have.
    VkMemoryPropertyFlags MissedPreferred = 0;
    /// Not-preferred flags that the received type has.
    VkMemoryPropertyFlags UnwantedPresent = 0;
    /// True when the received type costs more than the first choice: the first choice was full or refused.
    bool Spilled = false;
};

/// The received type against VMA's first choice among `memoryTypeBits` (VkMemoryRequirements), less the
/// DEVICE_COHERENT_AMD types that VMA removes. The device's best type is never a spill, also when it
/// lacks a preferred flag.
inline BufferPlacement ClassifyBufferPlacement(const VkPhysicalDeviceMemoryProperties& memoryProperties,
                                               uint32_t memoryTypeBits,
                                               const MemoryTypePreferences& preferences,
                                               uint32_t receivedType)
{
    BufferPlacement placement{};
    placement.ReceivedType = receivedType;
    const uint32_t typeCount = std::min<uint32_t>(memoryProperties.memoryTypeCount, VK_MAX_MEMORY_TYPES);
    if (receivedType >= typeCount)
        return placement;

    uint32_t firstChoiceCost = kUnusableMemoryTypeCost;
    for (uint32_t type = 0; type < typeCount; ++type)
    {
        const VkMemoryPropertyFlags flags = memoryProperties.memoryTypes[type].propertyFlags;
        if ((memoryTypeBits & (1u << type)) == 0 || (flags & VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD) != 0)
            continue;
        const uint32_t cost = MemoryTypeCost(preferences, flags);
        if (cost < firstChoiceCost)
        {
            firstChoiceCost = cost;
            placement.FirstChoiceType = type;
        }
    }

    const VkMemoryPropertyFlags received = memoryProperties.memoryTypes[receivedType].propertyFlags;
    placement.MissedPreferred = preferences.Preferred & ~received;
    placement.UnwantedPresent = preferences.NotPreferred & received;
    placement.Spilled = MemoryTypeCost(preferences, received) > firstChoiceCost;
    return placement;
}

/// "DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT" for a property mask; "none" for 0.
inline std::string FormatMemoryPropertyFlags(VkMemoryPropertyFlags flags)
{
    struct Bit
    {
        VkMemoryPropertyFlags Value;
        const char* Name;
    };
    static constexpr Bit kBits[] = {
        {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, "DEVICE_LOCAL"},
        {VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, "HOST_VISIBLE"},
        {VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, "HOST_COHERENT"},
        {VK_MEMORY_PROPERTY_HOST_CACHED_BIT, "HOST_CACHED"},
        {VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT, "LAZILY_ALLOCATED"},
        {VK_MEMORY_PROPERTY_PROTECTED_BIT, "PROTECTED"},
        {VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD, "DEVICE_COHERENT_AMD"},
        {VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD, "DEVICE_UNCACHED_AMD"},
    };
    std::vector<std::string_view> names;
    for (const Bit& bit : kBits)
    {
        if ((flags & bit.Value) != 0)
            names.push_back(bit.Name);
    }
    return names.empty() ? std::string("none") : Join(names, "|");
}

/// What GE_VK_HOST_WINDOW makes the device report about its host-visible device-local window.
struct HostWindowEmulation
{
    enum class Kind : uint8_t
    {
        /// The window the device declares.
        Device,
        /// A separate window of WindowBytes: buffers fill it, then spill.
        Size,
        /// No window: no buffer gets host-visible device-local memory.
        None,
    };
    Kind EmulationKind = Kind::Device;
    /// Kind::Size only.
    uint64_t WindowBytes = 0;
};

/// The largest window GE_VK_HOST_WINDOW takes, in MiB (1 TiB).
inline constexpr uint64_t kMaxEmulatedHostWindowMebibytes = 1ull << 20;
inline constexpr uint64_t kBytesPerMebibyte = 1024ull * 1024ull;

/// Parse GE_VK_HOST_WINDOW: unset, empty or "device"; "none"; or a window size in MiB from 1 to
/// kMaxEmulatedHostWindowMebibytes, for example "214". Empty optional for any other value.
inline std::optional<HostWindowEmulation> ParseHostWindowEmulation(const char* envValue)
{
    const std::string_view value = envValue != nullptr ? std::string_view(envValue) : std::string_view();
    if (value.empty() || value == "device")
        return HostWindowEmulation{};
    if (value == "none")
        return HostWindowEmulation{HostWindowEmulation::Kind::None, 0};
    const std::optional<uint64_t> mebibytes = ParseUnsigned(value);
    if (!mebibytes.has_value() || *mebibytes == 0 || *mebibytes > kMaxEmulatedHostWindowMebibytes)
        return std::nullopt;
    return HostWindowEmulation{HostWindowEmulation::Kind::Size, *mebibytes * kBytesPerMebibyte};
}

/// The resolved state for the device's log line: "device", "none" or the size, for example "214 MiB".
inline std::string DescribeHostWindowEmulation(const HostWindowEmulation& emulation)
{
    switch (emulation.EmulationKind)
    {
    case HostWindowEmulation::Kind::Device:
        return "device";
    case HostWindowEmulation::Kind::Size:
        return FormatMebibytes(emulation.WindowBytes);
    case HostWindowEmulation::Kind::None:
        return "none";
    }
    return "device";
}

/// The topology the residency policy reads under an emulation. Device returns the topology unchanged.
inline DeviceMemoryTopology EmulateHostWindow(DeviceMemoryTopology topology, const HostWindowEmulation& emulation)
{
    if (emulation.EmulationKind == HostWindowEmulation::Kind::Size)
        topology.largestHostVisibleDeviceLocalHeapBytes =
            std::min(topology.largestHostVisibleDeviceLocalHeapBytes, emulation.WindowBytes);
    else if (emulation.EmulationKind == HostWindowEmulation::Kind::None)
        topology.largestHostVisibleDeviceLocalHeapBytes = 0;
    return topology;
}

/// One bit per memory type that is both DEVICE_LOCAL and HOST_VISIBLE: the window's types.
inline uint32_t HostWindowMemoryTypeBits(const VkPhysicalDeviceMemoryProperties& memoryProperties)
{
    constexpr VkMemoryPropertyFlags kWindow = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    uint32_t bits = 0;
    const uint32_t typeCount = std::min<uint32_t>(memoryProperties.memoryTypeCount, VK_MAX_MEMORY_TYPES);
    for (uint32_t type = 0; type < typeCount; ++type)
    {
        if ((memoryProperties.memoryTypes[type].propertyFlags & kWindow) == kWindow)
            bits |= 1u << type;
    }
    return bits;
}

/// True when the device has host-visible memory outside its window to spill to. On unified memory,
/// or when every host-visible type is in the window, refusing the window would refuse every mapped buffer.
inline bool HostWindowCanBeEmulated(const DeviceMemoryTopology& topology,
                                    const VkPhysicalDeviceMemoryProperties& memoryProperties)
{
    if (topology.isUnifiedMemory)
        return false;
    const uint32_t windowBits = HostWindowMemoryTypeBits(memoryProperties);
    const uint32_t typeCount = std::min<uint32_t>(memoryProperties.memoryTypeCount, VK_MAX_MEMORY_TYPES);
    for (uint32_t type = 0; type < typeCount; ++type)
    {
        const bool hostVisible =
            (memoryProperties.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
        if (hostVisible && (windowBits & (1u << type)) == 0)
            return true;
    }
    return false;
}

/// VmaAllocationCreateInfo::memoryTypeBits for one buffer. Device gives 0, VMA's "every type". Size removes
/// the window's types once the buffer would take the window past WindowBytes. None always removes them.
inline uint32_t EmulatedMemoryTypeBits(const HostWindowEmulation& emulation,
                                       uint32_t windowTypeBits,
                                       uint64_t windowBytesInUse,
                                       uint64_t requestBytes)
{
    switch (emulation.EmulationKind)
    {
    case HostWindowEmulation::Kind::Device:
        return 0;
    case HostWindowEmulation::Kind::Size:
        return windowBytesInUse + requestBytes > emulation.WindowBytes ? ~windowTypeBits : 0;
    case HostWindowEmulation::Kind::None:
        return ~windowTypeBits;
    }
    return 0;
}

/// Why a placement is a spill: "preferred DEVICE_LOCAL not met", "not-preferred HOST_CACHED present", or both.
inline std::string DescribeBufferSpill(const BufferPlacement& placement)
{
    std::vector<std::string> reasons;
    if (placement.MissedPreferred != 0)
        reasons.push_back("preferred " + FormatMemoryPropertyFlags(placement.MissedPreferred) + " not met");
    if (placement.UnwantedPresent != 0)
        reasons.push_back("not-preferred " + FormatMemoryPropertyFlags(placement.UnwantedPresent) + " present");
    return Join(reasons, "; ");
}

} // namespace GameEngine::Rendering
