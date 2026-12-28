#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

/// The kind of object that held a GPU address range.
enum class GpuAddressObjectKind : uint8_t
{
    Buffer,
    Image,
    Memory,
    Other
};

/// A fixed ring of the GPU address ranges that objects take and give back, which names a GPU fault address.
/// When full, it drops the oldest event; Coverage says how far back it reaches. Noting never allocates, and
/// every function is safe on any thread: a driver reports on the thread that creates or destroys the object.
class GpuAddressBindingRecord
{
  public:
    /// Bytes kept of an object's name, the terminator included. A longer name is cut.
    static constexpr size_t kNameCapacity = 64;

    /// A range that holds or held the queried addresses. One entry per object and range start: the
    /// newest event of that object at that range decides whether the range is live.
    struct Match
    {
        uint64_t Begin = 0;
        uint64_t End = 0; ///< Exclusive.
        uint64_t ObjectId = 0;
        GpuAddressObjectKind Kind = GpuAddressObjectKind::Other;
        std::string Name;  ///< Empty when the object was never named.
        bool Live = false; ///< True while the object holds the range.
        uint64_t Frame = 0; ///< The frame of the bind when Live, else of the unbind.
    };

    /// @param capacity The number of events kept; at least 1. The storage is allocated here, once.
    explicit GpuAddressBindingRecord(size_t capacity);

    /// The frame that later events carry. A backend calls it at the start of each device frame.
    void SetFrame(uint64_t frame) noexcept;

    /// The object `objectId` takes [begin, begin + size).
    void NoteBound(uint64_t begin, uint64_t size, GpuAddressObjectKind kind, uint64_t objectId,
                   std::string_view name);
    /// The object `objectId` gives [begin, begin + size) back.
    void NoteUnbound(uint64_t begin, uint64_t size, GpuAddressObjectKind kind, uint64_t objectId,
                     std::string_view name);

    /// Gives `name` to the newest unnamed events of `objectId`, for an object that is named after it
    /// takes its range. Searches the newest kNameSearchDepth events only.
    void NameObject(uint64_t objectId, std::string_view name);

    /// Forgets every event. A backend calls it when a new device replaces the address space.
    void Clear();

    /// The ranges that overlap [begin, end), newest event first.
    std::vector<Match> Find(uint64_t begin, uint64_t end) const;

    /// One line for the device-loss report: the ranges that hold or held [begin, end), or that none does.
    std::string Describe(uint64_t begin, uint64_t end) const;

    /// One line that states how many events the record holds and from which frame.
    std::string Coverage() const;

  private:
    // How many of the newest events NameObject searches for the object it names.
    static constexpr size_t kNameSearchDepth = 64;

    struct Event
    {
        uint64_t Begin = 0;
        uint64_t End = 0;
        uint64_t ObjectId = 0;
        uint64_t Frame = 0;
        GpuAddressObjectKind Kind = GpuAddressObjectKind::Other;
        bool Bound = false;
        std::array<char, kNameCapacity> Name{};
    };

    void Note(uint64_t begin, uint64_t size, GpuAddressObjectKind kind, uint64_t objectId, std::string_view name,
              bool bound);
    // The slot of the event `age` places before the newest one. Requires the lock and age < HeldCountLocked().
    size_t SlotLocked(size_t age) const;
    size_t HeldCountLocked() const;

    mutable std::mutex m_Mutex;
    std::vector<Event> m_Events;
    size_t m_Next = 0;
    uint64_t m_Total = 0;
    std::atomic<uint64_t> m_Frame{0};
};

} // namespace Rendering
} // namespace GameEngine
