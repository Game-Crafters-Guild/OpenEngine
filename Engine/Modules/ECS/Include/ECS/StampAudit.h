#pragma once

#include "Types/Types.h"

#if GE_DEBUG_INSTRUMENTATION

#include "ECS/ECS.h"
#include "Types/FlatMap.h"

#include <atomic>
#include <cstddef>
#include <limits>
#include <vector>

namespace GameEngine::ECS
{

class ArchetypeTable;
struct StampAuditLogTestAccess;

/**
 * @brief Finds the false change marks of one system: chunk columns that its update marked changed
 * but left equal. Debug and DebugFast builds only. SystemManager binds one log to each traced
 * system update. docs/contributing/job-system.mdx states which grants record and what they cost.
 */
class StampAuditLog
{
  public:
    /// What one update marked.
    struct UpdateCounts
    {
        // Chunk columns that the update marked changed: one for each chunk and component.
        uint32 StampedChunks = 0;
        // Marked chunk columns whose bytes were equal when the update returned.
        uint32 FalseStamps = 0;
    };

    /// Updates in a row with a false mark of one component before the log names it.
    static constexpr uint32 kReportAfterUpdates = 60;

    StampAuditLog();
    ~StampAuditLog();
    StampAuditLog(const StampAuditLog&) = delete;
    StampAuditLog& operator=(const StampAuditLog&) = delete;

    /// The log bound to the calling thread, or null.
    static StampAuditLog* Current();

    /// Starts an update. Its marks take versions at or above `firstVersion`.
    void BeginUpdate(uint64 firstVersion);

    /// Records a write grant of a chunk column before the write, from any thread; a null `log` records
    /// into the calling thread's log, if any. A grant into a chunk column that was marked after the update
    /// began records nothing, whoever marked it. A mark after the write goes to CountStampAfterWrite.
    static void RecordGrant(StampAuditLog* log, const ArchetypeTable& table, std::size_t chunkIndex,
                            std::size_t columnIndex);

    /// Counts a mark that comes after the write into the log bound to the calling thread.
    static void CountStampAfterWrite();

    /// Hashes the recorded chunk columns again, counts the marks and clears the records. Warns once
    /// (until ResetReports) for a component marked falsely in kReportAfterUpdates updates in a row.
    /// Past the log's capacity the counts cover the held grants, and the log grows for the next update.
    UpdateCounts Finish(const char* systemName);

    /// Forgets the false-mark runs of every component, and which ones the log named.
    void ResetReports();

    /// Binds a log to the calling thread for its lifetime and then restores the previous
    /// binding. A null log binds nothing.
    class Binding
    {
      public:
        explicit Binding(StampAuditLog* log) : m_Active(log != nullptr)
        {
            if (m_Active)
                m_Previous = Exchange(log);
        }
        ~Binding()
        {
            if (m_Active)
                Exchange(m_Previous);
        }
        Binding(const Binding&) = delete;
        Binding& operator=(const Binding&) = delete;

      private:
        StampAuditLog* m_Previous = nullptr;
        bool m_Active;
    };

  private:
    struct Grant
    {
        const ArchetypeTable* Table = nullptr;
        uint32 Chunk = 0;
        uint32 Column = 0;
        // The grant's place in the update: the first grant of a chunk column holds its bytes before any write.
        uint32 Order = 0;
        uint64 Hash = 0;
    };

    // How many updates in a row marked one component falsely.
    struct FalseRun
    {
        // 1 + the index of the last update that marked it falsely; 0 for never.
        uint64 LastUpdate = 0;
        uint32 Updates = 0;
        bool Reported = false;
    };

    static StampAuditLog* Exchange(StampAuditLog* log);
    // Extends the false run of `typeId` by this update. True when the run is due for its report.
    bool ExtendFalseRun(ComponentTypeId typeId);

    std::vector<Grant> m_Grants;
    std::atomic<uint32> m_GrantCount{0};
    std::atomic<uint32> m_StampsAfterWrite{0};
    // The first version of the update in flight. A column with a version at or above it was marked after
    // the update began, whoever marked it, so a grant into it records nothing. The maximum records every grant.
    uint64 m_FirstVersion = std::numeric_limits<uint64>::max();
    // Finished updates.
    uint64 m_Update = 0;
    FlatMap<ComponentTypeId, FalseRun> m_FalseRuns;

    // The tests read the count of recorded grants through StampAuditLogTestAccess.
    friend struct StampAuditLogTestAccess;
};

} // namespace GameEngine::ECS

#endif // GE_DEBUG_INSTRUMENTATION
