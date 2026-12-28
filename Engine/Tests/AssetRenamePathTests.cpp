// AssetManager::RenameAssetPath moves an asset's file binding after the caller
// moved the file: the registry keeps the GUID under the new path and a resident
// instance follows, so a reload reads the new file instead of the vanished one. A moved
// folder moves every asset under it the same way.
#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/BinaryAsset.h"
#include "AssetCore/AssetSave.h"
#include "AssetCore/GUID.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

namespace
{

using namespace GameEngine;

std::filesystem::path MakeUniqueTempDir()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto dir = std::filesystem::temp_directory_path() / ("ge_asset_rename_" + std::to_string(stamp));
    std::filesystem::create_directories(dir);
    return dir;
}

// BinaryAsset (.bin) is the simplest device-free registered asset type.
std::filesystem::path WriteBinaryAsset(const std::filesystem::path& dir, const char* name,
                                       std::string_view content = "ge-asset-rename-payload")
{
    const std::filesystem::path path = dir / name;
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << content;
    return path;
}

std::string ContentOf(const Asset& asset)
{
    const auto& binary = dynamic_cast<const BinaryAsset&>(asset);
    return std::string(reinterpret_cast<const char*>(binary.GetData()), static_cast<size_t>(binary.GetDataSize()));
}

std::string TextOf(const std::filesystem::path& file)
{
    std::ifstream stream(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), {}};
}

// The file of a humanoid rig whose spine is the bone `bone`. A rig has a save, so it keeps what its file held at the
// load. A BinaryAsset does not.
std::filesystem::path WriteRig(const std::filesystem::path& dir, const char* name, std::string_view bone)
{
    return WriteBinaryAsset(
        dir, name,
        std::format(R"({{"version":1,"boneMap":[{{"canonical":"Spine","sourceBoneName":"{}"}}]}})", bone));
}

SharedPtr<Asset> LoadSynchronously(AssetManager& assets, const GUID& guid)
{
    std::atomic<bool> done{false};
    SharedPtr<Asset> loaded;
    const AssetLoadHandle handle = assets.LoadAsset(
        guid,
        [&](Result<SharedPtr<Asset>, AssetError> result)
        {
            if (result.IsOk())
                loaded = result.Value();
            done.store(true, std::memory_order_release);
        },
        AssetLoadPriority::High);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return loaded;
}

class AssetRenamePathTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Dir = MakeUniqueTempDir();
        m_Pool = std::make_unique<JobSystem::WorkStealingThreadPool>(2);
        m_ReadQueue = std::make_unique<FileSystem::FileReadQueue>(*m_Pool);
        m_Assets = std::make_unique<AssetManager>();
        ASSERT_TRUE(m_Assets->Initialize(m_ReadQueue.get()));
    }

    void TearDown() override
    {
        m_Assets.reset();
        m_ReadQueue.reset();
        m_Pool.reset();
        std::error_code ec;
        std::filesystem::remove_all(m_Dir, ec);
    }

    void RegisterSource()
    {
        AssetSourceDesc source;
        source.Alias = "rename";
        source.Root = m_Dir;
        source.DerivedIdentity = true;
        source.RequiresScan = true;
        ASSERT_TRUE(m_Assets->RegisterSource(source));
        m_Assets->WaitForStartupScan("rename");
    }

    // Loads "first.bin", moves its file to "second.bin" and deletes it there. The asset stays loaded, and "first.bin"
    // gives its GUID again.
    SharedPtr<Asset> LoadMoveAndDelete()
    {
        const std::filesystem::path first = WriteBinaryAsset(m_Dir, "first.bin", "the deleted file");
        RegisterSource();
        const SharedPtr<Asset> asset = LoadSynchronously(*m_Assets, m_Assets->ResolveAssetGuid(first, "rename"));
        const std::filesystem::path second = m_Dir / "second.bin";
        std::filesystem::rename(first, second);
        EXPECT_TRUE(m_Assets->RenameAssetPath(first, second));
        m_Assets->UnregisterAssetPath(second);
        std::filesystem::remove(second);
        return asset;
    }

    // Deletes `first` and gives `second` its name.
    void ReplaceFirstBySecond(const std::filesystem::path& first, const std::filesystem::path& second)
    {
        m_Assets->UnregisterAssetPath(first);
        std::filesystem::remove(first);
        std::filesystem::rename(second, first);
        ASSERT_TRUE(m_Assets->RenameAssetPath(second, first));
    }

    std::filesystem::path m_Dir;
    std::unique_ptr<JobSystem::WorkStealingThreadPool> m_Pool;
    std::unique_ptr<FileSystem::FileReadQueue> m_ReadQueue;
    std::unique_ptr<AssetManager> m_Assets;
};

} // namespace

TEST_F(AssetRenamePathTests, ResidentAssetFollowsItsRenamedFile)
{
    const std::filesystem::path oldPath = WriteBinaryAsset(m_Dir, "before.bin");
    RegisterSource();
    const GUID guid = m_Assets->ResolveAssetGuid(oldPath, "rename");
    ASSERT_FALSE(guid.IsNull());
    SharedPtr<Asset> asset = LoadSynchronously(*m_Assets, guid);
    ASSERT_NE(asset, nullptr);
    ASSERT_TRUE(std::filesystem::equivalent(asset->GetPath(), oldPath));

    const std::filesystem::path newPath = m_Dir / "after.bin";
    std::filesystem::rename(oldPath, newPath);
    ASSERT_TRUE(m_Assets->RenameAssetPath(oldPath, newPath));

    EXPECT_EQ(m_Assets->GetRegistry().GetAssetGUID(newPath), guid);
    EXPECT_TRUE(m_Assets->GetRegistry().GetAssetGUID(oldPath).IsNull());
    EXPECT_TRUE(std::filesystem::equivalent(asset->GetPath(), newPath))
        << "the resident instance must read the moved file on reload; it names " << asset->GetPath().Shown();
    EXPECT_EQ(m_Assets->ReloadAssetNow(guid), ReloadOutcome::Reloaded);
}

// An asset's name has the letters of its file, and a rename takes those of the new file.
TEST_F(AssetRenamePathTests, AnAssetsNameKeepsItsFilesSpellingAcrossARename)
{
    const std::filesystem::path oldPath = WriteBinaryAsset(m_Dir, "MixedCase.bin");
    RegisterSource();
    const GUID guid = m_Assets->ResolveAssetGuid(oldPath, "rename");
    ASSERT_FALSE(guid.IsNull());
    SharedPtr<Asset> asset = LoadSynchronously(*m_Assets, guid);
    ASSERT_NE(asset, nullptr);
    EXPECT_EQ(asset->GetName(), "MixedCase");

    const std::filesystem::path newPath = m_Dir / "RenamedTwice.bin";
    std::filesystem::rename(oldPath, newPath);
    ASSERT_TRUE(m_Assets->RenameAssetPath(oldPath, newPath));
    EXPECT_EQ(asset->GetName(), "RenamedTwice");
}

// On a volume that ignores case, the registry has one key for both names.
TEST_F(AssetRenamePathTests, AnAssetsNameFollowsARenameThatChangesOnlyItsCapitals)
{
    const std::filesystem::path oldPath = WriteBinaryAsset(m_Dir, "first.bin");
    RegisterSource();
    const SharedPtr<Asset> asset = LoadSynchronously(*m_Assets, m_Assets->ResolveAssetGuid(oldPath, "rename"));
    ASSERT_NE(asset, nullptr);

    const std::filesystem::path newPath = m_Dir / "First.bin";
    std::filesystem::rename(oldPath, newPath);
    ASSERT_TRUE(m_Assets->RenameAssetPath(oldPath, newPath));
    EXPECT_EQ(asset->GetName(), "First");
    EXPECT_EQ(asset->GetPath().OnDisk().filename(), "First.bin");
}

TEST_F(AssetRenamePathTests, UnregisteredPathIsRefused)
{
    RegisterSource();
    const std::filesystem::path stray = WriteBinaryAsset(m_Dir, "stray.bin");
    const std::filesystem::path moved = m_Dir / "moved.bin";
    std::filesystem::rename(stray, moved);
    EXPECT_FALSE(m_Assets->RenameAssetPath(stray, moved));
}

// The Assets panel's drag-move and its folder rename both hand over the folder itself.
TEST_F(AssetRenamePathTests, EveryAssetUnderAMovedFolderKeepsItsGuidAtItsNewPath)
{
    std::filesystem::create_directories(m_Dir / "Props" / "Rocks");
    const std::filesystem::path oldTop = WriteBinaryAsset(m_Dir / "Props", "crate.bin");
    const std::filesystem::path oldNested = WriteBinaryAsset(m_Dir / "Props" / "Rocks", "boulder.bin");
    RegisterSource();
    const GUID topGuid = m_Assets->ResolveAssetGuid(oldTop, "rename");
    const GUID nestedGuid = m_Assets->ResolveAssetGuid(oldNested, "rename");
    ASSERT_FALSE(topGuid.IsNull());
    ASSERT_FALSE(nestedGuid.IsNull());
    SharedPtr<Asset> nested = LoadSynchronously(*m_Assets, nestedGuid);
    ASSERT_NE(nested, nullptr);

    const std::filesystem::path newFolder = m_Dir / "Scenery";
    std::filesystem::rename(m_Dir / "Props", newFolder);
    ASSERT_TRUE(m_Assets->RenameAssetPath(m_Dir / "Props", newFolder)) << "the folder's assets did not move";

    EXPECT_EQ(m_Assets->GetRegistry().GetAssetGUID(newFolder / "crate.bin"), topGuid);
    EXPECT_EQ(m_Assets->GetRegistry().GetAssetGUID(newFolder / "Rocks" / "boulder.bin"), nestedGuid);
    EXPECT_TRUE(m_Assets->GetRegistry().GetAssetGUID(oldNested).IsNull());
    EXPECT_TRUE(std::filesystem::equivalent(nested->GetPath(), newFolder / "Rocks" / "boulder.bin"))
        << "the resident instance still names " << nested->GetPath().Shown();
}

// A paste at the first path of a file that was moved and deleted. An edit writes to the path of the asset, so the asset
// has to have the path of the new file, not the one where the deleted file was.
TEST_F(AssetRenamePathTests, AFileWrittenAtTheFirstPathOfAMovedAndDeletedOneIsReadFromThere)
{
    const SharedPtr<Asset> asset = LoadMoveAndDelete();
    ASSERT_NE(asset, nullptr);
    m_Assets->SetHotReloadEnabled(true);

    const std::filesystem::path pasted = m_Dir / "first.bin";
    {
        auto write = m_Assets->ExpectWrite(pasted);
        WriteBinaryAsset(m_Dir, "first.bin", "the pasted file");
        write.Report(pasted);
    }
    m_Assets->Update();

    ASSERT_EQ(m_Assets->GetRegistry().GetAssetGUID(pasted), asset->GetGUID());
    EXPECT_TRUE(std::filesystem::equivalent(asset->GetPath(), pasted)) << asset->GetPath().Shown();
    EXPECT_EQ(asset->GetName(), "first");
    EXPECT_EQ(ContentOf(*asset), "the pasted file");
}

// The same for a file that the editor makes, while another file has the path where the deleted one was.
TEST_F(AssetRenamePathTests, AFileCreatedAtTheFirstPathOfAMovedAndDeletedOneIsReadFromThere)
{
    const SharedPtr<Asset> asset = LoadMoveAndDelete();
    ASSERT_NE(asset, nullptr);
    WriteBinaryAsset(m_Dir, "second.bin", "another file");
    const std::filesystem::path created = WriteBinaryAsset(m_Dir, "first.bin", "the new file");

    ASSERT_EQ(m_Assets->RegisterCreatedFile(created), asset->GetGUID());
    EXPECT_TRUE(std::filesystem::equivalent(asset->GetPath(), created)) << asset->GetPath().Shown();
    EXPECT_EQ(ContentOf(*asset), "the new file");
}

// An inspector or an undo step can hold the asset of a deleted file, and another file gets the name.
TEST_F(AssetRenamePathTests, AnAssetOfADeletedFileIsNotSavedOverTheFileThatTookItsName)
{
    const std::filesystem::path first = WriteRig(m_Dir, "first.humanoidrig.json", "Deleted");
    const std::filesystem::path second = WriteRig(m_Dir, "second.humanoidrig.json", "Renamed");
    const std::string renamed = TextOf(second);
    RegisterSource();
    const SharedPtr<Asset> asset = LoadSynchronously(*m_Assets, m_Assets->ResolveAssetGuid(first, "rename"));
    ASSERT_NE(asset, nullptr);
    ASSERT_NO_FATAL_FAILURE(ReplaceFirstBySecond(first, second));
    m_Assets->Update();

    EXPECT_EQ(ReplaceAssetFile(*asset, asset->GetPath(), "{}"), SaveAnswer::FileChanged);
    EXPECT_EQ(TextOf(first), renamed);

    // The asset holds the file again after a read of it.
    ASSERT_EQ(asset->Reload(), ReloadOutcome::Reloaded);
    EXPECT_EQ(ReplaceAssetFile(*asset, asset->GetPath(), "{}"), SaveAnswer::Saved);
    EXPECT_EQ(TextOf(first), "{}");
}

// A person can type the name of the file in other letters. Where the disk ignores letter case, that is a save of the
// asset's own file: it keeps what another program wrote, and the asset knows what it saved.
TEST_F(AssetRenamePathTests, ASaveToTheNameInOtherLettersIsASaveOfTheAssetsOwnFile)
{
    const std::filesystem::path file = WriteRig(m_Dir, "Hero.humanoidrig.json", "Hero");
    const std::filesystem::path typed = m_Dir / "hero.HumanoidRig.json";
    if (!std::filesystem::exists(typed))
        GTEST_SKIP() << "the file system tells letter case apart: two spellings are two files";
    RegisterSource();
    const SharedPtr<Asset> asset = LoadSynchronously(*m_Assets, m_Assets->ResolveAssetGuid(file, "rename"));
    ASSERT_NE(asset, nullptr);
    EXPECT_EQ(ReplaceAssetFile(*asset, typed, "{}"), SaveAnswer::Saved);
    EXPECT_EQ(ReplaceAssetFile(*asset, asset->GetPath(), "{ }"), SaveAnswer::Saved)
        << "the first save was a save of the asset's file";

    std::ofstream(file, std::ios::binary) << "[]";
    EXPECT_EQ(ReplaceAssetFile(*asset, typed, "{}"), SaveAnswer::FileChanged);
    EXPECT_EQ(TextOf(file), "[]");
}

TEST_F(AssetRenamePathTests, AnAssetOfADeletedFileMakesItsFileAgain)
{
    const std::filesystem::path first = WriteRig(m_Dir, "first.humanoidrig.json", "Deleted");
    RegisterSource();
    const SharedPtr<Asset> asset = LoadSynchronously(*m_Assets, m_Assets->ResolveAssetGuid(first, "rename"));
    ASSERT_NE(asset, nullptr);
    m_Assets->UnregisterAssetPath(first);
    std::filesystem::remove(first);

    EXPECT_EQ(ReplaceAssetFile(*asset, asset->GetPath(), "{}"), SaveAnswer::Saved);
    EXPECT_EQ(ReplaceAssetFile(*asset, asset->GetPath(), "{ }"), SaveAnswer::Saved)
        << "the first save made the file of the asset";
    EXPECT_EQ(TextOf(first), "{ }");
}
