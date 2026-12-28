// Assets that save themselves from memory: a save changes nothing on disk while the file holds something else than the
// asset was read from, because another program changed it or because a reload refused its bytes.
#include "Animation/AnimationLibrary.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/RetargetMap.h"
#include "Animation/Skeleton/SkeletonProfile.h"
#include "AssetCore/AssetSave.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ExpectedAssetWrite.h"
#include "Assets/LensFlareDefinitionAsset.h"
#include "Assets/TerrainMaterialLibraryAsset.h"
#include "FileSystem/SharedFileRead.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAsset.h"
#include "Particles/Assets/ParticleStackAsset.h"
#include "Particles/ParticleStack/ParticleStackAuthoring.h"
#include "ScopedUnreadableFile.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <thread>

using namespace GameEngine;

namespace
{
template <typename TAsset>
bool SaveToItsFile(const TAsset& asset)
{
    if constexpr (requires { asset.Save(); })
        return asset.Save() == SaveAnswer::Saved;
    else
        return asset.SaveToPath(asset.GetPath());
}

std::string TextOf(const std::filesystem::path& path)
{
    String text;
    EXPECT_TRUE(ReadFileTextShared(path, text));
    return std::string(text);
}

template <typename TAsset>
class AssetSaveAfterAFailedReloadTest : public testing::Test
{
};

using SavedAssets = testing::Types<Animation::AnimationClip, Animation::AnimationLibrary, Animation::HumanoidRig,
                                   Animation::RetargetMap, Animation::SkeletonProfile, LensFlareDefinitionAsset,
                                   TerrainMaterialLibraryAsset>;
TYPED_TEST_SUITE(AssetSaveAfterAFailedReloadTest, SavedAssets);

template <typename TAsset>
class AssetSaveOverAChangedFileTest : public testing::Test
{
};

// Not the animation clip: its window saves it.
using ComparedAssets = testing::Types<Animation::AnimationLibrary, Animation::HumanoidRig, Animation::RetargetMap,
                                      Animation::SkeletonProfile, LensFlareDefinitionAsset, TerrainMaterialLibraryAsset>;
TYPED_TEST_SUITE(AssetSaveOverAChangedFileTest, ComparedAssets);

struct ReloadedTerrainLibrary
{
    using AssetClass = TerrainMaterialLibraryAsset;
    static constexpr const char* kFileName = "Ground.terrainmatlib";
    static std::string GoodText() { return TerrainMaterialLibraryAsset::MakeEmptyDocumentText(); }
};

template <typename TReloaded>
class AssetReloadedByTheManagerTest : public testing::Test
{
};
using ReloadedAssets = testing::Types<ReloadedTerrainLibrary>;
TYPED_TEST_SUITE(AssetReloadedByTheManagerTest, ReloadedAssets);
} // namespace

// The way of the running editor: a change of the file is reported, and the frame's update reloads the asset. A repaired
// file lifts the refusal without a restart.
TYPED_TEST(AssetReloadedByTheManagerTest, ARepairedFileMayBeSavedAgain)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_repaired_file")};
    const std::filesystem::path path = root.Path() / TypeParam::kFileName;
    std::ofstream(path, std::ios::binary) << TypeParam::GoodText();
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(root.Path()));
    assets.SetHotReloadEnabled(true);
    ASSERT_TRUE(assets.GetRegistry().RegisterAsset(path));
    const GUID guid = assets.GetRegistry().GetAssetGUID(path);
    const auto asset = MakeShared<typename TypeParam::AssetClass>(guid, path);
    ASSERT_TRUE(asset->Load());
    assets.RegisterLoadedAsset(guid, asset);
    const auto change = [&assets, &path](const std::string& text)
    {
        ExpectedAssetWrite write = assets.ExpectWrite(path);
        std::ofstream(path, std::ios::binary) << text;
        write.Report(path);
        assets.Update();
    };

    change("<<<<<<< HEAD\n" + TypeParam::GoodText());
    EXPECT_TRUE(asset->HasFailed());
    EXPECT_FALSE(SaveToItsFile(*asset));

    change(TypeParam::GoodText());
    EXPECT_TRUE(asset->IsLoaded());
    EXPECT_TRUE(SaveToItsFile(*asset));
}

// A merge leaves its conflict markers in the file. The save works again when the repaired file is loaded, and when the
// file is gone, because there is then nothing to lose.
TYPED_TEST(AssetSaveAfterAFailedReloadTest, ASaveKeepsTheFileUntilItLoads)
{
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("ge_save_after_failed_reload")};
    const std::filesystem::path path = directory.Path() / "Saved.anim";
    TypeParam asset(GUID::Generate(), path);
    ASSERT_TRUE(SaveToItsFile(asset)) << "control: a new asset writes its first file";
    ASSERT_TRUE(asset.Load());
    const std::string good = TextOf(path);
    const std::string merged = "<<<<<<< HEAD\n" + good;

    std::ofstream(path, std::ios::binary) << merged;
    ASSERT_EQ(asset.Reload(), ReloadOutcome::Failed);
    EXPECT_FALSE(SaveToItsFile(asset));
    EXPECT_EQ(TextOf(path), merged);

    std::ofstream(path, std::ios::binary) << good;
    ASSERT_EQ(asset.Reload(), ReloadOutcome::Reloaded);
    EXPECT_TRUE(SaveToItsFile(asset));

    std::ofstream(path, std::ios::binary) << merged;
    ASSERT_EQ(asset.Reload(), ReloadOutcome::Failed);
    std::filesystem::remove(path);
    EXPECT_TRUE(SaveToItsFile(asset));
}

// Another program writes the file, for example a pull. The asset saves again when it has read that content.
TYPED_TEST(AssetSaveOverAChangedFileTest, ASaveKeepsTheOtherContentUntilTheAssetReadIt)
{
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("ge_save_over_a_change")};
    const std::filesystem::path path = directory.Path() / "Saved.asset";
    TypeParam asset(GUID::Generate(), path);
    ASSERT_TRUE(SaveToItsFile(asset)) << "control: a new asset writes its first file";
    EXPECT_TRUE(SaveToItsFile(asset)) << "control: and writes it again without a load";
    const std::string pulled = TextOf(path) + "\n";

    std::ofstream(path, std::ios::binary) << pulled;
    EXPECT_FALSE(SaveToItsFile(asset)) << "before a first load";
    EXPECT_EQ(TextOf(path), pulled);
    ASSERT_TRUE(asset.Load());
    EXPECT_TRUE(SaveToItsFile(asset));

    std::ofstream(path, std::ios::binary) << pulled;
    EXPECT_FALSE(SaveToItsFile(asset)) << "after a load";
    EXPECT_EQ(TextOf(path), pulled);
    ASSERT_EQ(asset.Reload(), ReloadOutcome::Reloaded);
    EXPECT_TRUE(SaveToItsFile(asset));
}

// An edit asks this before it changes the asset in memory.
TYPED_TEST(AssetSaveOverAChangedFileTest, TheQuestionHasTheAnswerOfASaveAndWritesNothing)
{
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("ge_save_question")};
    const std::filesystem::path path = directory.Path() / "Saved.asset";
    TypeParam asset(GUID::Generate(), path);
    EXPECT_EQ(CheckAssetSave(asset), SaveAnswer::Saved) << "no file";
    EXPECT_FALSE(std::filesystem::exists(path)) << "the question wrote";
    ASSERT_TRUE(SaveToItsFile(asset));
    ASSERT_TRUE(asset.Load());
    EXPECT_EQ(CheckAssetSave(asset), SaveAnswer::Saved);

    const std::string good = TextOf(path);
    std::ofstream(path, std::ios::binary) << good << "\n";
    EXPECT_EQ(CheckAssetSave(asset), SaveAnswer::FileChanged);
    const std::string merged = "<<<<<<< HEAD\n" + good;
    std::ofstream(path, std::ios::binary) << merged;
    ASSERT_EQ(asset.Reload(), ReloadOutcome::Failed);
    const SaveResult refused = CheckAssetSave(asset);
    EXPECT_EQ(refused, SaveAnswer::NotLoaded);
    EXPECT_NE(refused.Reason.find("does not load"), std::string::npos) << refused.Reason;
    EXPECT_EQ(TextOf(path), merged);
}

// The particle stack and the particle sheet go on with their last good content after a reload that was refused. That is
// not what their file holds.
template <typename TAsset>
void ExpectNoSaveOverABrokenFile(const std::string& good)
{
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("ge_kept_after_a_refusal")};
    const std::filesystem::path path = directory.Path() / "Smoke.asset";
    std::ofstream(path, std::ios::binary) << good;
    TAsset asset(GUID::Generate(), path);
    ASSERT_TRUE(asset.Load());
    const std::string repairing = good.substr(0, good.size() / 2);
    std::ofstream(path, std::ios::binary) << repairing;
    ASSERT_EQ(asset.Reload(), ReloadOutcome::Failed);
    ASSERT_TRUE(asset.IsLoaded()) << "control: the last good content stays";
    EXPECT_EQ(ReplaceAssetFile(asset, path, good), SaveAnswer::NotLoaded);
    EXPECT_EQ(TextOf(path), repairing);

    std::ofstream(path, std::ios::binary) << good;
    ASSERT_EQ(asset.Reload(), ReloadOutcome::Reloaded);
    EXPECT_EQ(ReplaceAssetFile(asset, path, good), SaveAnswer::Saved);
}

TEST(AssetSaveAfterARefusedReload, AnAssetWithItsLastGoodContentIsNotSavedOverABrokenFile)
{
    {
        SCOPED_TRACE("particle stack");
        ExpectNoSaveOverABrokenFile<Particles::ParticleStackAsset>(
            Particles::SerializeParticleStack(Particles::MakeDefaultStack(), /*indent=*/2));
    }
    {
        SCOPED_TRACE("particle sheet");
        ExpectNoSaveOverABrokenFile<Particles::ParticleSheetAsset>(
            R"({"source":"Imported","engineVersion":"2026.12.0","contrast":1.5,"imported":{"color":"Color.png",)"
            R"("lightMapA":"A.png","lightMapB":"B.png","packing":"RightTopBackRgba","columns":8,"rows":4,)"
            R"("frameCount":30}})");
    }
}

// An unload empties the asset. Its file stays as it is until the asset is loaded again.
TYPED_TEST(AssetSaveOverAChangedFileTest, ASaveOfAnUnloadedAssetKeepsItsFile)
{
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("ge_save_of_an_unloaded")};
    const std::filesystem::path path = directory.Path() / "Saved.asset";
    TypeParam asset(GUID::Generate(), path);
    ASSERT_TRUE(SaveToItsFile(asset));
    const std::string saved = TextOf(path);
    ASSERT_TRUE(asset.Load());
    asset.Unload();
    EXPECT_FALSE(SaveToItsFile(asset));
    EXPECT_EQ(TextOf(path), saved);
}

// A link whose target is gone has the state of a file that a save of a web page lost: the name is taken, and nothing
// can be read. Its contents can come back, so no asset is written over it.
TEST(AssetSaveOverALostFileTest, AnAssetThatDidNotLoadIsNotSaved)
{
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("ge_save_over_a_lost_file")};
    const std::filesystem::path path = directory.Path() / "Ground.terrainmatlib";
    std::error_code linkError;
    std::filesystem::create_symlink(directory.Path() / "gone", path, linkError);
    if (linkError)
        GTEST_SKIP() << "This user can make no symbolic link: " << linkError.message();
    TerrainMaterialLibraryAsset asset(GUID::Generate(), path);
    ASSERT_FALSE(asset.Load());
    ASSERT_TRUE(asset.HasFailed());

    const SaveResult result = asset.Save();
    EXPECT_EQ(result, SaveAnswer::FileUnreadable);
    EXPECT_NE(result.Reason.find("; the file is as it was"), std::string::npos) << result.Reason;
    EXPECT_TRUE(std::filesystem::is_symlink(path));
    EXPECT_FALSE(std::filesystem::exists(directory.Path() / "gone")) << "the save wrote through the link";
}

// A checkout can write the same text with other line ends: that is no change.
TEST(AssetFileContent, TheSameTextWithOtherLineEndsIsTheSameContent)
{
    EXPECT_EQ(AssetFileContentOf("a\r\nb\r\n"), AssetFileContentOf("a\nb\n"));
    EXPECT_NE(AssetFileContentOf("a\nb\n"), AssetFileContentOf("a\nb"));
    EXPECT_NE(AssetFileContentOf(""), kUnreadableAssetFile);
    EXPECT_NE(AssetFileContentOf(""), kMissingAssetFile);
}

// These numbers are in the manifest of each backup of a scene, so another number makes each older backup one of another
// file.
TEST(AssetFileContent, TheNumbersOfAContentStay)
{
    const AssetFileContent content = AssetFileContentOf("a\r\nb\n");
    EXPECT_EQ(content.Size, 4u);
    EXPECT_EQ(content.Hash, 0x78ed6781f136a14eull);
}

// Nobody knows if a file changed that stays unreadable, so it keeps its content.
TEST(SaveOver, AFileThatStaysUnreadableIsNotReplaced)
{
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("ge_save_over_an_unreadable_file")};
    const std::filesystem::path path = directory.Path() / "Rocks.txt";
    std::optional<AssetFileContent> opened;
    ASSERT_EQ(SaveOver(path, opened, "first"), SaveAnswer::Saved);
    {
        const TestUtils::ScopedUnreadableFile held(path);
        if (!held.Holds())
            GTEST_SKIP() << "This user can read each file.";
        EXPECT_EQ(SaveOver(path, opened, "second"), SaveAnswer::FileUnreadable);
    }
    EXPECT_EQ(TextOf(path), "first");
}

// A virus scanner holds a file for a moment after each write of it. The save waits for it, as the exchange of the two
// files does.
TEST(SaveOver, ASaveWaitsForAProgramThatHoldsTheFileForAMoment)
{
#if !defined(_WIN32)
    GTEST_SKIP() << "Only on Windows can a program keep others from reading a file for a moment.";
#endif
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("ge_save_over_a_held_file")};
    const std::filesystem::path path = directory.Path() / "Rocks.txt";
    std::optional<AssetFileContent> opened;
    ASSERT_EQ(SaveOver(path, opened, "first"), SaveAnswer::Saved);
    auto held = std::make_unique<TestUtils::ScopedUnreadableFile>(path);
    ASSERT_TRUE(held->Holds());
    std::thread program([&held]
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        held.reset();
    });
    const SaveResult result = SaveOver(path, opened, "second");
    program.join();
    EXPECT_EQ(result, SaveAnswer::Saved) << result.Reason;
    EXPECT_EQ(TextOf(path), "second");
}

TEST(SaveOver, EachAnswerSaysWhatTheFileHolds)
{
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("ge_save_over")};
    const std::filesystem::path path = directory.Path() / "Rocks.txt";
    std::optional<AssetFileContent> opened;
    EXPECT_EQ(SaveOver(path, opened, "first"), SaveAnswer::Saved);
    EXPECT_EQ(opened, AssetFileContentOf("first"));

    std::optional<AssetFileContent> neverOpened;
    EXPECT_EQ(SaveOver(path, neverOpened, "second"), SaveAnswer::FileChanged) << "a file that was not there before";
    std::ofstream(path, std::ios::binary) << "pulled";
    EXPECT_EQ(SaveOver(path, opened, "second"), SaveAnswer::FileChanged);
    EXPECT_EQ(TextOf(path), "pulled");
    EXPECT_EQ(opened, AssetFileContentOf("first")) << "a refused save opens nothing";
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(directory.Path()), {}), 1) << "a temporary file stays";

    // A person answers the question with Replace: the save names the content that the question was about. Another
    // content, which came after the question, was not in it.
    opened = ReadAssetFileContent(path);
    std::ofstream(path, std::ios::binary) << "pulled again";
    EXPECT_EQ(SaveOver(path, opened, "second"), SaveAnswer::FileChanged);
    EXPECT_EQ(TextOf(path), "pulled again");
    opened = ReadAssetFileContent(path);
    EXPECT_EQ(SaveOver(path, opened, "second"), SaveAnswer::Saved);
    std::filesystem::remove(path);
    EXPECT_EQ(SaveOver(path, opened, "third"), SaveAnswer::Saved) << "a file that is gone has nothing to lose";

    std::filesystem::remove(path);
    std::filesystem::create_directory(path);
    EXPECT_EQ(SaveOver(path, opened, "fourth"), SaveAnswer::FileUnreadable);
    opened = ReadAssetFileContent(path);
    EXPECT_EQ(SaveOver(path, opened, "fourth"), SaveAnswer::WriteFailed) << "a folder takes no file in its place";
}
