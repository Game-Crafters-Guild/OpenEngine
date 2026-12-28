// PinVulkanDriverModules (Source/Vulkan/VulkanDriverModulePin.h): a graphics driver DLL stays loaded until the process
// ends, so that a thread that the driver started never runs code that is gone.
#include <gtest/gtest.h>

#include "Rendering/Core/Device.h"
#include "Source/Vulkan/VulkanDriverModulePin.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{

// A DLL that nothing else in the process holds: a copy, under a name of its own, of a small system DLL.
std::filesystem::path MakeModule(const std::filesystem::path& folder, const wchar_t* name)
{
    wchar_t systemFolder[MAX_PATH]{};
    ::GetSystemDirectoryW(systemFolder, static_cast<UINT>(std::size(systemFolder)));
    std::filesystem::create_directories(folder);
    std::filesystem::copy_file(std::filesystem::path(systemFolder) / L"version.dll", folder / name);
    return folder / name;
}

bool IsLoaded(const std::filesystem::path& module)
{
    return ::GetModuleHandleW(module.c_str()) != nullptr;
}

// A pinned module locks its file until its process ends, so the case runs in a child process. The parent's temp root
// holds the files and is removed at the parent's exit.
[[noreturn]] void ReleaseADriverModuleAndAnotherOneAfterThePin()
{
    const std::filesystem::path temp = TestUtils::MakeUniqueTempDirectory("driver-pin");
    const std::filesystem::path driver =
        MakeModule(temp / L"DriverStore" / L"FileRepository" / L"probe.inf", L"GeDriverPinProbe.dll");
    const std::filesystem::path other = MakeModule(temp / L"Other", L"GeOtherPinProbe.dll");
    const HMODULE driverModule = ::LoadLibraryW(driver.c_str());
    const HMODULE otherModule = ::LoadLibraryW(other.c_str());

    Rendering::PinVulkanDriverModules();

    const bool released = driverModule && otherModule && ::FreeLibrary(driverModule) && ::FreeLibrary(otherModule);
    std::fprintf(stderr, "released: %d, driver loaded: %d, other loaded: %d\n", released, IsLoaded(driver),
                 IsLoaded(other));
    std::fflush(stderr);
    std::_Exit(0);
}

std::vector<std::wstring> LoadedInstalledDrivers()
{
    std::vector<std::wstring> drivers;
    const HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, ::GetCurrentProcessId());
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = ::Module32FirstW(snapshot, &entry); more; more = ::Module32NextW(snapshot, &entry))
    {
        if (ToLowerAscii(std::wstring_view(entry.szExePath)).find(L"\\driverstore\\") != std::wstring::npos)
            drivers.emplace_back(entry.szExePath);
    }
    ::CloseHandle(snapshot);
    return drivers;
}

struct VulkanInstanceDrivers
{
    std::vector<std::wstring> Loaded;   // came with a Vulkan instance
    std::vector<std::wstring> Unloaded; // and left with it
};

// Reads the modules around a Vulkan instance that nothing pins, so the list does not come from the code under test.
VulkanInstanceDrivers ReadTheDriversOfAVulkanInstance()
{
    const std::vector<std::wstring> before = LoadedInstalledDrivers();
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&info, nullptr, &instance) != VK_SUCCESS)
        return {};
    VulkanInstanceDrivers drivers{.Loaded = LoadedInstalledDrivers()};
    vkDestroyInstance(instance, nullptr);

    std::erase_if(drivers.Loaded, [&before](const std::wstring& driver)
                  { return std::ranges::find(before, driver) != before.end(); });
    drivers.Unloaded = drivers.Loaded;
    std::erase_if(drivers.Unloaded, [](const std::wstring& driver) { return IsLoaded(driver); });
    return drivers;
}

std::string FileNames(const std::vector<std::wstring>& modules)
{
    std::string names;
    for (const std::wstring& module : modules)
        names += (names.empty() ? "" : ", ") + PathToUtf8(std::filesystem::path(module).filename());
    return names.empty() ? "none" : names;
}

// Values that no other end of the child gives: a child that leaves the test before its device ends with 0.
constexpr int kDriversStayedExit = 40;
constexpr int kNoDeviceExit = 41;
constexpr int kDriversNotUsedExit = 42;

// `drivers` leave with a Vulkan instance that nothing pins.
[[noreturn]] void DestroyADeviceAndLookForItsDrivers(Rendering::GraphicsAPI api, std::vector<std::wstring> drivers)
{
    Rendering::DeviceDesc desc{};
    desc.preferredAPI = api;
    desc.enableSwapchain = false;
    std::unique_ptr<Rendering::IDevice> device = Rendering::DeviceFactory::CreateDevice(desc);
    if (!device || device->GetAPI() != api || !device->Initialize(desc))
        std::_Exit(kNoDeviceExit);
    std::erase_if(drivers, [](const std::wstring& driver) { return !IsLoaded(driver); });
    if (drivers.empty())
        std::_Exit(kDriversNotUsedExit);

    device.reset();

    std::erase_if(drivers, [](const std::wstring& driver) { return IsLoaded(driver); });
    std::fprintf(stderr, "unloaded with the device: %s\n", FileNames(drivers).c_str());
    std::fflush(stderr);
    std::_Exit(drivers.empty() ? kDriversStayedExit : 1);
}

int s_ChildExit = 0;

bool DriversStayedOrNoneCouldBeTested(int exitCode)
{
    s_ChildExit = exitCode;
    return exitCode == kDriversStayedExit || exitCode == kNoDeviceExit || exitCode == kDriversNotUsedExit;
}

// A pin holds for the whole process, so each backend runs in a child process of its own. A WebGPU device also loads
// Direct3D 12 drivers, which no Vulkan instance loads and the pin does not hold.
void ExpectThatVulkanDriversOutliveADevice(Rendering::GraphicsAPI api)
{
    const VulkanInstanceDrivers drivers = ReadTheDriversOfAVulkanInstance();
    testing::Test::RecordProperty("drivers_loaded_by_an_instance", FileNames(drivers.Loaded));
    testing::Test::RecordProperty("drivers_unloaded_with_it", FileNames(drivers.Unloaded));
    if (drivers.Unloaded.empty())
        GTEST_SKIP() << "no installed driver leaves with a Vulkan instance here; loaded by it: "
                     << FileNames(drivers.Loaded);

    EXPECT_EXIT(DestroyADeviceAndLookForItsDrivers(api, drivers.Unloaded), DriversStayedOrNoneCouldBeTested, "");
    if (s_ChildExit == kNoDeviceExit)
        GTEST_SKIP() << "this backend makes no device on this machine";
    if (s_ChildExit == kDriversNotUsedExit)
        GTEST_SKIP() << "the device loads none of the drivers that leave with a Vulkan instance: "
                     << FileNames(drivers.Unloaded);
}

} // namespace

TEST(VulkanDriverModulePinDeathTest, OnlyAModuleOfTheDriverFolderOutlivesItsLastRelease)
{
    EXPECT_EXIT(ReleaseADriverModuleAndAnotherOneAfterThePin(), testing::ExitedWithCode(0),
                "released: 1, driver loaded: 1, other loaded: 0");
}

TEST(VulkanDriverModulePinDeathTest, TheVulkanDriversOfAVulkanDeviceStayLoadedAfterItsDestruction)
{
    ExpectThatVulkanDriversOutliveADevice(Rendering::GraphicsAPI::Vulkan);
}

TEST(VulkanDriverModulePinDeathTest, TheVulkanDriversOfAWebGpuDeviceStayLoadedAfterItsDestruction)
{
    ExpectThatVulkanDriversOutliveADevice(Rendering::GraphicsAPI::WebGPU);
}
