// Humanoid rig work-out on FBX characters that the tests write.
//
// A model load through the asset manager keeps the humanoid rig that ModelAsset::PostLoad works out and writes no
// rig file. An edited rig that the model's settings name replaces the automatic rig. A static prop runs no rig
// heuristic. The characters come from FbxTestFiles.h and are written into a temporary project folder for each test.

#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "AssetCore/GUID.h"

#include "Animation/Humanoid/HumanoidImport.h"
#include "Animation/Humanoid/HumanoidNameMatcher.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Assets/ModelAssetSettings.h"
#include "Animation/Skeleton/SkeletonProfile.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Logger/Logger.h"
#include "EngineLogCapture.h"
#include "FbxTestFiles.h"
#include "HumanoidRetargetTestUtils.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include "StagedTestPaths.h"
#include "Types/Types.h"

using namespace GameEngine;

namespace
{

using TestUtils::SidecarFor;

constexpr const char* kSkeletonProfile = "Assets/SkeletonProfiles/HumanoidStandard.profile.json";

// Staged fixture mirror root (StageTestAssets); see StagedTestPaths.h.
std::filesystem::path StagedRoot()
{
    return TestPaths::StagedRoot();
}

// Writes the skinned character, the walk and a static prop into a temporary project with an asset store, and mounts
// the staged Assets folder as the editor source, where SkeletonProfiles/ holds the profile that PostLoad reads.
class HumanoidPostLoadFixture : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        std::error_code error;
        ASSERT_TRUE(std::filesystem::exists(StagedRoot() / kSkeletonProfile, error)) << "the staged profile is missing";

        m_ProjectDir = std::filesystem::temp_directory_path() / ("GE_RigPostLoad_" + GUID::Generate().ToString());
        const std::filesystem::path assets = m_ProjectDir / "Assets";
        ASSERT_TRUE(std::filesystem::create_directories(assets, error)) << assets.string();
        m_Character = assets / "Character.fbx";
        m_WalkClip = assets / "Walk.fbx";
        m_Prop = assets / "Crate.fbx";
        ASSERT_TRUE(TestFiles::WriteTestFile(m_Character, TestFiles::SkinnedHumanoidFbx(TestFiles::kFbxTargetHumanoid)));
        ASSERT_TRUE(TestFiles::WriteTestFile(m_WalkClip, TestFiles::WalkingHumanoidFbx(TestFiles::kFbxSourceHumanoid)));
        ASSERT_TRUE(TestFiles::WriteTestFile(m_Prop, TestFiles::ClosedUnitCubeFbxAscii(1, 1, 2, 1, 0, 1)));

        m_AssetManager = std::make_unique<AssetManager>();
        ASSERT_TRUE(m_AssetManager->Initialize());

        AssetSourceDesc projectSource;
        projectSource.Alias            = std::string(kAssetSourceAliasProject);
        projectSource.Root             = assets;
        projectSource.DerivedIdentity  = true;
        // The store keeps the model's settings: the edited rig is named by one.
        projectSource.AuthoritativeDbFile = m_ProjectDir / "AssetDatabase.assetdb";
        projectSource.CacheRoot        = m_ProjectDir / "Derived" / "AssetDatabase";
        projectSource.Priority         = 100;
        ASSERT_TRUE(m_AssetManager->RegisterSource(projectSource));

        AssetSourceDesc editorSource;
        editorSource.Alias            = std::string(kAssetSourceAliasEditor);
        editorSource.Root             = StagedRoot() / "Assets";
        editorSource.DerivedIdentity  = true;
        editorSource.Priority         = 50;
        ASSERT_TRUE(m_AssetManager->RegisterSource(editorSource));
    }

    void TearDown() override
    {
        if (m_AssetManager) m_AssetManager->Shutdown();
        m_AssetManager.reset();
        std::error_code error;
        std::filesystem::remove_all(m_ProjectDir, error);
    }

    // Trigger the asset-loading task path so ModelAsset::PostLoad runs in a
    // proper AssetManager-thread context (where GetThreadCurrent returns
    // m_AssetManager).
    SharedPtr<ModelAsset> LoadModelSync(const std::filesystem::path& modelPath)
    {
        const GUID guid = m_AssetManager->ResolveAssetGuid(modelPath);
        EXPECT_FALSE(guid.IsNull()) << "Failed to resolve GUID for " << modelPath.string();
        if (guid.IsNull()) return nullptr;
        auto fut = m_AssetManager->LoadAssetAsync(guid);
        auto asset = fut.get();
        return std::dynamic_pointer_cast<ModelAsset>(asset);
    }

    std::filesystem::path m_ProjectDir;
    std::filesystem::path m_Character;
    std::filesystem::path m_WalkClip;
    std::filesystem::path m_Prop;
    std::unique_ptr<AssetManager> m_AssetManager;
};

// The skinned character keeps an automatic rig with a bone map and chains, and its load writes no rig file.
TEST_F(HumanoidPostLoadFixture, SkinnedCharacterKeepsItsRig)
{
    auto model = LoadModelSync(m_Character);
    ASSERT_NE(model, nullptr);
    ASSERT_EQ(model->GetState(), AssetState::Loaded);

    std::error_code error;
    EXPECT_FALSE(std::filesystem::exists(SidecarFor(m_Character), error)) << "a model load wrote a rig file";

    // The model keeps the rig it works out: auto flag set, BoneMap populated, profileRef present.
    const auto& rig = model->GetHumanoidRig();
    ASSERT_TRUE(rig);
    EXPECT_EQ(rig->GetGUID(), ModelAsset::DeriveHumanoidRigGuid(model->GetGUID()));
    EXPECT_TRUE(rig->AutoGenerated());
    EXPECT_FALSE(rig->ProfileRef().IsNull()) << "ProfileRef must point at HumanoidStandard";
    EXPECT_GT(rig->BoneMap().size(), 0u);
    EXPECT_GT(rig->Chains().size(), 0u);
}

// The walk has no mesh: its animation alone makes it a rig candidate.
TEST_F(HumanoidPostLoadFixture, WalkClipKeepsItsRig)
{
    auto model = LoadModelSync(m_WalkClip);
    ASSERT_NE(model, nullptr);
    ASSERT_EQ(model->GetState(), AssetState::Loaded);

    std::error_code error;
    EXPECT_FALSE(std::filesystem::exists(SidecarFor(m_WalkClip), error)) << "a model load wrote a rig file";
    const auto& rig = model->GetHumanoidRig();
    ASSERT_TRUE(rig);
    EXPECT_TRUE(rig->AutoGenerated());
    EXPECT_GT(rig->BoneMap().size(), 0u);
}

TEST_F(HumanoidPostLoadFixture, EditedRigNamedByTheModelIsPublished)
{
    // Simulate a user editing the rig: the edited file is named by the model's key.
    auto model = LoadModelSync(m_Character);
    ASSERT_NE(model, nullptr);
    ASSERT_TRUE(model->GetHumanoidRig());
    const auto sidecar = SidecarFor(m_Character);
    std::error_code error;
    Animation::HumanoidRig rig(GUID(), sidecar);
    ASSERT_TRUE(rig.LoadFromData([&] { Vector<uint8> b; EXPECT_TRUE(model->GetHumanoidRig()->SaveToData(b)); return b; }()));
    rig.SetAutoGenerated(false); // user-saved
    ASSERT_TRUE(rig.SaveToPath(sidecar));
    ASSERT_TRUE(m_AssetManager->GetRegistry().SetMetaValue(
        m_Character, ModelAssetSettings::kHumanoidRigKey,
        "[path=\"" + sidecar.filename().string() + "\" guid=\"" + m_AssetManager->ResolveAssetGuid(sidecar).ToString() +
            "\"]"));
    const auto sizeBefore = std::filesystem::file_size(sidecar, error);

    // Reload the model: it publishes the edited rig and leaves the file as it is.
    ASSERT_EQ(m_AssetManager->ReloadAssetNow(model->GetGUID()), ReloadOutcome::Reloaded);
    ASSERT_TRUE(model->GetHumanoidRig());
    EXPECT_FALSE(model->GetHumanoidRig()->AutoGenerated()) << "the model did not publish its edited rig";
    EXPECT_EQ(std::filesystem::file_size(sidecar, error), sizeBefore);
}

// An FBX with one mesh, no skin and no animation gets a node skeleton from the loader, but it is not a humanoid
// candidate: the load runs no rig heuristic and writes no sidecar.
TEST_F(HumanoidPostLoadFixture, StaticPropRunsNoRigHeuristic)
{
    std::vector<std::string> lines;
    SharedPtr<ModelAsset> model;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("capture live");
        model = LoadModelSync(m_Prop);
        Logger::Log::Flush();
    }
    ASSERT_NE(model, nullptr);
    EXPECT_EQ(model->GetState(), AssetState::Loaded);
    EXPECT_NE(model->GetSkeletonId(), 0u) << "the loader gave the static model no node skeleton";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "capture live"), 1u) << "the log capture saw nothing";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "AutoImportHumanoidRig"), 0u);
    EXPECT_FALSE(model->GetHumanoidRig());
    std::error_code error;
    EXPECT_FALSE(std::filesystem::exists(SidecarFor(m_Prop), error));
}

// A glTF with one mesh node, no skin and no animation gets a node skeleton from the loader,
// but it is not a humanoid candidate: the load runs no rig heuristic and writes no sidecar.
TEST(HumanoidAutoImport, StaticGltfRunsNoRigHeuristic)
{
    const auto profile = StagedRoot() / kSkeletonProfile;
    std::error_code error;
    ASSERT_TRUE(std::filesystem::exists(profile, error)) << "staged profile missing at " << profile.string();

    const auto root = std::filesystem::temp_directory_path() / ("GE_StaticGltf_" + GUID::Generate().ToString());
    std::filesystem::create_directories(root);
    const auto model = root / "Corner_Exterior_Wood.gltf";
    std::ofstream(model) << R"({"asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"name": "Corner_Exterior_Wood", "mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]})";

    std::vector<std::string> lines;
    {
        AssetManager assets;
        ASSERT_TRUE(assets.Initialize());
        AssetSourceDesc projectSource;
        projectSource.Alias = std::string(kAssetSourceAliasProject);
        projectSource.Root = root;
        projectSource.DerivedIdentity = true;
        projectSource.Priority = 100;
        ASSERT_TRUE(assets.RegisterSource(projectSource));
        AssetSourceDesc editorSource;
        editorSource.Alias = std::string(kAssetSourceAliasEditor);
        editorSource.Root = StagedRoot() / "Assets";
        editorSource.DerivedIdentity = true;
        editorSource.Priority = 50;
        ASSERT_TRUE(assets.RegisterSource(editorSource));

        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("capture live");
        const GUID guid = assets.ResolveAssetGuid(model);
        ASSERT_FALSE(guid.IsNull());
        const auto loaded = std::dynamic_pointer_cast<ModelAsset>(assets.LoadAssetAsync(guid).get());
        ASSERT_NE(loaded, nullptr);
        EXPECT_EQ(loaded->GetState(), AssetState::Loaded);
        EXPECT_NE(loaded->GetSkeletonId(), 0u) << "the loader gave the static model no node skeleton";
        Logger::Log::Flush();
        assets.Shutdown();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "capture live"), 1u) << "the log capture saw nothing";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "AutoImportHumanoidRig"), 0u);
    EXPECT_FALSE(std::filesystem::exists(SidecarFor(model), error));
    std::filesystem::remove_all(root, error);
}

// A four-legged creature from the optional Assets/Models/FBXTest/ payload; empty when absent.
std::filesystem::path CreatureFbx(const char* fileName)
{
    const auto p = StagedRoot() / "Assets/Models/FBXTest" / fileName;
    std::error_code error;
    if (std::filesystem::exists(p, error) && !error)
        return p;
    return {};
}

bool ReadAllBytes(const std::filesystem::path& path, Vector<uint8>& out)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in)
        return false;
    const auto size = in.tellg();
    if (size <= 0)
        return false;
    in.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(size));
    return static_cast<bool>(in.read(reinterpret_cast<char*>(out.data()), size));
}

TEST(HumanoidAutoImport, FourLeggedCreatureFbxFailsStanceGate)
{
    const auto profilePath = TestPaths::StagedRoot()
        / "Assets/SkeletonProfiles/HumanoidStandard.profile.json";
    std::error_code error;
    if (!std::filesystem::exists(profilePath, error) || error)
        GTEST_SKIP() << "HumanoidStandard.profile.json not staged";

    Animation::SkeletonProfile profile(GUID(), profilePath);
    ASSERT_TRUE(profile.Load()) << profilePath.string();
    ASSERT_EQ(profile.GetState(), AssetState::Loaded);

    const char* fileNames[] = {
        "Sheep.fbx",
        "Wolf.fbx",
    };
    int ran = 0;
    for (const char* fileName : fileNames)
    {
        const auto path = CreatureFbx(fileName);
        if (path.empty())
            continue;
        Vector<uint8> bytes;
        ASSERT_TRUE(ReadAllBytes(path, bytes)) << path.string();
        ModelAsset model(GUID::Generate(), path);
        ASSERT_TRUE(model.LoadFromData(bytes)) << path.string();
        ASSERT_NE(model.GetSkeletonId(), 0u) << path.string();
        const auto* skel =
            ::GameEngine::Engine::Renderer::SkeletonStore::Instance().Get(model.GetSkeletonId());
        ASSERT_NE(skel, nullptr) << path.string();
        Animation::HumanoidNameMatcher matcher;
        EXPECT_GE(matcher.MatchSkeleton(skel->BoneNames, skel->Parent, profile).Coverage,
                  Animation::kAutoImportCoverageThreshold)
            << path.string();
        Animation::HumanoidRig rig(GUID(), std::filesystem::path{});
        EXPECT_FALSE(Animation::AutoImportHumanoidRig(*skel, profile, rig))
            << path.string();
        ++ran;
    }
    if (ran == 0)
        GTEST_SKIP() << "four-legged creature FBX not present";
}

} // namespace
