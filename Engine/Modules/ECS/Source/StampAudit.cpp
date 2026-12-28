#include "ECS/StampAudit.h"

#if GE_DEBUG_INSTRUMENTATION

#include "ECS/Archetype/ArchetypeTable.h"
#include "ECS/Component/ComponentRegistry.h"
#include "Logger/Logger.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <array>
#include <bit>
#include <string>
#include <tuple>

namespace GameEngine::ECS
{

namespace
{
// Grants a new log holds before its first update tells it how many it needs.
constexpr std::size_t kInitialGrantCapacity = 256;
// Components that one update can report at most; the others report in a later update.
constexpr std::size_t kMaxReportsPerUpdate = 4;

thread_local StampAuditLog* t_BoundLog = nullptr;

// The live rows of one column in one chunk: their count, then their bytes.
uint64 HashColumn(const ArchetypeTable& table, std::size_t chunkIndex, std::size_t columnIndex)
{
    const ArchetypeChunk& chunk = table.GetChunks()[chunkIndex];
    const ColumnDesc& column = table.GetLayout().Columns[columnIndex];
    const uint32_t count = chunk.GetCount();
    const uint64 hash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, count);
    return Hashing::Fnv1a64(chunk.GetColumnByOffset<std::byte>(column.Offset),
                            static_cast<std::size_t>(count) * column.Size, hash);
}

std::string ComponentName(ComponentTypeId typeId)
{
    const ComponentRegistry::ComponentInfo* info = ComponentRegistry::GetComponentInfo(typeId);
    return info ? info->Name : "component " + std::to_string(typeId);
}
} // namespace

StampAuditLog::StampAuditLog() : m_Grants(kInitialGrantCapacity) {}

StampAuditLog::~StampAuditLog() = default;

StampAuditLog* StampAuditLog::Current()
{
    return t_BoundLog;
}

StampAuditLog* StampAuditLog::Exchange(StampAuditLog* log)
{
    StampAuditLog* previous = t_BoundLog;
    t_BoundLog = log;
    return previous;
}

void StampAuditLog::BeginUpdate(uint64 firstVersion)
{
    m_FirstVersion = firstVersion;
}

void StampAuditLog::RecordGrant(StampAuditLog* log, const ArchetypeTable& table, std::size_t chunkIndex,
                                std::size_t columnIndex)
{
    if (!log)
        log = t_BoundLog;
    if (!log)
        return;
    // A grant records before it marks. A grant into a column that was marked after the update began records
    // nothing, whoever marked it, so the update hashes each chunk column at most once, in any grant order.
    if (table.GetColumnVersion(chunkIndex, columnIndex) >= log->m_FirstVersion)
        return;

    const uint32 order = log->m_GrantCount.fetch_add(1, std::memory_order_relaxed);
    if (order >= log->m_Grants.size())
        return;
    log->m_Grants[order] = {&table, static_cast<uint32>(chunkIndex), static_cast<uint32>(columnIndex), order,
                            HashColumn(table, chunkIndex, columnIndex)};
}

void StampAuditLog::CountStampAfterWrite()
{
    if (StampAuditLog* log = t_BoundLog)
        log->m_StampsAfterWrite.fetch_add(1, std::memory_order_relaxed);
}

StampAuditLog::UpdateCounts StampAuditLog::Finish(const char* systemName)
{
    const uint32 granted = m_GrantCount.load(std::memory_order_relaxed);
    const auto held = static_cast<std::size_t>(std::min<std::size_t>(granted, m_Grants.size()));
    const auto first = m_Grants.begin();
    const auto end = first + static_cast<std::ptrdiff_t>(held);
    std::sort(first, end, [](const Grant& a, const Grant& b)
              { return std::tie(a.Table, a.Chunk, a.Column, a.Order) < std::tie(b.Table, b.Chunk, b.Column, b.Order); });

    UpdateCounts counts;
    counts.StampedChunks = m_StampsAfterWrite.load(std::memory_order_relaxed);
    std::array<ComponentTypeId, kMaxReportsPerUpdate> due{};
    std::size_t dueCount = 0;
    for (auto group = first; group != end;)
    {
        auto next = group + 1;
        while (next != end && next->Table == group->Table && next->Chunk == group->Chunk &&
               next->Column == group->Column)
            ++next;
        ++counts.StampedChunks;
        // A chunk that left the table during the update changed.
        const ArchetypeTable& table = *group->Table;
        if (group->Chunk < table.GetChunkCount() && HashColumn(table, group->Chunk, group->Column) == group->Hash)
        {
            ++counts.FalseStamps;
            const ComponentTypeId typeId = table.GetLayout().Columns[group->Column].TypeId;
            if (ExtendFalseRun(typeId) && dueCount < due.size())
                due[dueCount++] = typeId;
        }
        group = next;
    }

    for (std::size_t index = 0; index < dueCount; ++index)
    {
        m_FalseRuns.Find(due[index])->Reported = true;
        const std::string component = ComponentName(due[index]);
        Logger::Log::Warning("[ECS] System '{}' marks {} changed but leaves its bytes equal ({} updates in a "
                             "row; {} of {} marked chunk columns in its last update). Every Changed<{}> reader "
                             "then works again. In C++, read {} and write it through World::GetComponentForWrite "
                             "only where the value differs. In C#, take it as an in parameter and set it with "
                             "ComponentType<{}>.Set only where the value differs.",
                             systemName ? systemName : "", component, kReportAfterUpdates, counts.FalseStamps,
                             counts.StampedChunks, component, component, component);
    }

    if (granted > m_Grants.size())
        m_Grants.resize(std::bit_ceil(static_cast<std::size_t>(granted)));
    m_GrantCount.store(0, std::memory_order_relaxed);
    m_StampsAfterWrite.store(0, std::memory_order_relaxed);
    ++m_Update;
    return counts;
}

void StampAuditLog::ResetReports()
{
    m_FalseRuns.Clear();
}

bool StampAuditLog::ExtendFalseRun(ComponentTypeId typeId)
{
    const uint64 thisUpdate = m_Update + 1;
    FalseRun& run = m_FalseRuns.GetOrInsert(typeId);
    if (run.LastUpdate == thisUpdate)
        return false;
    run.Updates = run.LastUpdate == m_Update ? run.Updates + 1 : 1;
    run.LastUpdate = thisUpdate;
    return run.Updates >= kReportAfterUpdates && !run.Reported;
}

} // namespace GameEngine::ECS

#endif // GE_DEBUG_INSTRUMENTATION
