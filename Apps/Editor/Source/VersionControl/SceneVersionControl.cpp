#include "VersionControl/SceneVersionControl.h"

#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
// Each kind of job has one key: there is one active scene.
constexpr int kActiveScene = 0;
// More than the entities that the open Inspectors and the lock menu show at once.
constexpr size_t kMaxUnchangedEntities = 64;

bool Contains(const std::vector<std::string>& texts, std::string_view text)
{
    return std::find(texts.begin(), texts.end(), text) != texts.end();
}
} // namespace

SceneVersionControl::SceneVersionControl(JobSystem::WorkStealingThreadPool& pool)
    : m_Channel(pool, JobSystem::JobChannelDesc{.Name = "VCS scene", .MaxRunning = 2})
{
}

SceneVersionControl::~SceneVersionControl()
{
    StopJobs();
}

void SceneVersionControl::SetScenePathProvider(std::function<const std::filesystem::path*()> provider)
{
    m_ScenePathProvider = std::move(provider);
}

void SceneVersionControl::Update()
{
    m_ChangeLoads.TakeFinished([this](const int&, LoadedSceneChanges&& loaded) { TakeChanges(std::move(loaded)); });
    const size_t endedReads = m_EntityReads.TakeFinished([this](const int&, SceneEntityReadResult&& read)
                                                         { TakeEntities(std::move(read)); });
    // A result and an abort both clear the list, so what it still holds belongs to a read that failed.
    if (endedReads > 0 && !m_EntitiesInRead.empty())
        GiveUpEntitiesInRead();
    m_LockQueries.TakeFinished([this](const int&, SceneLockAnswer&& answer) { TakeLock(std::move(answer)); });

    FollowActiveScene();
    if (m_StatusPolled.load(std::memory_order_relaxed) && m_StatusPolled.exchange(false, std::memory_order_acquire))
        RequestChanges();

    m_ChangeLoads.StartWaitingRequests();
    m_EntityReads.StartWaitingRequests();
    m_LockQueries.StartWaitingRequests();

    if (std::exchange(m_AnswersMoved, false))
        m_Changed.Invoke();
}

void SceneVersionControl::FollowActiveScene()
{
    const std::filesystem::path* active = m_ScenePathProvider ? m_ScenePathProvider() : nullptr;
    const bool isSameScene = active ? active->native() == m_ScenePath.native() : m_ScenePath.empty();
    if (isSameScene)
        return;
    DropAnswers();
    m_ScenePath = active ? *active : std::filesystem::path{};
    RequestChanges();
}

void SceneVersionControl::ReloadChanges()
{
    m_Source.reset();
    // A read that waits takes its inputs from m_Source when it starts. The panels ask again when the changes come.
    DropEntityReads();
    m_ChangeLoads.Abort(kActiveScene);
    RequestChanges();
}

void SceneVersionControl::NotifyStatusPolled() noexcept
{
    m_StatusPolled.store(true, std::memory_order_release);
}

void SceneVersionControl::StopJobs()
{
    m_ChangeLoads.AbortAllAndWait();
    m_EntityReads.AbortAllAndWait();
    m_LockQueries.AbortAllAndWait();
    m_LockActions.clear();
    DropAnswers();
    // The next Update asks for the scene again.
    m_ScenePath.clear();
}

EventSubscription SceneVersionControl::AddListener(std::function<void()> onChanged)
{
    return m_Changed.Subscribe(std::move(onChanged));
}

void SceneVersionControl::RequestChanges()
{
    EditorVcsProviderDescriptor provider;
    if (m_ScenePath.empty() || !EditorVcsProviderRegistry::Get().TryGetActiveProvider(provider))
        return;
    if (m_ProviderName != provider.DisplayName)
    {
        m_ProviderName = provider.DisplayName;
        MarkSceneMoved();
    }
    if (m_LockProviderTypeId != provider.TypeId)
        RefreshLock();
    const auto makeJob = [this, provider = std::move(provider)]() -> Jobs<LoadedSceneChanges>::Job
    {
        const bool namesChanges = m_Changes && !m_Changes->Entities.empty();
        return [inputs = SceneChangesInputs{provider, m_ScenePath, m_Source, namesChanges}](
                   const std::atomic<bool>& abort) { return LoadSceneChanges(inputs, abort); };
    };
    m_ChangeLoads.Request(m_Channel, kActiveScene, makeJob);
}

void SceneVersionControl::TakeChanges(LoadedSceneChanges&& loaded)
{
    if (!loaded.Changes)
    {
        m_Source = std::move(loaded.Source);
        return;
    }
    DropChanges();
    m_Changes = std::move(loaded.Changes);
    m_FilePath = std::move(loaded.FilePath);
    m_Source = std::move(loaded.Source);
    MarkSceneMoved();
}

void SceneVersionControl::DropEntityReads()
{
    m_EntityReads.AbortAll();
    m_EntitiesToRead.clear();
    m_EntitiesInRead.clear();
}

void SceneVersionControl::DropChanges()
{
    DropEntityReads();
    m_UnchangedEntities.clear();
    m_EntityIndex.reset();
    m_Source.reset();
    // The changes of a new scene name every entity of it, so a job frees them.
    if (m_Changes)
        m_Channel.Enqueue([dropped = std::move(m_Changes)]() mutable { dropped.reset(); });
}

void SceneVersionControl::DropAnswers()
{
    m_ChangeLoads.AbortAll();
    DropChanges();
    m_FilePath.clear();
    m_ProviderName.clear();
    m_Lock = {};
    m_LockProviderTypeId.clear();
    MarkSceneMoved();
}

void SceneVersionControl::MarkSceneMoved()
{
    ++m_SceneRevision;
    m_AnswersMoved = true;
}

SceneVersionControl::EntityAnswer SceneVersionControl::FindEntity(std::string_view sceneId)
{
    if (!m_Changes || !m_Changes->HasBase || sceneId.empty())
        return {};
    if (const auto changed = m_Changes->Entities.find(EntityStableKey(sceneId)); changed != m_Changes->Entities.end())
        return {.Diff = &changed->second};
    if (const auto known = m_UnchangedEntities.find(sceneId); known != m_UnchangedEntities.end())
        return {.Diff = known->second ? &*known->second : nullptr};
    // A reload is on its way, and it drops what a read would give. Its answer reaches the listeners too.
    if (!m_Source || !m_Source->File)
        return {};
    if (Contains(m_EntitiesInRead, sceneId) || Contains(m_EntitiesToRead, sceneId))
        return {.IsReading = true};

    m_EntitiesToRead.emplace_back(sceneId);
    const auto makeJob = [this]() -> Jobs<SceneEntityReadResult>::Job
    {
        m_EntitiesInRead = std::exchange(m_EntitiesToRead, {});
        return [inputs = SceneEntityReadInputs{m_FilePath, *m_Source->File, m_EntityIndex, m_EntitiesInRead}](
                   const std::atomic<bool>& abort) { return ReadUnchangedSceneEntities(inputs, abort); };
    };
    m_EntityReads.Request(m_Channel, kActiveScene, makeJob);
    return {.IsReading = true};
}

void SceneVersionControl::TakeEntities(SceneEntityReadResult&& read)
{
    if (read.FileMoved)
    {
        ReloadChanges();
        return;
    }
    m_EntityIndex = std::move(read.Index);
    m_EntitiesInRead.clear();
    if (m_UnchangedEntities.size() + read.Entities.size() > kMaxUnchangedEntities)
        m_UnchangedEntities.clear();
    for (SceneEntityReadResult::Entity& entity : read.Entities)
        m_UnchangedEntities.insert_or_assign(std::move(entity.SceneId), std::move(entity.Object));
    m_AnswersMoved = true;
}

void SceneVersionControl::GiveUpEntitiesInRead()
{
    Logger::Log::Warning("Scene diff: the base values of {} entities could not be read from {}. Save the scene to read "
                         "them again.",
                         m_EntitiesInRead.size(), PathToUtf8(m_FilePath.filename()));
    // An answer without values. A listener that hears it asks again, so no answer would start a read each frame.
    for (std::string& sceneId : m_EntitiesInRead)
        m_UnchangedEntities.insert_or_assign(std::move(sceneId), std::nullopt);
    m_EntitiesInRead.clear();
    m_AnswersMoved = true;
}

void SceneVersionControl::RunLockAction(SceneLockAction action)
{
    if (m_ScenePath.empty())
        return;
    m_LockActions.push_back({m_ScenePath, action});
    RefreshLock();
}

void SceneVersionControl::RefreshLock()
{
    EditorVcsProviderDescriptor provider;
    if (m_ScenePath.empty() || !EditorVcsProviderRegistry::Get().TryGetActiveProvider(provider))
        return;
    m_LockProviderTypeId = provider.TypeId;
    // Every action that waits goes with the query that starts, so a newer request loses none.
    const auto makeJob = [this, provider = std::move(provider)]() -> Jobs<SceneLockAnswer>::Job
    {
        return [query = SceneLockQuery{provider, m_ScenePath, std::exchange(m_LockActions, {})}](
                   const std::atomic<bool>& abort) { return RunSceneLockQuery(query, abort); };
    };
    m_LockQueries.Request(m_Channel, kActiveScene, makeJob);
}

void SceneVersionControl::TakeLock(SceneLockAnswer&& answer)
{
    if (answer.ScenePath != m_ScenePath)
        return;
    m_Lock = std::move(answer.Lock);
    MarkSceneMoved();
}

} // namespace GameEngine::Editor
