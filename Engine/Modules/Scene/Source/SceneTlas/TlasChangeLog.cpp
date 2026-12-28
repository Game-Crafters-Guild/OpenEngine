#include "TlasChangeLog.h"

namespace GameEngine::Scene::Internal
{
namespace
{

// Written so that a box with a corner that is no number meets every place.
bool Meet(const Mathematics::WorldBounds& a, const Mathematics::WorldBounds& b)
{
    return !(a.Min.X > b.Max.X || b.Min.X > a.Max.X || a.Min.Z > b.Max.Z || b.Min.Z > a.Max.Z ||
             a.Min.Y > b.Max.Y || b.Min.Y > a.Max.Y);
}

} // namespace

TlasChangeLog::TlasChangeLog(uint64 firstVersion) : m_CompleteSince(firstVersion)
{
    m_Changes.reserve(kMaxBoxes);
}

void TlasChangeLog::Add(const Mathematics::WorldBounds& box, uint64 version)
{
    if (m_Changes.size() < kMaxBoxes)
    {
        m_Changes.push_back({box, version});
        return;
    }
    Change& oldest = m_Changes[m_Oldest];
    m_CompleteSince = oldest.Version;
    oldest = {box, version};
    m_Oldest = (m_Oldest + 1u) % kMaxBoxes;
}

void TlasChangeLog::AddEverything(uint64 version)
{
    m_Changes.clear();
    m_Oldest = 0u;
    m_CompleteSince = version;
}

bool TlasChangeLog::MeetsSince(uint64 version, const Mathematics::WorldBounds& place) const
{
    if (version < m_CompleteSince)
        return true;
    // The newest first: a reader that comes back every frame reads only the changes of one frame.
    const uint32 count = static_cast<uint32>(m_Changes.size());
    for (uint32 back = 1u; back <= count; ++back)
    {
        const Change& change = m_Changes[(m_Oldest + count - back) % count];
        if (change.Version <= version)
            return false;
        if (Meet(change.Box, place))
            return true;
    }
    return false;
}

} // namespace GameEngine::Scene::Internal
