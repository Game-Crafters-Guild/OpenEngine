// The device reads its fault injection from the environment only when its host allows it
// (DeviceDesc::allowFaultInjectionFromEnvironment). An exported game never allows it, so
// a game ignores the GE_VK_FORCE_* variables. Pure checks: no device is created.

#include "Source/Vulkan/VulkanFaultInjection.h"

#include "Rendering/Core/Device.h"
#include "ScopedEnvVar.h"

#include <gtest/gtest.h>

using namespace GameEngine::Rendering;
using GameEngine::Rendering::Tests::ScopedEnvVar;

namespace
{

// The variables the device reads, each set to a value that turns its injection on.
// GE_VK_FORCE_GPU_HANG stays unset: a test process never arms a real GPU hang.
struct AllFaultVariablesSet
{
    ScopedEnvVar DeviceLost{"GE_VK_FORCE_DEVICE_LOST", "3"};
    ScopedEnvVar BeginFrameTimeout{"GE_VK_FORCE_BEGINFRAME_TIMEOUT", "4:2"};
    ScopedEnvVar AcquireSuboptimal{"GE_VK_FORCE_ACQUIRE_SUBOPTIMAL", "6"};
    ScopedEnvVar ImageViewFailure{"GE_VK_FORCE_IMAGE_VIEW_FAILURE", "FailingView"};
    ScopedEnvVar SwapchainCreateFailure{"GE_VK_FORCE_SWAPCHAIN_CREATE_FAILURE", "1"};
    ScopedEnvVar AcquireTimeout{"GE_VK_FORCE_ACQUIRE_TIMEOUT", "7"};
    ScopedEnvVar ZeroSurfaceSize{"GE_VK_FORCE_ZERO_SURFACE_SIZE", "2"};
};

} // namespace

TEST(FaultInjectionFromEnv, DefaultDeviceDescriptionIgnoresEveryVariable)
{
    const AllFaultVariablesSet variables;
    const DeviceDesc desc{};
    ASSERT_FALSE(desc.allowFaultInjectionFromEnvironment);

    const VulkanFaultInjection config = FaultInjectionFromEnv(desc);

    EXPECT_FALSE(config.Active());
    EXPECT_EQ(config.lostMode, VulkanFaultInjection::LostMode::None);
    EXPECT_FALSE(config.timeoutEnabled);
    EXPECT_EQ(config.acquireSuboptimalEvery, 0u);
    EXPECT_TRUE(config.imageViewFailureName.empty());
    EXPECT_FALSE(config.swapchainCreateFailure);
    EXPECT_EQ(config.acquireTimeoutAt, 0u);
    EXPECT_FALSE(config.ShouldForceZeroSurfaceSize(1u));
}

TEST(FaultInjectionFromEnv, AllowedDeviceDescriptionReadsEveryVariable)
{
    const AllFaultVariablesSet variables;
    DeviceDesc desc{};
    desc.allowFaultInjectionFromEnvironment = true;

    const VulkanFaultInjection config = FaultInjectionFromEnv(desc);

    EXPECT_TRUE(config.Active());
    EXPECT_EQ(config.lostMode, VulkanFaultInjection::LostMode::AtFrame);
    EXPECT_EQ(config.lostTarget, 3u);
    EXPECT_TRUE(config.timeoutEnabled);
    EXPECT_EQ(config.timeoutFrame, 4u);
    EXPECT_EQ(config.timeoutFrames, 2u);
    EXPECT_EQ(config.acquireSuboptimalEvery, 6u);
    EXPECT_EQ(config.imageViewFailureName, "FailingView");
    EXPECT_TRUE(config.swapchainCreateFailure);
    EXPECT_EQ(config.acquireTimeoutAt, 7u);
    EXPECT_TRUE(config.ShouldForceZeroSurfaceSize(2u));
    EXPECT_FALSE(config.ShouldForceZeroSurfaceSize(3u));
}

// "idle:<N>" arms the loss at the first global idle wait at or after frame N, and at no
// submit. A text that is not an ordinal above 0 leaves the injection off.
TEST(FaultInjectionFromEnv, IdleFormArmsTheIdleWaitFromItsFrame)
{
    const VulkanFaultInjection config = ParseFaultInjection("idle:2", nullptr);

    EXPECT_EQ(config.lostMode, VulkanFaultInjection::LostMode::AtIdleWait);
    EXPECT_FALSE(config.ShouldForceLostAtIdleWait(1u));
    EXPECT_TRUE(config.ShouldForceLostAtIdleWait(2u));
    EXPECT_TRUE(config.ShouldForceLostAtIdleWait(3u));
    EXPECT_FALSE(config.ShouldForceLostAtFrame(2u));
    EXPECT_FALSE(config.ShouldForceLostAtSubmit(2u));
    for (const char* text : {"idle:0", "idle:", "idle:x", "idle:2x"})
        EXPECT_FALSE(ParseFaultInjection(text, nullptr).Active()) << text;
}
