#pragma once

#include "Events/Event.h"
#include "JobSystem/CoalescedJobs.h"
#include "JobSystem/JobChannel.h"
#include "VersionControl/SceneDiff/SceneDiffVcs.h"
#include "VersionControl/SceneDiff/SceneEntityReader.h"
#include "VersionControl/SceneLockQuery.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Editor
{

/**
 * @brief What version control says about the active scene file: its changes against the base revision, the base values
 * of its unchanged entities, and its lock.
 *
 * Every question starts a provider process or reads the scene file, so each one runs as a job on a blocking channel,
 * where the newest request wins. An answer stays until a newer one replaces it; a scene switch drops it at once. The
 * listeners hear of each new answer and read it here. Every member is for the UI thread, except NotifyStatusPolled.
 */
class SceneVersionControl final
{
  public:
    // The answer about one entity. Diff is valid until the next Update, and null for an entity that neither file has
    // or whose read failed.
    struct EntityAnswer
    {
        const SceneObjectDiff* Diff = nullptr;
        // A job reads the entity; the listeners hear when Diff is there.
        bool IsReading = false;
    };

    // The jobs run on a channel of `pool`, which must outlive this object.
    explicit SceneVersionControl(JobSystem::WorkStealingThreadPool& pool);
    ~SceneVersionControl();
    SceneVersionControl(const SceneVersionControl&) = delete;
    SceneVersionControl& operator=(const SceneVersionControl&) = delete;

    // Gives the path of the active saved scene, or null without one. Update calls it, so it reads no disk.
    void SetScenePathProvider(std::function<const std::filesystem::path*()> provider);

    // Takes the finished answers over, follows a scene switch and starts what is due. The editor calls this once per
    // frame; it reads no file and starts no process.
    void Update();

    // Loads the changes again although the file and its status can look the same: after a save.
    void ReloadChanges();

    // Any thread. A status poll has ended, or a provider has claimed the workspace.
    void NotifyStatusPolled() noexcept;

    // Stops every job and drops every answer. The owner calls this before a provider shuts down, because the jobs
    // read it. It waits for a running job, whose process it ends.
    void StopJobs();

    [[nodiscard]] EventSubscription AddListener(std::function<void()> onChanged);

    // Moves when an answer about the whole scene moves: its provider, changes or lock. An answer about one entity
    // does not move it.
    uint64_t SceneRevision() const { return m_SceneRevision; }

    // Empty while no active provider has the scene.
    const std::string& ProviderName() const { return m_ProviderName; }

    // Null until the first load ends.
    const SceneChanges* Changes() const { return m_Changes.get(); }

    // The diff of the entity with the scene id `sceneId`, also of an unchanged one: a live edit is compared with it.
    EntityAnswer FindEntity(std::string_view sceneId);

    const VCSLockInfo& Lock() const { return m_Lock; }

    // Runs `action` on the scene file's lock, then reads the lock again.
    void RunLockAction(SceneLockAction action);
    void RefreshLock();

  private:
    template <typename Result>
    using Jobs = JobSystem::CoalescedJobs<int, Result, JobSystem::JobChannel>;

    void FollowActiveScene();
    void RequestChanges();
    void TakeChanges(LoadedSceneChanges&& loaded);
    void DropChanges();
    // Ends the reads of single entities that run or wait. Every reset of m_Source needs it, because their inputs come
    // from there.
    void DropEntityReads();
    void TakeEntities(SceneEntityReadResult&& read);
    void GiveUpEntitiesInRead();
    void TakeLock(SceneLockAnswer&& answer);
    void DropAnswers();
    void MarkSceneMoved();

    // "VCS scene". Two at once: a lock query can wait on a server while the changes load.
    JobSystem::JobChannel m_Channel;
    std::function<const std::filesystem::path*()> m_ScenePathProvider;
    std::filesystem::path m_ScenePath; // as the provider gives it; empty without a saved scene
    std::string m_ProviderName;

    std::unique_ptr<const SceneChanges> m_Changes;
    std::filesystem::path m_FilePath; // m_ScenePath in the spelling of the disk, as the last load found it
    // What m_Changes was made from. Empty when the next load must not trust it.
    std::optional<SceneDiffSource> m_Source;
    Jobs<LoadedSceneChanges> m_ChangeLoads;

    // The unchanged entities that a panel asked for.
    SceneChanges::ByString<std::optional<SceneObjectDiff>> m_UnchangedEntities;
    std::shared_ptr<const SceneEntityIndex> m_EntityIndex;
    std::vector<std::string> m_EntitiesToRead;
    std::vector<std::string> m_EntitiesInRead;
    Jobs<SceneEntityReadResult> m_EntityReads;

    VCSLockInfo m_Lock;
    std::string m_LockProviderTypeId;
    std::vector<SceneLockQuery::Action> m_LockActions;
    Jobs<SceneLockAnswer> m_LockQueries;

    std::atomic<bool> m_StatusPolled{false};
    uint64_t m_SceneRevision = 0;
    bool m_AnswersMoved = false; // since the listeners last heard
    Event<> m_Changed;
};

} // namespace GameEngine::Editor
