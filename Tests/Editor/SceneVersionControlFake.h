#pragma once

// A version control provider for tests of the scene diff. It counts what it is asked, records the thread that asks,
// and can hold a base read or a lock query, as a slow process does.

#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "VCSIntegration/IVCSIntegration.h"

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace GameEngine::Editor::Testing
{

class SceneVcsFake final : public IVCSIntegration
{
public:
    bool Initialize(const std::filesystem::path&, VCSStatusPollHost&, const std::filesystem::path&) override { return true; }
    void Shutdown() override {}
    bool IsAvailable() const override { return true; }
    bool IsRepository() const override { return Repository; }
    VCSFileStatus GetFileStatus(const std::filesystem::path&) override { return Status; }
    bool Add(const std::filesystem::path&) override { return true; }
    bool Remove(const std::filesystem::path&) override { return true; }
    bool Move(const std::filesystem::path&, const std::filesystem::path&) override { return true; }
    bool Commit(const std::string&) override { return true; }
    VCSOperationResult Update(const std::atomic<bool>&) override { return {VCSOperationOutcome::Succeeded, {}}; }
    bool Revert(const std::filesystem::path&) override { return true; }
    bool IsIgnored(const std::filesystem::path&) override { return false; }
    void RefreshStatus(const std::filesystem::path&) override {}
    std::filesystem::path GetRepositoryRoot() const override { return {}; }
    std::string GetCurrentBranch() const override { return {}; }
    std::vector<VCSLogEntry> GetLog(const std::filesystem::path&, int) override { return {}; }
    std::filesystem::path GetExecutable() const override { return {}; }
    void SetStatusChangedCallback(StatusChangedCallback) override {}
    bool AcquireLock(const std::filesystem::path&) override { return RunLockAction("acquire"); }
    bool ReleaseLock(const std::filesystem::path&) override { return RunLockAction("release"); }
    bool RequestLock(const std::filesystem::path&) override { return RunLockAction("request"); }
    VCSLockInfo GetLockInfo(const std::filesystem::path& path) override
    {
        ++LockQueries;
        RecordThread();
        if (OnLockQuery)
            OnLockQuery(path);
        return Lock;
    }

    std::optional<std::string> ReadBase(const std::filesystem::path& path)
    {
        ++BaseReads;
        RecordThread();
        if (OnBaseRead)
            OnBaseRead(path);
        return BaseContent;
    }

    void Reset()
    {
        Repository = false;
        Status = VCSFileStatus::Clean;
        BaseContent.reset();
        OnBaseRead = {};
        OnLockQuery = {};
        BaseReads = 0;
        LockQueries = 0;
        AskedOnThread = std::thread::id{};
        Lock = {};
        const std::lock_guard<std::mutex> guard(m_Mutex);
        m_LockActions.clear();
    }

    std::vector<std::string> LockActions() const
    {
        const std::lock_guard<std::mutex> guard(m_Mutex);
        return m_LockActions;
    }

    std::atomic<bool> Repository{false};
    std::atomic<VCSFileStatus> Status{VCSFileStatus::Clean};
    // Set these while no job runs.
    std::optional<std::string> BaseContent;
    std::function<void(const std::filesystem::path&)> OnBaseRead;
    std::function<void(const std::filesystem::path&)> OnLockQuery;
    VCSLockInfo Lock;

    std::atomic<int> BaseReads{0};
    std::atomic<int> LockQueries{0};
    // The thread of the last base read or lock query.
    std::atomic<std::thread::id> AskedOnThread;

private:
    void RecordThread() { AskedOnThread = std::this_thread::get_id(); }

    bool RunLockAction(const char* action)
    {
        const std::lock_guard<std::mutex> guard(m_Mutex);
        m_LockActions.emplace_back(action);
        return true;
    }

    mutable std::mutex m_Mutex;
    std::vector<std::string> m_LockActions;
};

// Registered once per process and type id: the registry has no removal, so a provider leaves the active set only by
// reporting no repository.
inline SceneVcsFake& RegisterSceneVcsFake(const std::string& typeId, int detectionOrder)
{
    static std::vector<std::unique_ptr<SceneVcsFake>> fakes;
    SceneVcsFake& fake = *fakes.emplace_back(std::make_unique<SceneVcsFake>());
    EditorVcsProviderDescriptor descriptor;
    descriptor.TypeId = typeId;
    descriptor.DisplayName = typeId;
    descriptor.DetectionOrder = detectionOrder;
    descriptor.Detect = [](const std::filesystem::path&) { return false; };
    descriptor.Integration = [&fake]() -> IVCSIntegration& { return fake; };
    descriptor.Initialize = [](const std::filesystem::path&, VCSStatusPollHost&, std::function<void()>) { return true; };
    descriptor.GetBaseContent = [&fake](const std::filesystem::path& path) { return fake.ReadBase(path); };
    EditorVcsProviderRegistry::Get().RegisterProvider(std::move(descriptor));
    return fake;
}

} // namespace GameEngine::Editor::Testing
