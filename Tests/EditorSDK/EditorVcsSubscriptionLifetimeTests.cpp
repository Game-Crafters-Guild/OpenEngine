// Lifetime contract for EditorVersionControlService status subscriptions:
//   * a Subscription may outlive its service — the editor destroys the service
//     during OnShutdown and the panels that subscribed to it only later, so
//     unsubscribing from a dead service is the normal path, not a misuse;
//   * Shutdown() (which InitializeForProject runs on every project switch)
//     must NOT drop subscriptions — the same panels observe the next project;
//   * Reset() stops delivery.
//
// Compiles the editor's EditorVersionControlService.cpp directly, as the
// first-detect gate tests in this target do.

#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "Editor/Vcs/VcsRemoteOperationRunner.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "VCSIntegration/IVCSIntegration.h"
#include "VersionControl/EditorVersionControlService.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace ed = GameEngine::Editor;

namespace
{

class SubscriptionFakeIntegration final : public GameEngine::IVCSIntegration
{
public:
    bool Initialize(const std::filesystem::path&, GameEngine::VCSStatusPollHost&, const std::filesystem::path&) override
    {
        return true;
    }
    void Shutdown() override { Repository = false; }
    bool IsAvailable() const override { return true; }
    bool IsRepository() const override { return Repository; }
    GameEngine::VCSFileStatus GetFileStatus(const std::filesystem::path&) override
    {
        return GameEngine::VCSFileStatus::Clean;
    }
    bool Add(const std::filesystem::path&) override { return true; }
    bool Remove(const std::filesystem::path&) override { return true; }
    bool Move(const std::filesystem::path&, const std::filesystem::path&) override { return true; }
    bool Commit(const std::string&) override { return true; }
    GameEngine::VCSOperationResult Update(const std::atomic<bool>&) override
    {
        return {GameEngine::VCSOperationOutcome::Succeeded, {}};
    }
    bool Revert(const std::filesystem::path&) override { return true; }
    bool IsIgnored(const std::filesystem::path&) override { return false; }
    void RefreshStatus(const std::filesystem::path&) override {}
    std::filesystem::path GetRepositoryRoot() const override { return {}; }
    std::string GetCurrentBranch() const override { return {}; }
    std::vector<GameEngine::VCSLogEntry> GetLog(const std::filesystem::path&, int) override
    {
        return {};
    }
    std::filesystem::path GetExecutable() const override { return {}; }
    void SetStatusChangedCallback(StatusChangedCallback) override {}

    bool Repository = false;
    // The service hands the provider a "status changed" callback; holding it
    // lets a test raise a status change the way a status poll would.
    std::function<void()> StatusChanged;
};

std::filesystem::path MakeSubscriptionWorkspace(const std::string& name,
                                                const std::string& marker)
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "ge_vcs_subscription_tests" / name;
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / marker);
    return root;
}

ed::EditorVcsProviderDescriptor MakeSubscriptionDescriptor(
    const std::string& typeId, SubscriptionFakeIntegration& integration, std::string markerDir)
{
    ed::EditorVcsProviderDescriptor descriptor;
    descriptor.TypeId = typeId;
    descriptor.DisplayName = typeId;
    descriptor.DetectionOrder = 0;
    descriptor.Detect = [marker = std::move(markerDir)](const std::filesystem::path& root) {
        std::error_code ec;
        return std::filesystem::is_directory(root / marker, ec);
    };
    descriptor.Integration = [&integration]() -> GameEngine::IVCSIntegration& {
        return integration;
    };
    descriptor.Initialize = [&integration](const std::filesystem::path&, GameEngine::VCSStatusPollHost&,
                                           std::function<void()> onStatusChanged) {
        integration.StatusChanged = std::move(onStatusChanged);
        integration.Repository = true;
        return true;
    };
    return descriptor;
}

class ShutdownOrderIntegration final : public GameEngine::IVCSIntegration
{
  public:
    bool Initialize(const std::filesystem::path&, GameEngine::VCSStatusPollHost&, const std::filesystem::path&) override
    {
        return true;
    }
    void Shutdown() override
    {
        if (RemoteJobRunning.load(std::memory_order_acquire))
            ShutdownSawRunningRemoteJob.store(true, std::memory_order_release);
        ++ShutdownCount;
        Repository = false;
    }
    bool IsAvailable() const override { return true; }
    bool IsRepository() const override { return Repository; }
    GameEngine::VCSFileStatus GetFileStatus(const std::filesystem::path&) override
    {
        return GameEngine::VCSFileStatus::Clean;
    }
    bool Add(const std::filesystem::path&) override { return true; }
    bool Remove(const std::filesystem::path&) override { return true; }
    bool Move(const std::filesystem::path&, const std::filesystem::path&) override { return true; }
    bool Commit(const std::string&) override { return true; }
    GameEngine::VCSOperationResult Update(const std::atomic<bool>&) override
    {
        return {GameEngine::VCSOperationOutcome::Succeeded, {}};
    }
    bool Revert(const std::filesystem::path&) override { return true; }
    bool IsIgnored(const std::filesystem::path&) override { return false; }
    void RefreshStatus(const std::filesystem::path&) override {}
    std::filesystem::path GetRepositoryRoot() const override { return {}; }
    std::string GetCurrentBranch() const override { return {}; }
    std::vector<GameEngine::VCSLogEntry> GetLog(const std::filesystem::path&, int) override { return {}; }
    std::filesystem::path GetExecutable() const override { return {}; }
    void SetStatusChangedCallback(StatusChangedCallback) override {}

    void Reset()
    {
        Repository = true;
        ShutdownCount.store(0);
        RemoteJobRunning.store(false);
        ShutdownSawRunningRemoteJob.store(false);
    }

    bool Repository = true;
    std::atomic<int> ShutdownCount{0};
    std::atomic<bool> RemoteJobRunning{false};
    std::atomic<bool> ShutdownSawRunningRemoteJob{false};
};

} // namespace

// The editor's OnShutdown destroys the VCS service, then destroys the panels
// holding subscriptions to it. Unsubscribing at that point must not reach into
// the freed service — that is the shutdown SIGABRT this contract exists to
// prevent.
//
// What this pins is the contract, NOT memory safety: the predecessor took a
// mutex in freed memory, which is undefined behaviour that this assertion would
// happily pass. Only an ASan build (vs2026-x64-local-asan) turns that into a
// failure. The structural guarantee is what makes the contract hold — the
// registry lives in a shared_ptr the subscription only weakly references — and
// that is what a reader should check when this test goes green.
TEST(EditorVcsSubscriptionLifetime, SubscriptionOutlivingTheServiceIsInert)
{
    int calls = 0;
    GameEngine::EditorVersionControlService::Subscription subscription;
    {
        JobSystem::WorkStealingThreadPool pool(0);
        GameEngine::EditorVersionControlService service(pool);
        subscription = service.AddListener([&calls]() { ++calls; });
    }

    // Unsubscribing from a destroyed service is a no-op, not a use-after-free.
    subscription.Reset();
    EXPECT_EQ(calls, 0);
}

// Shutdown() also runs on the project-switch path, where the subscribed panels
// outlive the switch and must keep observing.
TEST(EditorVcsSubscriptionLifetime, SubscriptionsSurviveProjectReinitialization)
{
    const std::filesystem::path root =
        MakeSubscriptionWorkspace("reinit", ".subscriptionMarker");

    static SubscriptionFakeIntegration integration;
    integration = SubscriptionFakeIntegration{};

    JobSystem::WorkStealingThreadPool pool(0);
    GameEngine::EditorVersionControlService service(pool);
    ed::EditorVcsProviderRegistry::Get().RegisterProvider(MakeSubscriptionDescriptor(
        "vcsSubscriptionTest.reinit", integration, ".subscriptionMarker"));
    service.NotifyProvidersReady();

    int calls = 0;
    GameEngine::EditorVersionControlService::Subscription subscription =
        service.AddListener([&calls]() { ++calls; });

    // InitializeForProject runs Shutdown() internally before re-detecting.
    service.InitializeForProject(root);
    ASSERT_TRUE(integration.StatusChanged)
        << "provider must have been initialized with a status callback";

    const int afterInit = calls;
    EXPECT_GT(afterInit, 0) << "the claim broadcast must reach a subscriber that "
                               "subscribed before the project was initialized";

    // A later status change from the provider's status poll must still land.
    integration.StatusChanged();
    EXPECT_EQ(calls, afterInit + 1);
}

TEST(EditorVcsSubscriptionLifetime, ResetStopsDelivery)
{
    const std::filesystem::path root =
        MakeSubscriptionWorkspace("reset", ".subscriptionResetMarker");

    static SubscriptionFakeIntegration integration;
    integration = SubscriptionFakeIntegration{};

    JobSystem::WorkStealingThreadPool pool(0);
    GameEngine::EditorVersionControlService service(pool);
    ed::EditorVcsProviderRegistry::Get().RegisterProvider(MakeSubscriptionDescriptor(
        "vcsSubscriptionTest.reset", integration, ".subscriptionResetMarker"));
    service.NotifyProvidersReady();

    int calls = 0;
    GameEngine::EditorVersionControlService::Subscription subscription =
        service.AddListener([&calls]() { ++calls; });

    service.InitializeForProject(root);
    ASSERT_TRUE(integration.StatusChanged);
    ASSERT_GT(calls, 0);

    const int afterInit = calls;
    subscription.Reset();
    integration.StatusChanged();
    EXPECT_EQ(calls, afterInit) << "a reset subscription must stop receiving broadcasts";
}

// Characterizes the hazard that forces subscribers to carry a liveness flag:
// Broadcast copies the listener list and invokes it outside the lock, so a
// broadcast already in flight still runs a callback that Reset() has since
// removed — unsubscribing cannot retract it. Subscribers shorter-lived than
// the service (the editor's panels) must therefore clear a flag the callback
// checks; Reset() alone leaves a window on a destroyed object.
//
// This asserts the late invocation HAPPENS. If a future change makes Broadcast
// re-check the registry per callback, this test fails — and that failure is
// the signal that those liveness flags may finally be removable.
TEST(EditorVcsSubscriptionLifetime, ResetDoesNotDisarmABroadcastAlreadyInFlight)
{
    const std::filesystem::path root =
        MakeSubscriptionWorkspace("inflight", ".subscriptionInflightMarker");

    static SubscriptionFakeIntegration integration;
    integration = SubscriptionFakeIntegration{};

    JobSystem::WorkStealingThreadPool pool(0);
    GameEngine::EditorVersionControlService service(pool);
    ed::EditorVcsProviderRegistry::Get().RegisterProvider(MakeSubscriptionDescriptor(
        "vcsSubscriptionTest.inflight", integration, ".subscriptionInflightMarker"));
    service.NotifyProvidersReady();
    service.InitializeForProject(root);
    ASSERT_TRUE(integration.StatusChanged);

    // Registration order is invocation order, so this first listener holds the
    // broadcast open at a point where the second one has been copied out but
    // not yet invoked — the window a panel can be destroyed in.
    std::promise<void> broadcastEntered;
    std::promise<void> releaseBroadcast;
    std::future<void> released = releaseBroadcast.get_future();
    // A second broadcast would satisfy the promise twice, and std::future_error
    // on the worker thread is an uncaught exception that takes the whole binary
    // down instead of failing this test. Only the first entry signals.
    std::once_flag entered;
    GameEngine::EditorVersionControlService::Subscription blocker =
        service.AddListener([&broadcastEntered, &released, &entered]() {
            std::call_once(entered, [&broadcastEntered]() { broadcastEntered.set_value(); });
            released.wait();
        });

    // Stands in for a panel. It records whether the callback reached it after
    // teardown — the dereference a real panel would not survive — and whether
    // the liveness flag it carries short-circuits first.
    auto alive = std::make_shared<std::atomic_bool>(true);
    std::atomic<bool> subscriberDestroyed{false};
    std::atomic<int> invocationsAfterReset{0};
    std::atomic<int> reachedBodyAfterReset{0};
    GameEngine::EditorVersionControlService::Subscription guarded = service.AddListener(
        [alive, &subscriberDestroyed, &invocationsAfterReset, &reachedBodyAfterReset]() {
            const bool destroyed = subscriberDestroyed.load(std::memory_order_acquire);
            if (destroyed)
                ++invocationsAfterReset;
            if (!alive->load(std::memory_order_acquire))
                return;
            if (destroyed)
                ++reachedBodyAfterReset;
        });

    std::thread statusThread([]() { integration.StatusChanged(); });
    broadcastEntered.get_future().wait();

    // The broadcast is now past the copy and blocked before the guarded
    // listener. Tear the subscriber down exactly as the panel does.
    alive->store(false, std::memory_order_release);
    guarded.Reset();
    subscriberDestroyed.store(true, std::memory_order_release);

    releaseBroadcast.set_value();
    statusThread.join();

    EXPECT_EQ(invocationsAfterReset.load(), 1)
        << "Broadcast no longer invokes a listener Reset() removed mid-flight; if "
           "that is intentional, the subscriber liveness flags guarding this window "
           "can be revisited";
    EXPECT_EQ(reachedBodyAfterReset.load(), 0)
        << "the liveness flag must short-circuit the callback the broadcast still holds";
}

TEST(EditorVcsSubscriptionLifetime, ShutdownCancelsAndWaitsForInFlightRemoteOperationBeforeProviderShutdown)
{
    const std::filesystem::path root = MakeSubscriptionWorkspace("remoteShutdown", ".remoteShutdownMarker");

    static ShutdownOrderIntegration integration;
    integration.Reset();

    ed::EditorVcsProviderDescriptor descriptor;
    descriptor.TypeId = "vcsSubscriptionTest.remoteShutdown";
    descriptor.DisplayName = "TestRemote";
    descriptor.DetectionOrder = 0;
    descriptor.Detect = [](const std::filesystem::path& p) {
        std::error_code ec;
        return std::filesystem::is_directory(p / ".remoteShutdownMarker", ec);
    };
    descriptor.Integration = []() -> GameEngine::IVCSIntegration& { return integration; };
    descriptor.Initialize = [](const std::filesystem::path&, GameEngine::VCSStatusPollHost&, std::function<void()>) {
        integration.Repository = true;
        return true;
    };
    ed::EditorVcsProviderRegistry::Get().RegisterProvider(std::move(descriptor));

    JobSystem::WorkStealingThreadPool pool{2};
    {
        std::promise<void> started;
        std::promise<void> release;
        std::future<void> released = release.get_future();
        std::atomic<bool> observedCancel{false};

        GameEngine::EditorVersionControlService service(pool);
        ed::VcsRemoteOperationRunner* const runner = ed::EditorVcsProviderRegistry::Get().RemoteOperationRunner();
        ASSERT_NE(runner, nullptr);
        service.NotifyProvidersReady();
        service.InitializeForProject(root);
        const int shutdownsBeforeTest = integration.ShutdownCount.load();

        std::promise<void> shutdownEntered;
        std::future<void> shuttingDown;
        struct ReleaseOnExit
        {
            std::promise<void>& Promise;
            bool Released = false;
            void Release()
            {
                if (!Released)
                {
                    Released = true;
                    Promise.set_value();
                }
            }
            ~ReleaseOnExit() { Release(); }
        } releaseGuard{release};

        ed::VcsRemoteOperationRequest request;
        request.ProviderName = "TestRemote";
        request.ActionLabel = "Push";
        request.ProgressLabel = "Pushing";
        request.Execute = [&started, &released, &observedCancel](const std::atomic<bool>& cancelFlag) {
            integration.RemoteJobRunning.store(true, std::memory_order_release);
            started.set_value();
            released.wait();
            observedCancel.store(cancelFlag.load(std::memory_order_acquire), std::memory_order_release);
            integration.RemoteJobRunning.store(false, std::memory_order_release);
            return GameEngine::VCSOperationResult{
                observedCancel.load() ? GameEngine::VCSOperationOutcome::Canceled
                                      : GameEngine::VCSOperationOutcome::Failed,
                {}};
        };
        ASSERT_TRUE(ed::RunVcsRemoteOperation(std::move(request)));
        ASSERT_EQ(started.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

        shuttingDown = std::async(std::launch::async, [&service, &shutdownEntered]() {
            shutdownEntered.set_value();
            service.Shutdown();
        });
        ASSERT_EQ(shutdownEntered.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

        const auto cancelDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!runner->GetStatus().Canceling && std::chrono::steady_clock::now() < cancelDeadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ASSERT_TRUE(runner->GetStatus().Canceling) << "Shutdown did not signal cancel in time";

        EXPECT_EQ(shuttingDown.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout)
            << "Shutdown returned while the remote operation was still running";
        EXPECT_EQ(integration.ShutdownCount.load(), shutdownsBeforeTest)
            << "provider Shutdown() ran before the remote operation exited";

        releaseGuard.Release();
        ASSERT_EQ(shuttingDown.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        EXPECT_TRUE(observedCancel.load()) << "Shutdown must cancel an in-flight remote operation";
        EXPECT_FALSE(runner->GetStatus().Running);
        EXPECT_GT(integration.ShutdownCount.load(), shutdownsBeforeTest);
        EXPECT_FALSE(integration.ShutdownSawRunningRemoteJob.load())
            << "remote operation must finish before provider Shutdown() runs";
    }
    EXPECT_EQ(ed::EditorVcsProviderRegistry::Get().RemoteOperationRunner(), nullptr);
}

// The jobs of the active scene read the provider, so the provider shuts down after them.
TEST(EditorVcsSubscriptionLifetime, ShutdownEndsTheSceneJobBeforeProviderShutdown)
{
    const std::filesystem::path root = MakeSubscriptionWorkspace("sceneShutdown", ".sceneShutdownMarker");
    const std::filesystem::path scenePath = root / "Main.scene";
    std::ofstream(scenePath) << "[scene name=\"Main\" version=1]\n";

    static ShutdownOrderIntegration integration;
    integration.Reset();
    std::promise<void> started;
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();

    ed::EditorVcsProviderDescriptor descriptor;
    descriptor.TypeId = "vcsSubscriptionTest.sceneShutdown";
    descriptor.DisplayName = "TestScene";
    descriptor.DetectionOrder = 0;
    descriptor.Detect = [](const std::filesystem::path& p) { return std::filesystem::is_directory(p / ".sceneShutdownMarker"); };
    descriptor.Integration = []() -> GameEngine::IVCSIntegration& { return integration; };
    descriptor.Initialize = [](const std::filesystem::path&, GameEngine::VCSStatusPollHost&, std::function<void()>) {
        integration.Repository = true;
        return true;
    };
    descriptor.GetBaseContent = [&started, released](const std::filesystem::path&) -> std::optional<std::string> {
        integration.RemoteJobRunning.store(true, std::memory_order_release);
        started.set_value();
        released.wait();
        integration.RemoteJobRunning.store(false, std::memory_order_release);
        return std::nullopt;
    };
    integration.Repository = false;
    ed::EditorVcsProviderRegistry::Get().RegisterProvider(std::move(descriptor));

    JobSystem::WorkStealingThreadPool pool{2};
    GameEngine::EditorVersionControlService service(pool);
    service.NotifyProvidersReady();
    service.InitializeForProject(root);
    service.Scene().SetScenePathProvider([&scenePath]() { return &scenePath; });
    service.PumpDeferredWork();
    ASSERT_EQ(started.get_future().wait_for(std::chrono::seconds(30)), std::future_status::ready);

    std::future<void> shuttingDown = std::async(std::launch::async, [&service]() { service.Shutdown(); });
    EXPECT_EQ(shuttingDown.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout)
        << "Shutdown returned while a scene job read the provider";
    release.set_value();
    shuttingDown.get();
    EXPECT_FALSE(integration.ShutdownSawRunningRemoteJob.load()) << "the provider shut down under a scene job";
    EXPECT_FALSE(integration.Repository);
}

TEST(EditorVcsSubscriptionLifetime, PumpDeferredWorkCancelsAndWaitsForInFlightRemoteOperationBeforeReplacedProviderShutdown)
{
    const std::filesystem::path root = MakeSubscriptionWorkspace("remoteReplace", ".remoteReplaceMarker");

    static ShutdownOrderIntegration initialIntegration;
    static ShutdownOrderIntegration replacementIntegration;
    initialIntegration.Reset();
    replacementIntegration.Reset();

    auto makeDescriptor = [](ShutdownOrderIntegration& target) {
        ed::EditorVcsProviderDescriptor descriptor;
        descriptor.TypeId = "vcsSubscriptionTest.remoteReplace";
        descriptor.DisplayName = "TestRemoteReplace";
        descriptor.DetectionOrder = 0;
        descriptor.Detect = [](const std::filesystem::path& p) {
            std::error_code ec;
            return std::filesystem::is_directory(p / ".remoteReplaceMarker", ec);
        };
        descriptor.Integration = [&target]() -> GameEngine::IVCSIntegration& { return target; };
        descriptor.Initialize = [&target](const std::filesystem::path&, GameEngine::VCSStatusPollHost&,
                                          std::function<void()>) {
            target.Repository = true;
            return true;
        };
        return descriptor;
    };

    ed::EditorVcsProviderRegistry::Get().RegisterProvider(makeDescriptor(initialIntegration));

    JobSystem::WorkStealingThreadPool pool{2};
    {
        std::promise<void> started;
        std::promise<void> release;
        std::future<void> released = release.get_future();
        std::atomic<bool> observedCancel{false};

        GameEngine::EditorVersionControlService service(pool);
        ed::VcsRemoteOperationRunner* const runner = ed::EditorVcsProviderRegistry::Get().RemoteOperationRunner();
        ASSERT_NE(runner, nullptr);
        service.NotifyProvidersReady();
        service.InitializeForProject(root);
        const int shutdownsBeforeReplace = initialIntegration.ShutdownCount.load();

        std::promise<void> pumpEntered;
        std::future<void> pumping;
        struct ReleaseOnExit
        {
            std::promise<void>& Promise;
            bool Released = false;
            void Release()
            {
                if (!Released)
                {
                    Released = true;
                    Promise.set_value();
                }
            }
            ~ReleaseOnExit() { Release(); }
        } releaseGuard{release};

        ed::VcsRemoteOperationRequest request;
        request.ProviderName = "TestRemoteReplace";
        request.ActionLabel = "Push";
        request.ProgressLabel = "Pushing";
        request.Execute = [&started, &released, &observedCancel](const std::atomic<bool>& cancelFlag) {
            initialIntegration.RemoteJobRunning.store(true, std::memory_order_release);
            started.set_value();
            released.wait();
            observedCancel.store(cancelFlag.load(std::memory_order_acquire), std::memory_order_release);
            initialIntegration.RemoteJobRunning.store(false, std::memory_order_release);
            return GameEngine::VCSOperationResult{
                observedCancel.load() ? GameEngine::VCSOperationOutcome::Canceled
                                      : GameEngine::VCSOperationOutcome::Failed,
                {}};
        };
        ASSERT_TRUE(ed::RunVcsRemoteOperation(std::move(request)));
        ASSERT_EQ(started.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

        // Re-registering the same TypeId queues the previous integration for disconnect on PumpDeferredWork.
        ed::EditorVcsProviderRegistry::Get().RegisterProvider(makeDescriptor(replacementIntegration));

        pumping = std::async(std::launch::async, [&service, &pumpEntered]() {
            pumpEntered.set_value();
            service.PumpDeferredWork();
        });
        ASSERT_EQ(pumpEntered.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

        const auto cancelDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!runner->GetStatus().Canceling && std::chrono::steady_clock::now() < cancelDeadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ASSERT_TRUE(runner->GetStatus().Canceling) << "PumpDeferredWork did not signal cancel in time";

        EXPECT_EQ(pumping.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout)
            << "PumpDeferredWork returned while the remote operation was still running";
        EXPECT_EQ(initialIntegration.ShutdownCount.load(), shutdownsBeforeReplace)
            << "replaced integration Shutdown() ran before the remote operation exited";

        releaseGuard.Release();
        ASSERT_EQ(pumping.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        EXPECT_TRUE(observedCancel.load()) << "PumpDeferredWork must cancel an in-flight remote operation";
        EXPECT_FALSE(runner->GetStatus().Running);
        EXPECT_GT(initialIntegration.ShutdownCount.load(), shutdownsBeforeReplace);
        EXPECT_FALSE(initialIntegration.ShutdownSawRunningRemoteJob.load())
            << "remote operation must finish before replaced integration Shutdown() runs";
    }
    EXPECT_EQ(ed::EditorVcsProviderRegistry::Get().RemoteOperationRunner(), nullptr);
}
