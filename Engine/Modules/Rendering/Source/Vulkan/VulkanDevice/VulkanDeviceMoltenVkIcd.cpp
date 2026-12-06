#include "VulkanDeviceMoltenVkIcd.h"

#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <functional>
#include <string_view>
#include <system_error>

namespace GameEngine
{
namespace Rendering
{
namespace
{

// Homebrew installs MoltenVK_icd.json under etc/vulkan/icd.d on macOS; share/ and /etc/ remain fallbacks.
constexpr std::array<std::string_view, 5> kDefaultMacOsIcdPaths = {
    "/opt/homebrew/etc/vulkan/icd.d/MoltenVK_icd.json",
    "/opt/homebrew/share/vulkan/icd.d/MoltenVK_icd.json",
    "/usr/local/etc/vulkan/icd.d/MoltenVK_icd.json",
    "/usr/local/share/vulkan/icd.d/MoltenVK_icd.json",
    "/etc/vulkan/icd.d/MoltenVK_icd.json",
};

bool HostPathExists(const std::filesystem::path& candidatePath)
{
    std::error_code errorCode;
    return std::filesystem::exists(candidatePath, errorCode) && !errorCode;
}

std::vector<std::string> ListHostSubdirectories(const std::filesystem::path& directoryPath)
{
    std::vector<std::string> subdirectories;
    std::error_code errorCode;
    if (!std::filesystem::exists(directoryPath, errorCode) || errorCode
        || !std::filesystem::is_directory(directoryPath, errorCode) || errorCode)
    {
        return subdirectories;
    }

    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(directoryPath, errorCode))
    {
        if (errorCode)
            break;
        std::error_code entryError;
        if (!entry.is_directory(entryError) || entryError)
            continue;
        const std::string directoryName = GameEngine::PathToUtf8(entry.path().filename());
        if (!directoryName.empty())
            subdirectories.push_back(directoryName);
    }
    return subdirectories;
}

// Vulkan loader splits driver path lists on ':' on Unix platforms.
bool EnvListHasExistingPath(std::string_view envList, const MoltenVkIcdFileSystem& fileSystem)
{
    if (envList.empty() || !fileSystem.PathExists)
        return false;

    for (const std::string_view token : GameEngine::Split(envList, ':'))
    {
        if (token.empty())
            continue;
        if (fileSystem.PathExists(GameEngine::PathFromUtf8(token).lexically_normal()))
            return true;
    }
    return false;
}

bool TryCandidatePath(const std::filesystem::path& candidatePath,
                      MoltenVkIcdSource source,
                      const MoltenVkIcdFileSystem& fileSystem,
                      MoltenVkIcdResolution& resolution)
{
    if (candidatePath.empty() || !fileSystem.PathExists)
        return false;

    const std::filesystem::path normalizedPath = candidatePath.lexically_normal();
    if (!fileSystem.PathExists(normalizedPath))
        return false;

    resolution.Action = MoltenVkIcdAction::UseResolvedPath;
    resolution.Source = source;
    resolution.ResolvedPath = normalizedPath;
    return true;
}

bool TryVulkanSdkRoot(const std::filesystem::path& sdkRoot,
                      MoltenVkIcdSource source,
                      const MoltenVkIcdFileSystem& fileSystem,
                      MoltenVkIcdResolution& resolution)
{
    if (sdkRoot.empty())
        return false;
    if (TryCandidatePath(sdkRoot / "share" / "vulkan" / "icd.d" / "MoltenVK_icd.json", source, fileSystem, resolution))
        return true;
    return TryCandidatePath(sdkRoot / "MoltenVK" / "icd" / "MoltenVK_icd.json", source, fileSystem, resolution);
}

} // namespace

MoltenVkIcdFileSystem MakeHostMoltenVkIcdFileSystem()
{
    return MoltenVkIcdFileSystem{&HostPathExists, &ListHostSubdirectories};
}

MoltenVkIcdResolution ResolveMoltenVkIcd(const MoltenVkIcdInputs& inputs,
                                         const MoltenVkIcdFileSystem& fileSystem)
{
    MoltenVkIcdResolution resolution;
    if (!fileSystem.PathExists)
        return resolution;

    const bool hasDriverFilesEnv = !inputs.VkDriverFiles.empty();
    const bool hasIcdFilenamesEnv = !inputs.VkIcdFilenames.empty();
    const bool validDriverFilesEnv = hasDriverFilesEnv && EnvListHasExistingPath(inputs.VkDriverFiles, fileSystem);
    const bool validIcdFilenamesEnv = hasIcdFilenamesEnv && EnvListHasExistingPath(inputs.VkIcdFilenames, fileSystem);
    // Vulkan loader ignores VK_ICD_FILENAMES whenever VK_DRIVER_FILES is non-empty.
    const bool hasUsableEnv = validDriverFilesEnv || (!hasDriverFilesEnv && validIcdFilenamesEnv);

    if (inputs.UseSystemMoltenVk && hasUsableEnv)
    {
        resolution.Action = MoltenVkIcdAction::UseExistingEnv;
        resolution.Source = MoltenVkIcdSource::SystemOverrideEnv;
        return resolution;
    }

    // The bundled manifest wins over the caller's environment: it is the driver this build ships with.
    // GE_USE_SYSTEM_MOLTENVK keeps the caller's.
    if (!inputs.ExecutableDirectory.empty())
    {
        const std::filesystem::path bundleCandidate =
            inputs.ExecutableDirectory / ".." / "Resources" / "vulkan" / "icd.d" / "MoltenVK_icd.json";
        if (TryCandidatePath(bundleCandidate, MoltenVkIcdSource::AppBundle, fileSystem, resolution))
            return resolution;
    }

    if (validDriverFilesEnv)
    {
        resolution.Action = MoltenVkIcdAction::UseExistingEnv;
        resolution.Source = MoltenVkIcdSource::ExistingDriverFilesEnv;
        return resolution;
    }

    if (!hasDriverFilesEnv && validIcdFilenamesEnv)
    {
        resolution.Action = MoltenVkIcdAction::UseExistingEnv;
        resolution.Source = MoltenVkIcdSource::ExistingIcdFilenamesEnv;
        return resolution;
    }

    resolution.StaleDriverFilesEnv = hasDriverFilesEnv && !validDriverFilesEnv;
    resolution.StaleIcdFilenamesEnv = hasIcdFilenamesEnv && !validIcdFilenamesEnv;

    if (TryVulkanSdkRoot(inputs.VulkanSdk, MoltenVkIcdSource::VulkanSdkEnv, fileSystem, resolution))
        return resolution;

    for (const std::string_view systemPath : kDefaultMacOsIcdPaths)
    {
        if (TryCandidatePath(GameEngine::PathFromUtf8(systemPath),
                             MoltenVkIcdSource::SystemInstall,
                             fileSystem,
                             resolution))
        {
            return resolution;
        }
    }

    if (!inputs.HomeDirectory.empty() && fileSystem.ListSubdirectories)
    {
        const std::filesystem::path userSdkRoot = inputs.HomeDirectory / "VulkanSDK";
        std::vector<std::string> versionDirectories = fileSystem.ListSubdirectories(userSdkRoot);
        std::sort(versionDirectories.begin(), versionDirectories.end(), std::greater<>{});
        for (const std::string& versionName : versionDirectories)
        {
            if (versionName.empty())
                continue;
            const std::filesystem::path versionMacOsRoot =
                userSdkRoot / GameEngine::PathFromUtf8(versionName) / "macOS";
            if (TryVulkanSdkRoot(versionMacOsRoot, MoltenVkIcdSource::UserVulkanSdk, fileSystem, resolution))
                return resolution;
        }
    }

    return resolution;
}

} // namespace Rendering
} // namespace GameEngine
