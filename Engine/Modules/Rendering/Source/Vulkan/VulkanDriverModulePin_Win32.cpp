// A driver DLL can start a thread that outlives the unload of the DLL with the Vulkan instance: it runs unloaded code.
#include "VulkanDriverModulePin.h"

#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <windows.h>
#include <psapi.h>

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

namespace
{
// In lower case, as the path that it is searched in.
constexpr std::wstring_view kInstalledDriverFolder = L"\\driverstore\\filerepository\\";
constexpr std::size_t kUsualModuleCount = 512;
// The longest path that Windows gives, with its null.
constexpr std::size_t kModulePathCapacity = 32768;

// Empty, with one line in the log, when Windows cannot list the modules.
std::vector<HMODULE> LoadedModules()
{
    std::vector<HMODULE> modules(kUsualModuleCount);
    for (;;)
    {
        DWORD neededBytes = 0;
        const DWORD givenBytes = static_cast<DWORD>(modules.size() * sizeof(HMODULE));
        if (!::EnumProcessModules(::GetCurrentProcess(), modules.data(), givenBytes, &neededBytes))
        {
            Logger::Log::Warning("Vulkan: the loaded modules cannot be listed (error {}), so the graphics driver can "
                                 "be unloaded while one of its threads runs",
                                 ::GetLastError());
            return {};
        }
        modules.resize(neededBytes / sizeof(HMODULE));
        if (neededBytes <= givenBytes)
            return modules;
    }
}
} // namespace

void PinVulkanDriverModules()
{
    std::wstring path(kModulePathCapacity, L'\0');
    for (const HMODULE module : LoadedModules())
    {
        const DWORD length = ::GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
        const std::wstring_view modulePath(path.data(), length);
        if (ToLowerAscii(modulePath).find(kInstalledDriverFolder) == std::wstring::npos)
            continue;
        HMODULE pinned = nullptr;
        if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                  reinterpret_cast<LPCWSTR>(module), &pinned))
        {
            const DWORD error = ::GetLastError();
            Logger::Log::Warning("Vulkan: the driver module '{}' cannot be kept loaded (error {}), so it can be "
                                 "unloaded while one of its threads runs",
                                 PathToUtf8(std::filesystem::path(modulePath)), error);
        }
    }
}

} // namespace Rendering
} // namespace GameEngine
