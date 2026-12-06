#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

enum class MoltenVkIcdAction : uint8_t
{
    UseExistingEnv,
    UseResolvedPath,
    NotFound,
};

enum class MoltenVkIcdSource : uint8_t
{
    None,
    SystemOverrideEnv,
    AppBundle,
    ExistingDriverFilesEnv,
    ExistingIcdFilenamesEnv,
    VulkanSdkEnv,
    SystemInstall,
    UserVulkanSdk,
};

struct MoltenVkIcdInputs
{
    std::filesystem::path ExecutableDirectory;
    std::string VkDriverFiles;
    std::string VkIcdFilenames;
    bool UseSystemMoltenVk = false;
    std::filesystem::path VulkanSdk;
    std::filesystem::path HomeDirectory;
};

struct MoltenVkIcdFileSystem
{
    std::function<bool(const std::filesystem::path&)> PathExists;
    std::function<std::vector<std::string>(const std::filesystem::path&)> ListSubdirectories;
};

struct MoltenVkIcdResolution
{
    MoltenVkIcdAction Action = MoltenVkIcdAction::NotFound;
    MoltenVkIcdSource Source = MoltenVkIcdSource::None;
    std::filesystem::path ResolvedPath;
    bool StaleDriverFilesEnv = false;
    bool StaleIcdFilenamesEnv = false;
};

/// Returns host filesystem callbacks backed by std::filesystem for macOS MoltenVK ICD discovery.
MoltenVkIcdFileSystem MakeHostMoltenVkIcdFileSystem();

/// Selects the MoltenVK ICD manifest path on macOS before vkCreateInstance.
MoltenVkIcdResolution ResolveMoltenVkIcd(const MoltenVkIcdInputs& inputs,
                                         const MoltenVkIcdFileSystem& fileSystem);

} // namespace Rendering
} // namespace GameEngine
