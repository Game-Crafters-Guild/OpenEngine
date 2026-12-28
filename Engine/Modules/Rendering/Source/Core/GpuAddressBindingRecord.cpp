#include "GpuAddressBindingRecord.h"

#include "Types/StringUtils.h"

#include <algorithm>
#include <cassert>
#include <format>

namespace GameEngine
{
namespace Rendering
{

namespace
{

// Lines that Describe prints for one queried range; the rest are counted.
constexpr size_t kDescribedMatches = 8;

void CopyName(std::array<char, GpuAddressBindingRecord::kNameCapacity>& target, std::string_view name)
{
    const size_t length = std::min(name.size(), target.size() - 1);
    std::copy_n(name.data(), length, target.data());
    target[length] = '\0';
}

const char* KindName(GpuAddressObjectKind kind) noexcept
{
    switch (kind)
    {
    case GpuAddressObjectKind::Buffer: return "buffer";
    case GpuAddressObjectKind::Image: return "image";
    case GpuAddressObjectKind::Memory: return "memory";
    case GpuAddressObjectKind::Other: return "object";
    }
    return "object";
}

std::string DescribeMatch(const GpuAddressBindingRecord::Match& match)
{
    const std::string name = match.Name.empty() ? std::string("<unnamed>") : "'" + match.Name + "'";
    return std::format("{} {} {} {:#x} [{:#x}, {:#x}) {} B {} at frame {}", match.Live ? "holds" : "last held",
                       name, KindName(match.Kind), match.ObjectId, match.Begin, match.End,
                       match.End - match.Begin, match.Live ? "bound" : "unbound", match.Frame);
}

} // namespace

GpuAddressBindingRecord::GpuAddressBindingRecord(size_t capacity) : m_Events(std::max<size_t>(capacity, 1u))
{
}

void GpuAddressBindingRecord::SetFrame(uint64_t frame) noexcept
{
    m_Frame.store(frame, std::memory_order_relaxed);
}

void GpuAddressBindingRecord::NoteBound(uint64_t begin, uint64_t size, GpuAddressObjectKind kind, uint64_t objectId,
                                        std::string_view name)
{
    Note(begin, size, kind, objectId, name, /*bound=*/true);
}

void GpuAddressBindingRecord::NoteUnbound(uint64_t begin, uint64_t size, GpuAddressObjectKind kind,
                                          uint64_t objectId, std::string_view name)
{
    Note(begin, size, kind, objectId, name, /*bound=*/false);
}

void GpuAddressBindingRecord::Note(uint64_t begin, uint64_t size, GpuAddressObjectKind kind, uint64_t objectId,
                                   std::string_view name, bool bound)
{
    std::lock_guard lock(m_Mutex);
    Event& event = m_Events[m_Next];
    event.Begin = begin;
    event.End = begin + size;
    event.ObjectId = objectId;
    event.Frame = m_Frame.load(std::memory_order_relaxed);
    event.Kind = kind;
    event.Bound = bound;
    CopyName(event.Name, name);
    m_Next = (m_Next + 1) % m_Events.size();
    ++m_Total;
}

void GpuAddressBindingRecord::NameObject(uint64_t objectId, std::string_view name)
{
    std::lock_guard lock(m_Mutex);
    const size_t depth = std::min(HeldCountLocked(), kNameSearchDepth);
    for (size_t age = 0; age < depth; ++age)
    {
        Event& event = m_Events[SlotLocked(age)];
        if (event.ObjectId == objectId && event.Name[0] == '\0')
            CopyName(event.Name, name);
    }
}

void GpuAddressBindingRecord::Clear()
{
    std::lock_guard lock(m_Mutex);
    m_Next = 0;
    m_Total = 0;
}

std::vector<GpuAddressBindingRecord::Match> GpuAddressBindingRecord::Find(uint64_t begin, uint64_t end) const
{
    std::lock_guard lock(m_Mutex);
    std::vector<Match> matches;
    const size_t held = HeldCountLocked();
    for (size_t age = 0; age < held; ++age)
    {
        const Event& event = m_Events[SlotLocked(age)];
        if (event.End <= begin || event.Begin >= end)
            continue;
        // The newest event of an object at a range decides; older events of that pair are history.
        const bool known = std::any_of(matches.begin(), matches.end(), [&event](const Match& match)
                                       { return match.ObjectId == event.ObjectId && match.Begin == event.Begin; });
        if (known)
            continue;
        Match match;
        match.Begin = event.Begin;
        match.End = event.End;
        match.ObjectId = event.ObjectId;
        match.Kind = event.Kind;
        match.Name = event.Name.data();
        match.Live = event.Bound;
        match.Frame = event.Frame;
        matches.push_back(std::move(match));
    }
    // A driver can report an unbind without the name that the bind received.
    for (Match& match : matches)
    {
        for (size_t age = 0; age < held && match.Name.empty(); ++age)
        {
            const Event& event = m_Events[SlotLocked(age)];
            if (event.ObjectId == match.ObjectId && event.Name[0] != '\0')
                match.Name = event.Name.data();
        }
    }
    return matches;
}

std::string GpuAddressBindingRecord::Describe(uint64_t begin, uint64_t end) const
{
    const std::vector<Match> matches = Find(begin, end);
    std::string line = std::format("[{:#x}, {:#x}): ", begin, end);
    if (matches.empty())
        return line + "no recorded range holds or held it";
    const size_t described = std::min(matches.size(), kDescribedMatches);
    std::vector<std::string> parts;
    parts.reserve(described + 1);
    for (size_t i = 0; i < described; ++i)
        parts.push_back(DescribeMatch(matches[i]));
    if (matches.size() > described)
        parts.push_back(std::format("and {} older ranges", matches.size() - described));
    AppendJoined(line, parts, "; ");
    return line;
}

std::string GpuAddressBindingRecord::Coverage() const
{
    std::lock_guard lock(m_Mutex);
    const size_t held = HeldCountLocked();
    if (held == 0)
        return "the address record holds no event";
    const uint64_t oldestFrame = m_Events[SlotLocked(held - 1)].Frame;
    if (m_Total > held)
        return std::format("the address record holds the newest {} of {} events, from frame {}; a range bound "
                           "before that is not named",
                           held, m_Total, oldestFrame);
    return std::format("the address record holds all {} events, from frame {}", held, oldestFrame);
}

size_t GpuAddressBindingRecord::HeldCountLocked() const
{
    return static_cast<size_t>(std::min<uint64_t>(m_Total, m_Events.size()));
}

size_t GpuAddressBindingRecord::SlotLocked(size_t age) const
{
    assert(age < HeldCountLocked());
    const size_t size = m_Events.size();
    return (m_Next + size - 1 - age) % size;
}

} // namespace Rendering
} // namespace GameEngine
