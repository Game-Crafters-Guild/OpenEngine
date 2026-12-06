#include "Source/Vulkan/VulkanDevice/VulkanDeviceMoltenVkIcd.h"

#include "Types/PathUtils.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine::Rendering;

namespace
{

constexpr const char* kBundleExecutableDirectory = "/Applications/Editor.app/Contents/MacOS";
constexpr const char* kBundleIcdPath = "/Applications/Editor.app/Contents/Resources/vulkan/icd.d/MoltenVK_icd.json";
constexpr const char* kTestExecutableDirectory = "/build/macos-arm64-ninja/bin/DebugFast/Tests";
constexpr const char* kHomebrewArmEtcIcd = "/opt/homebrew/etc/vulkan/icd.d/MoltenVK_icd.json";
constexpr const char* kHomebrewArmShareIcd = "/opt/homebrew/share/vulkan/icd.d/MoltenVK_icd.json";
constexpr const char* kHomebrewIntelEtcIcd = "/usr/local/etc/vulkan/icd.d/MoltenVK_icd.json";
constexpr const char* kHomebrewIntelShareIcd = "/usr/local/share/vulkan/icd.d/MoltenVK_icd.json";
constexpr const char* kSystemEtcIcd = "/etc/vulkan/icd.d/MoltenVK_icd.json";

MoltenVkIcdFileSystem MakeVirtualFileSystem(std::vector<std::string> existingPaths,
                                            std::vector<std::string> sdkVersionDirectories = {})
{
    MoltenVkIcdFileSystem fileSystem;
    fileSystem.PathExists = [existingPaths = std::move(existingPaths)](const std::filesystem::path& candidatePath) -> bool
    {
        const std::string genericPath = GameEngine::PathToUtf8(candidatePath.lexically_normal());
        return std::find(existingPaths.begin(), existingPaths.end(), genericPath) != existingPaths.end();
    };
    fileSystem.ListSubdirectories =
        [sdkVersionDirectories = std::move(sdkVersionDirectories)](const std::filesystem::path&) -> std::vector<std::string>
    {
        return sdkVersionDirectories;
    };
    return fileSystem;
}

class ScopedTempDirectory
{
public:
    explicit ScopedTempDirectory(const char* prefix)
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        m_Root = std::filesystem::temp_directory_path() / (std::string(prefix) + "_" + std::to_string(stamp));
        std::filesystem::create_directories(m_Root);
    }

    ~ScopedTempDirectory()
    {
        std::error_code errorCode;
        std::filesystem::remove_all(m_Root, errorCode);
    }

    const std::filesystem::path& Root() const
    {
        return m_Root;
    }

    std::filesystem::path WriteEmptyFile(const std::filesystem::path& relativePath) const
    {
        const std::filesystem::path fullPath = m_Root / relativePath;
        std::filesystem::create_directories(fullPath.parent_path());
        std::ofstream output(fullPath);
        output << "{}";
        return fullPath;
    }

private:
    std::filesystem::path m_Root;
};

} // namespace

TEST(VulkanDeviceMoltenVkIcd, AppBundleIcdBeatsCallerEnvAndHomebrewByDefault)
{
    MoltenVkIcdInputs inputs;
    inputs.ExecutableDirectory = kBundleExecutableDirectory;
    inputs.VkDriverFiles = "/custom/driver.json";
    inputs.VkIcdFilenames = "/custom/icd.json";
    inputs.UseSystemMoltenVk = false;

    const MoltenVkIcdFileSystem fileSystem = MakeVirtualFileSystem({
        kBundleIcdPath,
        "/custom/driver.json",
        "/custom/icd.json",
        kHomebrewArmEtcIcd,
    });

    const MoltenVkIcdResolution resolution = ResolveMoltenVkIcd(inputs, fileSystem);
    EXPECT_EQ(resolution.Action, MoltenVkIcdAction::UseResolvedPath);
    EXPECT_EQ(resolution.Source, MoltenVkIcdSource::AppBundle);
    EXPECT_EQ(GameEngine::PathToUtf8(resolution.ResolvedPath), kBundleIcdPath);
    EXPECT_FALSE(resolution.StaleDriverFilesEnv);
    EXPECT_FALSE(resolution.StaleIcdFilenamesEnv);
}

TEST(VulkanDeviceMoltenVkIcd, SystemOverridePreservesValidDriverFilesOverAppBundle)
{
    MoltenVkIcdInputs inputs;
    inputs.ExecutableDirectory = kBundleExecutableDirectory;
    inputs.VkDriverFiles = "/custom/driver.json";
    inputs.UseSystemMoltenVk = true;

    const MoltenVkIcdFileSystem fileSystem = MakeVirtualFileSystem({
        kBundleIcdPath,
        "/custom/driver.json",
    });

    const MoltenVkIcdResolution resolution = ResolveMoltenVkIcd(inputs, fileSystem);
    EXPECT_EQ(resolution.Action, MoltenVkIcdAction::UseExistingEnv);
    EXPECT_EQ(resolution.Source, MoltenVkIcdSource::SystemOverrideEnv);
    EXPECT_TRUE(resolution.ResolvedPath.empty());
    EXPECT_FALSE(resolution.StaleDriverFilesEnv);
    EXPECT_FALSE(resolution.StaleIcdFilenamesEnv);
}

TEST(VulkanDeviceMoltenVkIcd, SystemOverridePreservesValidIcdFilenamesOverAppBundle)
{
    MoltenVkIcdInputs inputs;
    inputs.ExecutableDirectory = kBundleExecutableDirectory;
    inputs.VkIcdFilenames = "/custom/icd.json";
    inputs.UseSystemMoltenVk = true;

    const MoltenVkIcdFileSystem fileSystem = MakeVirtualFileSystem({
        kBundleIcdPath,
        "/custom/icd.json",
    });

    const MoltenVkIcdResolution resolution = ResolveMoltenVkIcd(inputs, fileSystem);
    EXPECT_EQ(resolution.Action, MoltenVkIcdAction::UseExistingEnv);
    EXPECT_EQ(resolution.Source, MoltenVkIcdSource::SystemOverrideEnv);
    EXPECT_TRUE(resolution.ResolvedPath.empty());
    EXPECT_FALSE(resolution.StaleDriverFilesEnv);
    EXPECT_FALSE(resolution.StaleIcdFilenamesEnv);
}

TEST(VulkanDeviceMoltenVkIcd, NonBundleExecutableKeepsValidDriverFilesWithoutStaleFlag)
{
    MoltenVkIcdInputs inputs;
    inputs.ExecutableDirectory = kTestExecutableDirectory;
    inputs.VkDriverFiles = "/missing/first.json:/custom/driver.json";

    const MoltenVkIcdFileSystem fileSystem = MakeVirtualFileSystem({
        "/custom/driver.json",
        kHomebrewArmEtcIcd,
    });

    const MoltenVkIcdResolution resolution = ResolveMoltenVkIcd(inputs, fileSystem);
    EXPECT_EQ(resolution.Action, MoltenVkIcdAction::UseExistingEnv);
    EXPECT_EQ(resolution.Source, MoltenVkIcdSource::ExistingDriverFilesEnv);
    EXPECT_TRUE(resolution.ResolvedPath.empty());
    EXPECT_FALSE(resolution.StaleDriverFilesEnv);
    EXPECT_FALSE(resolution.StaleIcdFilenamesEnv);
}

TEST(VulkanDeviceMoltenVkIcd, NonBundleExecutableKeepsValidIcdFilenamesWhenDriverFilesIsUnset)
{
    MoltenVkIcdInputs inputs;
    inputs.ExecutableDirectory = kTestExecutableDirectory;
    inputs.VkIcdFilenames = "/custom/icd.json";

    const MoltenVkIcdFileSystem fileSystem = MakeVirtualFileSystem({
        "/custom/icd.json",
        kHomebrewArmEtcIcd,
    });

    const MoltenVkIcdResolution resolution = ResolveMoltenVkIcd(inputs, fileSystem);
    EXPECT_EQ(resolution.Action, MoltenVkIcdAction::UseExistingEnv);
    EXPECT_EQ(resolution.Source, MoltenVkIcdSource::ExistingIcdFilenamesEnv);
    EXPECT_TRUE(resolution.ResolvedPath.empty());
    EXPECT_FALSE(resolution.StaleDriverFilesEnv);
    EXPECT_FALSE(resolution.StaleIcdFilenamesEnv);
}

TEST(VulkanDeviceMoltenVkIcd, NonBundleExecutableFindsAppleSiliconHomebrewEtcIcd)
{
    MoltenVkIcdInputs inputs;
    inputs.ExecutableDirectory = kTestExecutableDirectory;

    const MoltenVkIcdFileSystem fileSystem = MakeVirtualFileSystem({
        kHomebrewArmEtcIcd,
    });

    const MoltenVkIcdResolution resolution = ResolveMoltenVkIcd(inputs, fileSystem);
    EXPECT_EQ(resolution.Action, MoltenVkIcdAction::UseResolvedPath);
    EXPECT_EQ(resolution.Source, MoltenVkIcdSource::SystemInstall);
    EXPECT_EQ(GameEngine::PathToUtf8(resolution.ResolvedPath), kHomebrewArmEtcIcd);
    EXPECT_FALSE(resolution.StaleDriverFilesEnv);
    EXPECT_FALSE(resolution.StaleIcdFilenamesEnv);
}

TEST(VulkanDeviceMoltenVkIcd, NonBundleExecutableFindsIntelHomebrewEtcIcd)
{
    MoltenVkIcdInputs inputs;
    inputs.ExecutableDirectory = kTestExecutableDirectory;

    const MoltenVkIcdFileSystem fileSystem = MakeVirtualFileSystem({
        kHomebrewIntelEtcIcd,
    });

    const MoltenVkIcdResolution resolution = ResolveMoltenVkIcd(inputs, fileSystem);
    EXPECT_EQ(resolution.Action, MoltenVkIcdAction::UseResolvedPath);
    EXPECT_EQ(resolution.Source, MoltenVkIcdSource::SystemInstall);
    EXPECT_EQ(GameEngine::PathToUtf8(resolution.ResolvedPath), kHomebrewIntelEtcIcd);
}

TEST(VulkanDeviceMoltenVkIcd, NonBundleExecutableFindsHomebrewShareAndSystemEtcFallbacks)
{
    MoltenVkIcdInputs inputs;
    inputs.ExecutableDirectory = kTestExecutableDirectory;

    const MoltenVkIcdResolution armShare = ResolveMoltenVkIcd(inputs, MakeVirtualFileSystem({kHomebrewArmShareIcd}));
    EXPECT_EQ(armShare.Action, MoltenVkIcdAction::UseResolvedPath);
    EXPECT_EQ(armShare.Source, MoltenVkIcdSource::SystemInstall);
    EXPECT_EQ(GameEngine::PathToUtf8(armShare.ResolvedPath), kHomebrewArmShareIcd);

    const MoltenVkIcdResolution intelShare =
        ResolveMoltenVkIcd(inputs, MakeVirtualFileSystem({kHomebrewIntelShareIcd}));
    EXPECT_EQ(intelShare.Action, MoltenVkIcdAction::UseResolvedPath);
    EXPECT_EQ(intelShare.Source, MoltenVkIcdSource::SystemInstall);
    EXPECT_EQ(GameEngine::PathToUtf8(intelShare.ResolvedPath), kHomebrewIntelShareIcd);

    const MoltenVkIcdResolution systemEtc = ResolveMoltenVkIcd(inputs, MakeVirtualFileSystem({kSystemEtcIcd}));
    EXPECT_EQ(systemEtc.Action, MoltenVkIcdAction::UseResolvedPath);
    EXPECT_EQ(systemEtc.Source, MoltenVkIcdSource::SystemInstall);
    EXPECT_EQ(GameEngine::PathToUtf8(systemEtc.ResolvedPath), kSystemEtcIcd);
}

TEST(VulkanDeviceMoltenVkIcd, StaleDriverFilesFallsThroughToHomebrewEtcAndFlagsStaleEnv)
{
    MoltenVkIcdInputs inputs;
    inputs.ExecutableDirectory = kTestExecutableDirectory;
    inputs.VkDriverFiles = "/missing/MoltenVK_icd.json";

    const MoltenVkIcdFileSystem fileSystem = MakeVirtualFileSystem({
        kHomebrewArmEtcIcd,
    });

    const MoltenVkIcdResolution resolution = ResolveMoltenVkIcd(inputs, fileSystem);
    EXPECT_EQ(resolution.Action, MoltenVkIcdAction::UseResolvedPath);
    EXPECT_EQ(resolution.Source, MoltenVkIcdSource::SystemInstall);
    EXPECT_EQ(GameEngine::PathToUtf8(resolution.ResolvedPath), kHomebrewArmEtcIcd);
    EXPECT_TRUE(resolution.StaleDriverFilesEnv);
    EXPECT_FALSE(resolution.StaleIcdFilenamesEnv);
}

TEST(VulkanDeviceMoltenVkIcd, StaleIcdFilenamesFallsThroughToHomebrewEtcAndFlagsStaleEnv)
{
    MoltenVkIcdInputs inputs;
    inputs.ExecutableDirectory = kTestExecutableDirectory;
    inputs.VkIcdFilenames = "/missing/MoltenVK_icd.json";

    const MoltenVkIcdFileSystem fileSystem = MakeVirtualFileSystem({
        kHomebrewArmEtcIcd,
    });

    const MoltenVkIcdResolution resolution = ResolveMoltenVkIcd(inputs, fileSystem);
    EXPECT_EQ(resolution.Action, MoltenVkIcdAction::UseResolvedPath);
    EXPECT_EQ(resolution.Source, MoltenVkIcdSource::SystemInstall);
    EXPECT_EQ(GameEngine::PathToUtf8(resolution.ResolvedPath), kHomebrewArmEtcIcd);
    EXPECT_FALSE(resolution.StaleDriverFilesEnv);
    EXPECT_TRUE(resolution.StaleIcdFilenamesEnv);
}

TEST(VulkanDeviceMoltenVkIcd, StaleDriverFilesOverridesBrokenEnvEvenWhenIcdFilenamesExists)
{
    MoltenVkIcdInputs inputs;
    inputs.ExecutableDirectory = kTestExecutableDirectory;
    inputs.VkDriverFiles = "/missing/driver.json";
    inputs.VkIcdFilenames = "/custom/icd.json";

    const MoltenVkIcdFileSystem fileSystem = MakeVirtualFileSystem({
        "/custom/icd.json",
        kHomebrewArmEtcIcd,
    });

    const MoltenVkIcdResolution resolution = ResolveMoltenVkIcd(inputs, fileSystem);
    EXPECT_EQ(resolution.Action, MoltenVkIcdAction::UseResolvedPath);
    EXPECT_EQ(resolution.Source, MoltenVkIcdSource::SystemInstall);
    EXPECT_EQ(GameEngine::PathToUtf8(resolution.ResolvedPath), kHomebrewArmEtcIcd);
    EXPECT_TRUE(resolution.StaleDriverFilesEnv);
    EXPECT_FALSE(resolution.StaleIcdFilenamesEnv);
}

TEST(VulkanDeviceMoltenVkIcd, VulkanSdkEnvBeatsHomebrewSystemInstall)
{
    MoltenVkIcdInputs inputs;
    inputs.ExecutableDirectory = kTestExecutableDirectory;
    inputs.VulkanSdk = "/opt/VulkanSDK/1.4.304.1/macOS";

    const std::string sdkIcd = "/opt/VulkanSDK/1.4.304.1/macOS/share/vulkan/icd.d/MoltenVK_icd.json";
    const MoltenVkIcdFileSystem fileSystem = MakeVirtualFileSystem({
        sdkIcd,
        kHomebrewArmEtcIcd,
    });

    const MoltenVkIcdResolution resolution = ResolveMoltenVkIcd(inputs, fileSystem);
    EXPECT_EQ(resolution.Action, MoltenVkIcdAction::UseResolvedPath);
    EXPECT_EQ(resolution.Source, MoltenVkIcdSource::VulkanSdkEnv);
    EXPECT_EQ(GameEngine::PathToUtf8(resolution.ResolvedPath), sdkIcd);
}

TEST(VulkanDeviceMoltenVkIcd, UserVulkanSdkSelectsLatestVersionDirectory)
{
    MoltenVkIcdInputs inputs;
    inputs.ExecutableDirectory = kTestExecutableDirectory;
    inputs.HomeDirectory = "/Users/dev";

    const std::string olderIcd = "/Users/dev/VulkanSDK/1.3.290.0/macOS/share/vulkan/icd.d/MoltenVK_icd.json";
    const std::string newerIcd = "/Users/dev/VulkanSDK/1.4.304.1/macOS/MoltenVK/icd/MoltenVK_icd.json";
    const MoltenVkIcdFileSystem fileSystem = MakeVirtualFileSystem(
        {olderIcd, newerIcd},
        {"1.3.290.0", "1.4.304.1"});

    const MoltenVkIcdResolution resolution = ResolveMoltenVkIcd(inputs, fileSystem);
    EXPECT_EQ(resolution.Action, MoltenVkIcdAction::UseResolvedPath);
    EXPECT_EQ(resolution.Source, MoltenVkIcdSource::UserVulkanSdk);
    EXPECT_EQ(GameEngine::PathToUtf8(resolution.ResolvedPath), newerIcd);
}

TEST(VulkanDeviceMoltenVkIcd, ReturnsNotFoundWhenNoManifestExistsAnywhere)
{
    MoltenVkIcdInputs inputs;
    inputs.ExecutableDirectory = kTestExecutableDirectory;
    inputs.VkDriverFiles = "/missing/driver.json";

    const MoltenVkIcdResolution resolution = ResolveMoltenVkIcd(inputs, MakeVirtualFileSystem({}));
    EXPECT_EQ(resolution.Action, MoltenVkIcdAction::NotFound);
    EXPECT_EQ(resolution.Source, MoltenVkIcdSource::None);
    EXPECT_TRUE(resolution.ResolvedPath.empty());
    EXPECT_TRUE(resolution.StaleDriverFilesEnv);
    EXPECT_FALSE(resolution.StaleIcdFilenamesEnv);
}

TEST(VulkanDeviceMoltenVkIcd, HostFileSystemDetectsFilesAndSubdirectoriesOnDisk)
{
    ScopedTempDirectory tempDirectory("ge_moltenvk_icd");
    const std::filesystem::path bundleIcd =
        tempDirectory.WriteEmptyFile("Editor.app/Contents/Resources/vulkan/icd.d/MoltenVK_icd.json");
    tempDirectory.WriteEmptyFile("VulkanSDK/1.3.290.0/macOS/share/vulkan/icd.d/MoltenVK_icd.json");
    tempDirectory.WriteEmptyFile("VulkanSDK/1.4.304.1/macOS/share/vulkan/icd.d/MoltenVK_icd.json");
    tempDirectory.WriteEmptyFile("VulkanSDK/readme.txt");

    const MoltenVkIcdFileSystem hostFileSystem = MakeHostMoltenVkIcdFileSystem();
    EXPECT_TRUE(hostFileSystem.PathExists(bundleIcd));
    EXPECT_FALSE(hostFileSystem.PathExists(tempDirectory.Root() / "does_not_exist.json"));

    std::vector<std::string> versions = hostFileSystem.ListSubdirectories(tempDirectory.Root() / "VulkanSDK");
    std::sort(versions.begin(), versions.end());
    ASSERT_EQ(versions.size(), 2u);
    EXPECT_EQ(versions[0], "1.3.290.0");
    EXPECT_EQ(versions[1], "1.4.304.1");

    MoltenVkIcdInputs inputs;
    inputs.ExecutableDirectory = tempDirectory.Root() / "Editor.app" / "Contents" / "MacOS";
    const MoltenVkIcdResolution resolution = ResolveMoltenVkIcd(inputs, hostFileSystem);
    EXPECT_EQ(resolution.Action, MoltenVkIcdAction::UseResolvedPath);
    EXPECT_EQ(resolution.Source, MoltenVkIcdSource::AppBundle);
    EXPECT_EQ(resolution.ResolvedPath, bundleIcd.lexically_normal());
}
