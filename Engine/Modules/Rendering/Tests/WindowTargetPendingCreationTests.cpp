// A dispatched CreateAndActivateWindowTarget returns before vkCreateSwapchainKHR ends; the
// pending target is active with a valid format and size. The device adopts the swapchain at
// BeginFrame or at a window-target change. Adoptions are counted from the "Created" log line.
// The same hidden-window device also presents frames to two window targets in turn.

#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Tests/ScopedEnvVar.h"

#include <gtest/gtest.h>

#if defined(HAVE_GLFW)
#include <GLFW/glfw3.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{
#if defined(HAVE_GLFW)
constexpr uint32_t kWindowWidth = 320;
constexpr uint32_t kWindowHeight = 200;
constexpr int kFrames = 3;
constexpr int kAttemptsPerFrame = 4;

// Holds the job a CreateAndActivateWindowTarget dispatched, so the test decides when and where it runs.
struct HeldJob
{
    std::function<void()> Job;
    std::thread::id CallerThread;
    std::thread::id JobThread;

    IDevice::WindowTargetJobDispatch Dispatch()
    {
        return [this](std::function<void()> job)
        {
            CallerThread = std::this_thread::get_id();
            Job = std::move(job);
        };
    }

    // Runs the held job on a worker thread; Join waits for it.
    std::thread RunOnWorker()
    {
        return std::thread(
            [this]()
            {
                JobThread = std::this_thread::get_id();
                Job();
            });
    }
};

// Runs the held job when `release` is set, or after `watchdog` if it is never set.
void RunHeldJobWhenReleased(HeldJob& held, const std::atomic<bool>& release, std::chrono::milliseconds watchdog)
{
    constexpr std::chrono::milliseconds kPoll{10};
    const auto deadline = std::chrono::steady_clock::now() + watchdog;
    while (!release.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(kPoll);
    held.Job();
}

int CountCreatedLines(const std::atomic<int>& created)
{
    // Delivery to sinks is asynchronous; the flush makes the count current.
    Logger::Log::Flush();
    return created.load();
}

void SubmitEmptyGraphicsList(IDevice& dev)
{
    auto cl = dev.CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_NE(cl, nullptr);
    cl->Begin();
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    dev.ExecuteCommandLists(lists);
}

void RunFrames(IDevice& dev)
{
    int presented = 0;
    for (int frame = 0; frame < kFrames * 4 && presented < kFrames; ++frame)
    {
        // An acquire that times out under load skips the frame; the next one draws.
        if (!dev.BeginFrame())
            continue;
        SubmitEmptyGraphicsList(dev);
        dev.Present();
        ++presented;
    }
    EXPECT_EQ(presented, kFrames) << "the adopted swapchain did not present";
}

// Presents one frame on the active target. An acquire that times out under load skips
// the frame, so the frame is tried again. Returns false when no frame began.
bool PresentOneFrame(IDevice& dev)
{
    for (int attempt = 0; attempt < kAttemptsPerFrame; ++attempt)
    {
        if (!dev.BeginFrame())
            continue;
        SubmitEmptyGraphicsList(dev);
        dev.Present();
        return true;
    }
    return false;
}

// A window target and the frame index the test expects it to report.
struct TargetFrameSlot
{
    WindowTargetHandle Target;
    uint32_t ExpectedFrameIndex = 0;
};

// Presents one frame on the active target. The frame index of the active target moves one
// slot, and every other target keeps its frame index.
void PresentOnActiveTargetAndCheckFrameIndices(IDevice& dev, std::vector<TargetFrameSlot>& targets, const std::string& step)
{
    const uint64_t activeId = dev.GetActiveWindowTarget().id;
    const auto active = std::find_if(targets.begin(), targets.end(),
                                     [activeId](const TargetFrameSlot& slot) { return slot.Target.id == activeId; });
    ASSERT_NE(active, targets.end()) << step << ": the active target is not a target of the test";
    ASSERT_TRUE(PresentOneFrame(dev)) << step << ": no frame began on target " << activeId;
    active->ExpectedFrameIndex = (active->ExpectedFrameIndex + 1) % dev.GetFramesInFlight();
    for (const TargetFrameSlot& slot : targets)
    {
        EXPECT_EQ(dev.GetFrameIndexForWindowTarget(slot.Target), slot.ExpectedFrameIndex)
            << step << ": target " << slot.Target.id << (slot.Target.id == activeId ? " (active)" : " (inactive)");
    }
}

// One hidden window and one Vulkan device with the validation layer, and a log
// capture of the swapchain adoptions.
class PendingCreationFixture
{
  public:
    bool Start()
    {
        Logger::Log::Initialize({Logger::LogLevel::Info});
        auto sink = std::make_unique<Logger::CallbackSink>();
        m_Sink = sink.get();
        m_CallbackId = m_Sink->RegisterCallback(
            [created = m_Created](const Logger::LogMessage& msg)
            {
                if (msg.Message.find("VulkanDevice: Created window swapchain") != std::string::npos)
                    created->fetch_add(1);
            });
        Logger::Log::AddSink(std::move(sink));

        if (glfwInit() != GLFW_TRUE)
            return false;
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        m_Window = glfwCreateWindow((int)kWindowWidth, (int)kWindowHeight, "PendingCreation", nullptr, nullptr);
        if (!m_Window)
            return false;
        // The window size is in screen points. The swapchain size is in pixels, so the tests use the framebuffer size,
        // as the runtime host does. On a high-density display it is larger than the window size.
        int fbWidth = 0;
        int fbHeight = 0;
        glfwGetFramebufferSize(m_Window, &fbWidth, &fbHeight);
        if (fbWidth <= 0 || fbHeight <= 0)
            return false;
        m_Width = static_cast<uint32_t>(fbWidth);
        m_Height = static_cast<uint32_t>(fbHeight);

        DeviceDesc desc{};
        desc.preferredAPI = GraphicsAPI::Vulkan;
        desc.enableDynamicRendering = true;
        desc.enableDebugLayer = true;
        desc.allowFaultInjectionFromEnvironment = true;
        m_Device = DeviceFactory::CreateDevice(desc);
        if (!m_Device || !m_Device->Initialize(desc))
        {
            m_Device.reset();
            return false;
        }
        ::testing::Test::RecordProperty("validationLayerActive", ValidationActive() ? "true" : "false");
        return true;
    }

    ~PendingCreationFixture()
    {
        if (m_Device)
            m_Device->Shutdown();
        m_Device.reset();
        if (m_Sink)
            m_Sink->UnregisterCallback(m_CallbackId);
        if (m_Window)
            glfwDestroyWindow(m_Window);
        glfwTerminate();
    }

    IDevice& Device() { return *m_Device; }
    GLFWwindow* Window() const { return m_Window; }
    // The window's framebuffer size in pixels.
    uint32_t Width() const { return m_Width; }
    uint32_t Height() const { return m_Height; }
    int Created() const { return CountCreatedLines(*m_Created); }
    bool ValidationActive() const { return m_Device->GetValidationStats().Enabled; }

  private:
    std::shared_ptr<std::atomic<int>> m_Created = std::make_shared<std::atomic<int>>(0);
    Logger::CallbackSink* m_Sink = nullptr;
    uint64_t m_CallbackId = 0;
    GLFWwindow* m_Window = nullptr;
    uint32_t m_Width = 0;
    uint32_t m_Height = 0;
    std::unique_ptr<IDevice> m_Device;
};
#endif // HAVE_GLFW
} // namespace

TEST(WindowTargetPendingCreation, SwapchainIsCreatedOnTheDispatchedJobAndAdoptedAtTheFirstFrame)
{
#if !defined(HAVE_GLFW)
    GTEST_SKIP() << "GLFW not available on this build agent";
#else
    PendingCreationFixture fixture;
    if (!fixture.Start())
        GTEST_SKIP() << "No window or Vulkan device available on this agent";
    IDevice& dev = fixture.Device();

    HeldJob held;
    WindowTargetHandle target{};
    ASSERT_TRUE(dev.CreateAndActivateWindowTarget(fixture.Window(), fixture.Width(), fixture.Height(), &target, held.Dispatch()));
    ASSERT_TRUE(target.IsValid());
    ASSERT_TRUE(held.Job) << "CreateAndActivateWindowTarget created the swapchain on the calling thread, not on the dispatch";
    EXPECT_EQ(held.CallerThread, std::this_thread::get_id());

    // Pending: the job has not run, and the target already answers as the active one.
    EXPECT_EQ(dev.GetActiveWindowTarget().id, target.id);
    EXPECT_NE(dev.GetSwapchainTextureFormat(), TextureFormat::Unknown);
    uint32_t width = 0;
    uint32_t height = 0;
    EXPECT_TRUE(dev.GetWindowTargetSize(target, width, height));
    EXPECT_EQ(width, fixture.Width());
    EXPECT_EQ(height, fixture.Height());
    EXPECT_FALSE(dev.HasWindowTargetCreationFailed(target));
    EXPECT_EQ(fixture.Created(), 0) << "the swapchain was adopted before the job ran";

    std::thread worker = held.RunOnWorker();
    worker.join();
    EXPECT_NE(held.JobThread, held.CallerThread);
    EXPECT_EQ(fixture.Created(), 0) << "the job adopted the swapchain; only the owner thread may";

    RunFrames(dev);
    EXPECT_EQ(fixture.Created(), 1) << "the first frame did not adopt the swapchain exactly once";
    EXPECT_FALSE(dev.HasWindowTargetCreationFailed(target));
    if (!fixture.ValidationActive())
        GTEST_SKIP() << "validation layer not present: the frames are asserted, the validation error check is unavailable";
    EXPECT_EQ(dev.GetValidationStats().ErrorCount, 0u);
#endif
}

// A resize during the pending creation applies to the adopted swapchain: the
// recreate waits for the job, adopts its swapchain, then recreates it.
TEST(WindowTargetPendingCreation, RecreateDuringThePendingCreationAdoptsFirstThenRecreates)
{
#if !defined(HAVE_GLFW)
    GTEST_SKIP() << "GLFW not available on this build agent";
#else
    PendingCreationFixture fixture;
    if (!fixture.Start())
        GTEST_SKIP() << "No window or Vulkan device available on this agent";
    IDevice& dev = fixture.Device();

    HeldJob held;
    WindowTargetHandle target{};
    ASSERT_TRUE(dev.CreateAndActivateWindowTarget(fixture.Window(), fixture.Width(), fixture.Height(), &target, held.Dispatch()));
    ASSERT_TRUE(target.IsValid());
    ASSERT_TRUE(held.Job) << "CreateAndActivateWindowTarget created the swapchain on the calling thread, not on the dispatch";

    // The recreate waits for the job without a limit, so the job runs on its worker first.
    std::thread worker = held.RunOnWorker();
    EXPECT_TRUE(dev.RecreateWindowTargetSwapchain(target, fixture.Width(), fixture.Height()));
    worker.join();
    EXPECT_EQ(fixture.Created(), 2) << "the recreate did not adopt the pending swapchain and then recreate it";

    RunFrames(dev);
    EXPECT_EQ(fixture.Created(), 2) << "a frame after the recreate created another swapchain";
    if (!fixture.ValidationActive())
        GTEST_SKIP() << "validation layer not present: the frames are asserted, the validation error check is unavailable";
    EXPECT_EQ(dev.GetValidationStats().ErrorCount, 0u);
#endif
}

// BeginFrame waits a bounded time for a job that has not ended, then skips the frame
// so the caller pumps its messages. The job is held past the bound; a watchdog runs it
// if BeginFrame waits without a limit.
TEST(WindowTargetPendingCreation, BeginFrameSkipsTheFrameWhenTheJobRunsPastTheBound)
{
#if !defined(HAVE_GLFW)
    GTEST_SKIP() << "GLFW not available on this build agent";
#else
    // kAtLeastTheFrameWait is below the device's 1500 ms frame wait; kWatchdog is far above it.
    constexpr std::chrono::milliseconds kAtLeastTheFrameWait{1000};
    constexpr std::chrono::milliseconds kWatchdog{6000};

    PendingCreationFixture fixture;
    if (!fixture.Start())
        GTEST_SKIP() << "No window or Vulkan device available on this agent";
    IDevice& dev = fixture.Device();

    HeldJob held;
    WindowTargetHandle target{};
    ASSERT_TRUE(dev.CreateAndActivateWindowTarget(fixture.Window(), fixture.Width(), fixture.Height(), &target, held.Dispatch()));
    ASSERT_TRUE(held.Job) << "CreateAndActivateWindowTarget created the swapchain on the calling thread, not on the dispatch";

    std::atomic<bool> release{false};
    std::thread watchdog(RunHeldJobWhenReleased, std::ref(held), std::cref(release), kWatchdog);

    const auto frameBegin = std::chrono::steady_clock::now();
    const bool frameBegun = dev.BeginFrame();
    const auto frameWait = std::chrono::steady_clock::now() - frameBegin;
    release.store(true);
    watchdog.join();
    if (frameBegun)
    {
        // Close the wrongly begun frame, so the next acquire is valid and the failure reports cleanly.
        SubmitEmptyGraphicsList(dev);
        dev.Present();
    }

    EXPECT_FALSE(frameBegun) << "BeginFrame acquired while the swapchain job was held";
    EXPECT_GE(frameWait, kAtLeastTheFrameWait) << "BeginFrame did not wait for the job";
    EXPECT_LT(frameWait, kWatchdog) << "BeginFrame waited for the job without a limit";
    EXPECT_FALSE(dev.HasWindowTargetCreationFailed(target)) << "a skipped frame marked the pending creation failed";
    EXPECT_EQ(fixture.Created(), 0) << "the skipped frame adopted a swapchain";

    RunFrames(dev);
    EXPECT_EQ(fixture.Created(), 1) << "the frames after the job did not adopt the swapchain exactly once";
    if (!fixture.ValidationActive())
        GTEST_SKIP() << "validation layer not present: the frames are asserted, the validation error check is unavailable";
    EXPECT_EQ(dev.GetValidationStats().ErrorCount, 0u);
#endif
}

// The fault injection fails the job's swapchain create on every driver. BeginFrame stops the
// start, destroys the target and records it as failed.
TEST(WindowTargetPendingCreation, FailedJobMakesBeginFrameFailAndMarksTheTarget)
{
#if !defined(HAVE_GLFW)
    GTEST_SKIP() << "GLFW not available on this build agent";
#else
    // The device reads the fault injection once, at Initialize.
    const Tests::ScopedEnvVar failSwapchainCreate("GE_VK_FORCE_SWAPCHAIN_CREATE_FAILURE", "1");
    PendingCreationFixture fixture;
    if (!fixture.Start())
        GTEST_SKIP() << "No window or Vulkan device available on this agent";
    IDevice& dev = fixture.Device();

    HeldJob held;
    WindowTargetHandle target{};
    ASSERT_TRUE(dev.CreateAndActivateWindowTarget(fixture.Window(), fixture.Width(), fixture.Height(), &target, held.Dispatch()));
    ASSERT_TRUE(held.Job) << "CreateAndActivateWindowTarget created the swapchain on the calling thread, not on the dispatch";

    std::thread worker = held.RunOnWorker();
    worker.join();

    EXPECT_FALSE(dev.BeginFrame()) << "BeginFrame acquired after the swapchain job failed";
    EXPECT_TRUE(dev.HasWindowTargetCreationFailed(target));
    EXPECT_FALSE(dev.GetActiveWindowTarget().IsValid()) << "the failed target is still active";
    EXPECT_EQ(fixture.Created(), 0) << "the failed job adopted a swapchain";
    // At device destruction the validation layer reports each object the failure arm did not destroy.
    dev.Shutdown();
    if (!fixture.ValidationActive())
        GTEST_SKIP() << "validation layer not present: the failure arm is asserted, the leak check is unavailable";
    EXPECT_EQ(dev.GetValidationStats().ErrorCount, 0u);
#endif
}

// The fault injection fails the synchronous swapchain create too: without a dispatch the create returns false.
TEST(WindowTargetPendingCreation, ForcedFailureFailsTheSynchronousCreate)
{
#if !defined(HAVE_GLFW)
    GTEST_SKIP() << "GLFW not available on this build agent";
#else
    const Tests::ScopedEnvVar failSwapchainCreate("GE_VK_FORCE_SWAPCHAIN_CREATE_FAILURE", "1");
    PendingCreationFixture fixture;
    if (!fixture.Start())
        GTEST_SKIP() << "No window or Vulkan device available on this agent";
    IDevice& dev = fixture.Device();

    EXPECT_FALSE(dev.CreateAndActivateWindowTarget(fixture.Window(), fixture.Width(), fixture.Height()));
    EXPECT_FALSE(dev.GetActiveWindowTarget().IsValid()) << "the failed target is still active";
    EXPECT_EQ(fixture.Created(), 0) << "the forced failure created a swapchain";
    dev.Shutdown();
    if (!fixture.ValidationActive())
        GTEST_SKIP() << "validation layer not present: the failed create is asserted, the leak check is unavailable";
    EXPECT_EQ(dev.GetValidationStats().ErrorCount, 0u);
#endif
}

// An editor with two windows activates each window target in turn, begins a frame and presents.
// A present moves the frame index of the active target only. Each target keeps its index across
// the switches and across a destroy of the active target, which activates the remaining target.
TEST(WindowTargetPresentInTurn, EachTargetKeepsItsOwnFrameIndexAcrossSwitchesAndADestroy)
{
#if !defined(HAVE_GLFW)
    GTEST_SKIP() << "GLFW not available on this build agent";
#else
    constexpr int kRounds = 3;

    PendingCreationFixture fixture;
    if (!fixture.Start())
        GTEST_SKIP() << "No window or Vulkan device available on this agent";
    IDevice& dev = fixture.Device();

    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    // The second window has the size of the first, so the fixture's framebuffer size is the size of both.
    GLFWwindow* secondWindow = glfwCreateWindow((int)kWindowWidth, (int)kWindowHeight, "PresentInTurn", nullptr, nullptr);
    ASSERT_NE(secondWindow, nullptr);

    std::vector<TargetFrameSlot> targets(1);
    ASSERT_TRUE(dev.CreateAndActivateWindowTarget(fixture.Window(), fixture.Width(), fixture.Height(), &targets[0].Target));
    targets[0].ExpectedFrameIndex = dev.GetFrameIndexForWindowTarget(targets[0].Target);
    // The first target presents one frame before the second exists. With three frame slots, its index then stays one or
    // two slots ahead of the index of the second target, so an index stored in the wrong target's entry is seen.
    ASSERT_NO_FATAL_FAILURE(PresentOnActiveTargetAndCheckFrameIndices(dev, targets, "first target alone"));

    TargetFrameSlot& second = targets.emplace_back();
    ASSERT_TRUE(dev.CreateAndActivateWindowTarget(secondWindow, fixture.Width(), fixture.Height(), &second.Target));
    second.ExpectedFrameIndex = dev.GetFrameIndexForWindowTarget(second.Target);
    ASSERT_NE(targets[0].ExpectedFrameIndex, second.ExpectedFrameIndex)
        << "the two targets report the same frame index, so the checks below cannot tell their entries apart";
    const WindowTargetHandle firstTarget = targets[0].Target;
    const WindowTargetHandle secondTarget = second.Target;

    for (int round = 0; round < kRounds; ++round)
    {
        const std::string step = "round " + std::to_string(round);
        ASSERT_TRUE(dev.SetActiveWindowTarget(firstTarget));
        ASSERT_NO_FATAL_FAILURE(PresentOnActiveTargetAndCheckFrameIndices(dev, targets, step + ", first target"));
        ASSERT_TRUE(dev.SetActiveWindowTarget(secondTarget));
        ASSERT_NO_FATAL_FAILURE(PresentOnActiveTargetAndCheckFrameIndices(dev, targets, step + ", second target"));
    }

    ASSERT_TRUE(dev.SetActiveWindowTarget(firstTarget));
    ASSERT_NO_FATAL_FAILURE(PresentOnActiveTargetAndCheckFrameIndices(dev, targets, "after a switch"));

    ASSERT_TRUE(dev.DestroyWindowTarget(firstTarget));
    targets.erase(targets.begin());
    ASSERT_EQ(dev.GetActiveWindowTarget().id, secondTarget.id) << "the destroy did not activate the remaining target";
    ASSERT_NO_FATAL_FAILURE(PresentOnActiveTargetAndCheckFrameIndices(dev, targets, "after the destroy"));

    EXPECT_TRUE(dev.DestroyWindowTarget(secondTarget));
    // At device destruction the validation layer reports each object that a target did not destroy.
    dev.Shutdown();
    glfwDestroyWindow(secondWindow);
    if (!fixture.ValidationActive())
        GTEST_SKIP() << "validation layer not present: the frame indices are asserted, the validation error check is unavailable";
    EXPECT_EQ(dev.GetValidationStats().ErrorCount, 0u);
#endif
}
