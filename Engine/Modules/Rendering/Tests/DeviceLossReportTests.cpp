// What a device loss reports. A global idle wait that reads the loss latches it and logs it once, as a
// submit does. With GE_VK_GPU_CHECKPOINTS the driver's address-binding report names the objects that hold or
// held a fault address.
//
// The GPU tests skip ONLY without a Vulkan device. Injected losses rewrite a result code (no GPU fault).

#include "Source/Vulkan/VulkanDevice/VulkanDevice.h"

#include "Source/Core/GpuAddressBindingRecord.h"

#include "LogCapture.h"
#include "ScopedEnvVar.h"

#include "Logger/Logger.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using GameEngine::Rendering::Tests::ScopedEnvVar;

namespace
{

constexpr std::string_view kCaptureSentinel = "DeviceLossReportTests: capture live";

std::unique_ptr<IDevice> MakeHeadlessDevice()
{
    // Unscoped on purpose: every device of this process is headless.
    GameEngine::Rendering::Tests::SetEnvVar("GE_HEADLESS_TEST", "1");
    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableDynamicRendering = true;
    desc.allowFaultInjectionFromEnvironment = true;
    auto device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        return nullptr;
    return device;
}

// BeginFrame, one empty graphics submit, Present.
void RunOneFrame(IDevice& device)
{
    device.TickDeviceRecovery();
    if (!device.BeginFrame())
        return;
    auto list = device.CreateCommandList(IDevice::QueueType::Graphics);
    if (list)
    {
        list->Begin();
        list->End();
        std::vector<CommandList*> lists{list.get()};
        device.ExecuteCommandLists(lists);
    }
    device.Present();
}

size_t CountLinesContaining(const std::vector<std::string>& lines, std::string_view text)
{
    return static_cast<size_t>(std::count_if(lines.begin(), lines.end(), [text](const std::string& line)
                                              { return line.find(text) != std::string::npos; }));
}

} // namespace

// GE_VK_FORCE_DEVICE_LOST=idle:1 rewrites the result of the first global idle wait after frame 1 to a
// loss. The device latches Lost at that wait, not at a later submit, and states the loss in one error line.
TEST(DeviceLossReport, AnIdleWaitThatReadsALossMarksTheDeviceLostAndLogsItOnce)
{
    const ScopedEnvVar forcedLoss("GE_VK_FORCE_DEVICE_LOST", "idle:1");
    const std::unique_ptr<IDevice> device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device available";
    ASSERT_EQ(device->GetDeviceHealth(), DeviceHealth::Healthy) << "an idle wait before frame 1 took the injection";

    std::vector<std::string> errors;
    {
        GameEngine::TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        Logger::Log::Error("{}", kCaptureSentinel);
        RunOneFrame(*device);
        device->WaitForIdle();
        EXPECT_EQ(device->GetDeviceHealth(), DeviceHealth::Lost) << "the idle wait did not mark the device lost";
        device->WaitForIdle();
        Logger::Log::Flush();
    }
    ASSERT_EQ(CountLinesContaining(errors, kCaptureSentinel), 1u) << "the error capture was not live";
    EXPECT_EQ(CountLinesContaining(errors, "device lost observed at global idle wait"), 1u)
        << "the loss must be stated once, at the idle wait that read it";
    device->Shutdown();
}

// Without GE_VK_GPU_CHECKPOINTS the device keeps no address record, and a loss report says how to get one.
TEST(DeviceLossReport, WithoutTheCheckpointSwitchTheDeviceKeepsNoAddressRecord)
{
    const ScopedEnvVar checkpoints("GE_VK_GPU_CHECKPOINTS", nullptr);
    const std::unique_ptr<IDevice> device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device available";
    const auto* vulkan = dynamic_cast<const VulkanDevice*>(device.get());
    ASSERT_NE(vulkan, nullptr);

    EXPECT_EQ(vulkan->DebugAddressBindingRecord(), nullptr);
    const DeviceFaultAddressRange fault{0x625a000, 0x625b000};
    const std::vector<std::string> lines =
        DescribeFaultAddresses(std::span(&fault, 1), AddressBindingRecordState::Off, nullptr);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("set GE_VK_GPU_CHECKPOINTS=1"), std::string::npos) << lines[0];
    device->Shutdown();
}

// The loss report's lines: one per fault range with the ranges that hold or held it, then the record's
// reach; one line with the cause when the device has no binding report.
TEST(DeviceLossReport, TheFaultLinesNameEachFaultRangeOrStateWhyNot)
{
    GpuAddressBindingRecord record(8);
    record.SetFrame(4);
    record.NoteBound(0x625a000, 0x1000, GpuAddressObjectKind::Buffer, 0xB0, "Staging.Cube.Vertices");
    const DeviceFaultAddressRange faults[] = {{0x625a000, 0x625b000}, {0x201660000, 0x201661000}};

    const std::vector<std::string> lines =
        DescribeFaultAddresses(faults, AddressBindingRecordState::Armed, &record);

    ASSERT_EQ(lines.size(), 3u);
    EXPECT_NE(lines[0].find("[0] [0x625a000, 0x625b000): holds 'Staging.Cube.Vertices' buffer"), std::string::npos)
        << lines[0];
    EXPECT_NE(lines[1].find("no recorded range holds or held it"), std::string::npos) << lines[1];
    EXPECT_NE(lines[2].find("holds all 1 events"), std::string::npos) << lines[2];
    const std::vector<std::string> unavailable =
        DescribeFaultAddresses(faults, AddressBindingRecordState::Unavailable, nullptr);
    ASSERT_EQ(unavailable.size(), 1u);
    EXPECT_NE(unavailable[0].find("no VK_EXT_device_address_binding_report"), std::string::npos) << unavailable[0];
}

// With GE_VK_GPU_CHECKPOINTS the driver's binding report feeds the record: the device address of a new buffer
// lies in a range that the record holds as bound. Runs on the descriptor route of the environment.
TEST(DeviceLossReport, TheBindingReportRecordsTheRangeOfANewBuffer)
{
    const ScopedEnvVar checkpoints("GE_VK_GPU_CHECKPOINTS", "1");
    const std::unique_ptr<IDevice> device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device available";
    const auto* vulkan = dynamic_cast<const VulkanDevice*>(device.get());
    ASSERT_NE(vulkan, nullptr);
    const GpuAddressBindingRecord* record = vulkan->DebugAddressBindingRecord();
    if (record == nullptr)
        GTEST_SKIP() << "this device has no VK_EXT_device_address_binding_report";
    if (!device->GetCapabilities().supportsBufferDeviceAddress)
        GTEST_SKIP() << "this device gives buffers no device address to look up";

    BufferDesc desc{};
    desc.size = 64u * 1024u;
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::ShaderDeviceAddress);
    desc.memoryUsage = BufferMemoryUsage::DeviceLocal;
    desc.debugName = "DeviceLossReport.Probe";
    const BufferHandle buffer = device->CreateBuffer(desc);
    ASSERT_TRUE(buffer.IsValid());
    const uint64_t address = device->GetBufferDeviceAddress(buffer);
    ASSERT_NE(address, 0u);

    const std::vector<GpuAddressBindingRecord::Match> bound = record->Find(address, address + 1);
    RecordProperty("WhileBound", record->Describe(address, address + 1));
    RecordProperty("Coverage", record->Coverage());
    ASSERT_FALSE(bound.empty()) << "no reported range holds the buffer's address; " << record->Coverage();
    EXPECT_TRUE(std::any_of(bound.begin(), bound.end(), [](const GpuAddressBindingRecord::Match& m) { return m.Live; }))
        << record->Describe(address, address + 1);
    for (const GpuAddressBindingRecord::Match& match : bound)
    {
        if (match.Kind == GpuAddressObjectKind::Buffer && match.Live)
            EXPECT_EQ(match.Name, "DeviceLossReport.Probe") << record->Describe(address, address + 1);
    }

    device->DestroyBuffer(buffer);
    device->WaitForIdle();
    RecordProperty("AfterDestroy", record->Describe(address, address + 1));
    device->Shutdown();
}
