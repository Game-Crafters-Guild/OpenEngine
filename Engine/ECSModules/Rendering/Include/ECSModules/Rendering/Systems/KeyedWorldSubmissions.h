#pragma once

#include "Engine/Rendering/WorldDrawTypes.h"
#include "Rendering/Core/ContentRevision.h"
#include "Types/SerialUseCheck.h"
#include "Types/Types.h"

#include <span>
#include <vector>

namespace GameEngine::Engine::Renderer
{

/// One world's submission records, retained across frames and keyed by the
/// GPUScene instance each record draws, so a structural change of k instances
/// appends and erases records for those k instances instead of rebuilding all
/// of them.
///
/// The records stay contiguous. Erase keeps the survivors' relative order and
/// Append adds after every record held, so the order stays nearly sorted for the
/// compat draw lists' per-frame sort, which is cheap only on such input. It is not
/// the full lane's record order after an edit: re-prepared and new records follow
/// every survivor. Sorted transparency breaks equal-depth ties by instance, so
/// such a tie draws in the same order after a delta frame as after a full lane.
///
/// The set keeps a journal of its edits, so a reader that holds the records of one
/// revision can follow to the next by the erased and appended records alone. Edits
/// and Publish run on one thread at a time; Debug and DebugFast assert it.
class KeyedWorldSubmissions
{
  public:
    /// The edits between two published revisions.
    struct Delta
    {
        /// The revision the edits start from. 0: no journal (the first publish, a Clear,
        /// or an Erase after an Append in one round): read Records() whole.
        uint64 BaseRevision = 0;
        uint64 Revision = 0;
        /// A copy of each record that the edits removed, in the order they were removed.
        std::span<const WorldSubmissionRecord> Erased;
        /// The records that the edits added: the last records of Records().
        std::span<const WorldSubmissionRecord> Appended;
    };

    void Clear();

    /// Adds one record for `record.instanceIndex`, after every record held.
    void Append(const WorldSubmissionRecord& record);

    /// Removes every record of each instance in `instanceIndices` (one that holds
    /// none is skipped) in a single pass that keeps the survivors' order: O(k)
    /// when none of them holds records, O(records) otherwise.
    void Erase(std::span<const uint32> instanceIndices);

    std::span<const WorldSubmissionRecord> Records() const { return m_Records; }

    std::size_t Size() const { return m_Records.size(); }

    /// Names the records as they are now and publishes the edits since the last call
    /// as Published(). A call after an edit gives a new revision, a call without one
    /// gives the same revision and an empty delta from it, and no other set ever gives
    /// that value. Never 0.
    uint64 Publish();

    /// The delta of the last Publish. Its spans stay valid until the next edit or `Publish`.
    Delta Published() const;

    /// True when an edit followed the last Publish.
    bool EditedSincePublish() const { return m_Revision.Get() != m_PublishedRevision; }

  private:
    // Ends the journal of this round: the next Publish names no base.
    void DropJournal();

    std::vector<WorldSubmissionRecord> m_Records;
    Rendering::ContentRevision m_Revision;
    uint64 m_PublishedRevision = 0; // the revision of the last Publish
    std::vector<uint32> m_RecordCount; // per instance index: the records it holds
    std::vector<uint8> m_Erasing;      // per instance index: marked by the Erase in progress

    // The edits since the last Publish.
    std::vector<WorldSubmissionRecord> m_JournalErased;
    uint32 m_JournalAppended = 0;
    bool m_JournalValid = false;

    // The delta that the last Publish named.
    std::vector<WorldSubmissionRecord> m_PublishedErased;
    uint64 m_PublishedBase = 0;
    uint32 m_PublishedAppended = 0;

#if GE_DEBUG_INSTRUMENTATION
    SerialUseCheck m_SerialUse{"KeyedWorldSubmissions"};
#endif
};

} // namespace GameEngine::Engine::Renderer
