#include "ECSModules/Rendering/Systems/KeyedWorldSubmissions.h"

#include <algorithm>

namespace GameEngine::Engine::Renderer
{
uint64 KeyedWorldSubmissions::Publish()
{
    GE_SERIAL_USE_SCOPE(m_SerialUse);
    const uint64 revision = m_Revision.Get();
    if (revision == m_PublishedRevision)
    {
        // No edit since the last publish: an empty delta from this revision.
        m_PublishedBase = revision;
        m_PublishedErased.clear();
        m_PublishedAppended = 0;
        return revision;
    }
    m_PublishedBase = m_JournalValid ? m_PublishedRevision : 0;
    m_PublishedRevision = revision;
    // Swapped, not copied: the next round reuses the old vector's capacity.
    std::swap(m_PublishedErased, m_JournalErased);
    m_JournalErased.clear();
    m_PublishedAppended = m_JournalAppended;
    m_JournalAppended = 0;
    m_JournalValid = true;
    return m_PublishedRevision;
}

KeyedWorldSubmissions::Delta KeyedWorldSubmissions::Published() const
{
    const std::span<const WorldSubmissionRecord> records = m_Records;
    return Delta{m_PublishedBase, m_PublishedRevision, m_PublishedErased,
                 records.last(m_PublishedBase != 0 ? m_PublishedAppended : 0u)};
}

void KeyedWorldSubmissions::DropJournal()
{
    m_JournalValid = false;
    m_JournalErased.clear();
    m_JournalAppended = 0;
}

void KeyedWorldSubmissions::Clear()
{
    GE_SERIAL_USE_SCOPE(m_SerialUse);
    m_Records.clear();
    m_Revision.Invalidate();
    std::fill(m_RecordCount.begin(), m_RecordCount.end(), 0u);
    DropJournal();
}

void KeyedWorldSubmissions::Append(const WorldSubmissionRecord& record)
{
    GE_SERIAL_USE_SCOPE(m_SerialUse);
    const uint32 instance = record.instanceIndex;
    if (instance >= m_RecordCount.size())
    {
        m_RecordCount.resize(static_cast<std::size_t>(instance) + 1u, 0u);
        m_Erasing.resize(m_RecordCount.size(), 0u);
    }
    m_Records.push_back(record);
    ++m_RecordCount[instance];
    m_Revision.Invalidate();
    if (m_JournalValid)
        ++m_JournalAppended;
}

void KeyedWorldSubmissions::Erase(std::span<const uint32> instanceIndices)
{
    GE_SERIAL_USE_SCOPE(m_SerialUse);
    bool anyHeld = false;
    for (const uint32 instance : instanceIndices)
    {
        if (instance < m_RecordCount.size() && m_RecordCount[instance] != 0u)
        {
            m_Erasing[instance] = 1u;
            anyHeld = true;
        }
    }
    if (!anyHeld)
        return;

    // The journal names appends as the last records: an erase after an append moves them.
    if (m_JournalAppended != 0u)
        DropJournal();
    // One stable pass: the survivors keep their order, the journal takes each erased record.
    auto kept = m_Records.begin();
    for (auto it = m_Records.begin(); it != m_Records.end(); ++it)
    {
        if (m_Erasing[it->instanceIndex] != 0u)
        {
            if (m_JournalValid)
                m_JournalErased.push_back(*it);
            continue;
        }
        if (kept != it)
            *kept = *it;
        ++kept;
    }
    m_Records.erase(kept, m_Records.end());
    m_Revision.Invalidate();
    for (const uint32 instance : instanceIndices)
    {
        if (instance < m_Erasing.size() && m_Erasing[instance] != 0u)
        {
            m_Erasing[instance] = 0u;
            m_RecordCount[instance] = 0u;
        }
    }
}

} // namespace GameEngine::Engine::Renderer
