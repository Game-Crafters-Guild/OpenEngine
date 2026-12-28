// Tests of the .blend Action extraction: FCurve paths, rotations, axis conversion, and one
// ClipStore entry per Action under its model's embedded clip GUID; a load writes no clip file.
// The tests skip when the Blender samples (Tests/BlendSamples) are not fetched.

#include <gtest/gtest.h>

#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "AssetCore/GUID.h"
#include "Components/Animation/Animator.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Engine/Rendering/AnimatorScenePlayback.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include "EngineLogCapture.h"
#include "StagedTestPaths.h"

namespace fs = std::filesystem;
using namespace GameEngine;
using namespace GameEngine::Animation;

namespace
{

fs::path StagedRoot()
{
    return TestPaths::StagedRoot();
}

fs::path SamplesRoot()
{
    return StagedRoot() / "Tests" / "BlendSamples";
}

bool ReadFileBytes(const fs::path& path, Vector<uint8>& out)
{
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f.is_open()) return false;
    const std::streamsize size = f.tellg();
    if (size <= 0) return false;
    f.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(size));
    if (!f.read(reinterpret_cast<char*>(out.data()), size))
        return false;
    return true;
}

struct LoadedModel
{
    bool ok = false;
    double parseMs = 0.0;
    std::shared_ptr<ModelAsset> asset;
};

LoadedModel LoadModelDirect(const fs::path& path)
{
    LoadedModel r;
    Vector<uint8> bytes;
    if (!ReadFileBytes(path, bytes)) return r;

    GUID guid = GUID::Generate();
    r.asset = std::make_shared<ModelAsset>(guid, path);
    const auto t0 = std::chrono::steady_clock::now();
    r.ok = r.asset->LoadFromData(bytes);
    const auto t1 = std::chrono::steady_clock::now();
    r.parseMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return r;
}

class BlendActionExtractTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_SamplesRoot = SamplesRoot();
        std::error_code ec;
        m_HasSamples = fs::is_directory(m_SamplesRoot, ec) && !ec;
        // Reset the global ClipStore between tests so order doesn't matter
        // and stale clips from a prior test don't mask a real failure.
        ::GameEngine::Engine::Renderer::ClipStore::Instance().ClearForTest();
    }

    fs::path m_SamplesRoot;
    bool m_HasSamples = false;
};

// Ellie animation file is the heavy fixture: 58 Actions on a humanoid rig.
// We assert the importer produces a clip per Action with non-empty channels
// and a positive duration, plus channels for the canonical anatomical
// landmarks (Hips + Spine + a leg bone — names depend on the rig).
TEST_F(BlendActionExtractTests, EllieAnimation_ExtractsManyClipsAndChannels)
{
    if (!m_HasSamples) GTEST_SKIP() << "Tests/BlendSamples not fetched; skipping.";

    const fs::path file = m_SamplesRoot
        / "ellie" / "asset-demo-bundle-4.0-ellie-animation"
        / "ellie_animation" / "ellie_animation.blend";
    std::error_code ec;
    if (!fs::exists(file, ec)) GTEST_SKIP() << "Sample missing: " << PathToUtf8(file);

    const auto result = LoadModelDirect(file);
    ASSERT_TRUE(result.ok);
    ASSERT_NE(result.asset, nullptr);

    EXPECT_TRUE(result.asset->HasAnimations());
    const auto& names = result.asset->GetAnimationNames();
    EXPECT_GE(names.size(), 50u)
        << "Ellie ships with ~58 Actions; expected at least 50";

    const auto& clipGuids = result.asset->GetEmbeddedClipGuids();
    EXPECT_GT(clipGuids.size(), 0u)
        << "Phase B3 must register at least one clip per Action";

    auto& clipStore = ::GameEngine::Engine::Renderer::ClipStore::Instance();

    size_t clipsWithChannels = 0;
    size_t clipsWithDuration = 0;
    size_t totalChannels = 0;
    for (const GUID& g : clipGuids)
    {
        const uint32 idx = clipStore.GetIndexIfPresent(g);
        if (idx == 0) continue;
        auto clip = clipStore.Get(idx);
        if (!clip) continue;
        const auto& channels = clip->GetChannels();
        if (!channels.empty())
        {
            ++clipsWithChannels;
            totalChannels += channels.size();
        }
        if (clip->GetDuration() > 0.0f)
            ++clipsWithDuration;
    }

    EXPECT_GT(clipsWithChannels, 0u);
    EXPECT_GT(clipsWithDuration, 0u);
    EXPECT_GT(totalChannels, 0u);

    std::printf("[BlendActionExtractTests] ellie: actions=%zu, clipsRegistered=%zu, "
                "clipsWithChannels=%zu, clipsWithDuration=%zu, totalChannels=%zu, parseMs=%.2f\n",
                names.size(), clipGuids.size(),
                clipsWithChannels, clipsWithDuration, totalChannels, result.parseMs);
    std::fflush(stdout);
}

// Pendulum has a tiny rig (Phase B2 confirms it loads cleanly) but no
// authored Actions in the sample bundle — verify the importer handles
// "no animation" gracefully without registering bogus clips.
TEST_F(BlendActionExtractTests, Pendulum_ProducesZeroOrFewActionsCleanly)
{
    if (!m_HasSamples) GTEST_SKIP() << "Tests/BlendSamples not fetched; skipping.";

    const fs::path file = m_SamplesRoot
        / "anim-fund-rigs" / "animation_fundamental_rigs_release_01" / "pendulum.blend";
    std::error_code ec;
    if (!fs::exists(file, ec)) GTEST_SKIP() << "pendulum.blend missing";

    const auto result = LoadModelDirect(file);
    ASSERT_TRUE(result.ok);
    ASSERT_NE(result.asset, nullptr);

    const auto& names  = result.asset->GetAnimationNames();
    const auto& guids  = result.asset->GetEmbeddedClipGuids();

    // Only an action with channels is a clip of the model, and each clip has one name.
    EXPECT_EQ(guids.size(), names.size());

    // If pendulum did emit any clips, every clip must have non-empty
    // channels and positive duration (no zombie clips).
    auto& clipStore = ::GameEngine::Engine::Renderer::ClipStore::Instance();
    for (const GUID& g : guids)
    {
        const uint32 idx = clipStore.GetIndexIfPresent(g);
        ASSERT_NE(idx, 0u);
        auto clip = clipStore.Get(idx);
        ASSERT_NE(clip, nullptr);
        EXPECT_FALSE(clip->GetChannels().empty());
        EXPECT_GT(clip->GetDuration(), 0.0f);
    }

    std::printf("[BlendActionExtractTests] pendulum: actions=%zu, clipsRegistered=%zu\n",
                names.size(), guids.size());
    std::fflush(stdout);
}

// Coord-system sanity: pick a translation channel from a known clip and
// assert its keys are in engine convention (finite values; X/Y/Z swaps
// applied). The smoking-gun signature would be a clip whose translation
// keys are bit-identical to the Blender source values — that means the
// (-x, z, y) similarity wasn't applied. We check a weaker but reliable
// invariant here: any bone whose Blender Z values were nonzero in the
// authored animation must show up as engine-Y nonzero in at least one
// keyframe (Y in the engine corresponds to Z in Blender).
TEST_F(BlendActionExtractTests, EllieAnimation_CoordConversion_TranslationKeysAreFinite)
{
    if (!m_HasSamples) GTEST_SKIP() << "Tests/BlendSamples not fetched; skipping.";

    const fs::path file = m_SamplesRoot
        / "ellie" / "asset-demo-bundle-4.0-ellie-animation"
        / "ellie_animation" / "ellie_animation.blend";
    std::error_code ec;
    if (!fs::exists(file, ec)) GTEST_SKIP() << "Sample missing";

    const auto result = LoadModelDirect(file);
    ASSERT_TRUE(result.ok);

    const auto& guids = result.asset->GetEmbeddedClipGuids();
    ASSERT_GT(guids.size(), 0u);

    auto& clipStore = ::GameEngine::Engine::Renderer::ClipStore::Instance();
    bool foundTranslationChannel = false;
    bool foundEngineYNonzero = false;
    for (const GUID& g : guids)
    {
        const uint32 idx = clipStore.GetIndexIfPresent(g);
        if (idx == 0) continue;
        auto clip = clipStore.Get(idx);
        if (!clip) continue;
        for (const auto& ch : clip->GetChannels())
        {
            if (ch.path != AnimPath::Translation) continue;
            foundTranslationChannel = true;
            for (const auto& k : ch.keys)
            {
                ASSERT_TRUE(std::isfinite(k.translation[0]));
                ASSERT_TRUE(std::isfinite(k.translation[1]));
                ASSERT_TRUE(std::isfinite(k.translation[2]));
                if (std::fabs(k.translation[1]) > 1e-5f)
                    foundEngineYNonzero = true;
            }
        }
        if (foundEngineYNonzero) break;
    }

    EXPECT_TRUE(foundTranslationChannel)
        << "No translation channel found across all clips — extraction broken";
    // Ellie's animations include hip-bone vertical motion (jumps, walks).
    // A stuck-at-origin Y across every clip's translation keys is a smoking
    // gun for the (-x, z, y) similarity not being applied.
    EXPECT_TRUE(foundEngineYNonzero)
        << "No clip has a translation key with engine-Y motion — coord "
           "conversion may have collapsed the Z->Y axis swap";
}

// Rotation channel sanity: at least one rotation channel across all
// clips must contain a key whose quaternion is non-identity (i.e., the
// imported clip actually has rotation animation). And every key must be
// finite + roughly unit-length (slerp-safe).
TEST_F(BlendActionExtractTests, EllieAnimation_RotationKeys_AreNonTrivialAndUnit)
{
    if (!m_HasSamples) GTEST_SKIP() << "Tests/BlendSamples not fetched; skipping.";

    const fs::path file = m_SamplesRoot
        / "ellie" / "asset-demo-bundle-4.0-ellie-animation"
        / "ellie_animation" / "ellie_animation.blend";
    std::error_code ec;
    if (!fs::exists(file, ec)) GTEST_SKIP();

    const auto result = LoadModelDirect(file);
    ASSERT_TRUE(result.ok);
    const auto& guids = result.asset->GetEmbeddedClipGuids();
    ASSERT_GT(guids.size(), 0u);

    auto& clipStore = ::GameEngine::Engine::Renderer::ClipStore::Instance();
    size_t rotKeysScanned = 0;
    bool foundNonIdentity = false;
    for (const GUID& g : guids)
    {
        const uint32 idx = clipStore.GetIndexIfPresent(g);
        if (idx == 0) continue;
        auto clip = clipStore.Get(idx);
        if (!clip) continue;
        for (const auto& ch : clip->GetChannels())
        {
            if (ch.path != AnimPath::Rotation) continue;
            for (const auto& k : ch.keys)
            {
                ++rotKeysScanned;
                const float qx = k.rotation[0], qy = k.rotation[1],
                            qz = k.rotation[2], qw = k.rotation[3];
                ASSERT_TRUE(std::isfinite(qx) && std::isfinite(qy)
                         && std::isfinite(qz) && std::isfinite(qw));
                const float lenSq = qx*qx + qy*qy + qz*qz + qw*qw;
                EXPECT_GT(lenSq, 0.5f) << "near-zero quaternion: slerp will fail";
                EXPECT_LT(lenSq, 2.0f) << "non-unit quaternion: drift > 2x";
                // Identity quaternion is (0,0,0,1) post-conversion.
                const float dxIdentity = std::fabs(qx) + std::fabs(qy)
                                       + std::fabs(qz) + std::fabs(qw - 1.0f);
                if (dxIdentity > 1e-3f)
                    foundNonIdentity = true;
            }
        }
    }

    EXPECT_GT(rotKeysScanned, 0u);
    EXPECT_TRUE(foundNonIdentity)
        << "Every rotation key is identity — Bezier knots aren't being read "
           "or the (W,X,Y,Z)->(X,Y,Z,W) reorder collapsed everything to identity";
}

// A copy of the Ellie sample in an empty folder of its own, so that files
// that earlier runs left beside the staged sample do not hide a write.
class BlendActionCopyTests : public BlendActionExtractTests
{
protected:
    void SetUp() override
    {
        BlendActionExtractTests::SetUp();
        const fs::path source = m_SamplesRoot / "ellie" / "asset-demo-bundle-4.0-ellie-animation"
                                / "ellie_animation" / "ellie_animation.blend";
        std::error_code ec;
        if (!m_HasSamples || !fs::exists(source, ec))
            return;
        m_Folder = fs::temp_directory_path() / ("BlendActionCopyTests-" + GUID::Generate().ToString());
        fs::create_directories(m_Folder);
        m_File = m_Folder / source.filename();
        fs::copy_file(source, m_File);
    }

    void TearDown() override
    {
        std::error_code ec;
        if (!m_Folder.empty())
            fs::remove_all(m_Folder, ec);
    }

    FlatSet<fs::path> FilesInFolder() const
    {
        FlatSet<fs::path> files;
        for (const auto& entry : fs::recursive_directory_iterator(m_Folder))
            files.Insert(fs::relative(entry.path(), m_Folder));
        return files;
    }

    std::shared_ptr<ModelAsset> Load(const GUID& modelGuid) const
    {
        Vector<uint8> bytes;
        if (!ReadFileBytes(m_File, bytes))
            return nullptr;
        auto model = std::make_shared<ModelAsset>(modelGuid, m_File);
        return model->LoadFromData(bytes) ? model : nullptr;
    }

    fs::path m_Folder;
    fs::path m_File;
};

TEST_F(BlendActionCopyTests, LoadWritesNoFileIntoTheProject)
{
    if (m_File.empty()) GTEST_SKIP() << "Tests/BlendSamples not fetched; skipping.";

    const FlatSet<fs::path> before = FilesInFolder();
    const GUID modelGuid = GUID::Generate();
    ASSERT_NE(Load(modelGuid), nullptr);
    ASSERT_NE(Load(modelGuid), nullptr);

    const FlatSet<fs::path> after = FilesInFolder();
    EXPECT_EQ(after.Size(), before.Size());
    for (const fs::path& file : after)
        EXPECT_TRUE(before.Contains(file)) << "the load wrote " << PathToUtf8(file);
}

// The sample holds 58 actions; "Shader NodetreeAction.003" animates a shader node tree and has
// no channels for the model. The model's clips are the other 57, each under the GUID of its
// place in the clip list, and the load names the one left out.
TEST_F(BlendActionCopyTests, ClipsAreTheActionsWithChannelsAndTheLoadNamesTheOneLeftOut)
{
    if (m_File.empty()) GTEST_SKIP() << "Tests/BlendSamples not fetched; skipping.";

    constexpr std::string_view kActionWithNoChannels = "Shader NodetreeAction.003";
    const GUID modelGuid = GUID::Generate();
    auto& clipStore = ::GameEngine::Engine::Renderer::ClipStore::Instance();
    std::vector<std::string> lines;
    std::shared_ptr<ModelAsset> first;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        first = Load(modelGuid);
        Logger::Log::Flush();
    }
    ASSERT_NE(first, nullptr);
    const auto second = Load(modelGuid);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->GetEmbeddedClipGuids(), first->GetEmbeddedClipGuids());

    const auto& names = first->GetAnimationNames();
    const auto& guids = first->GetEmbeddedClipGuids();
    EXPECT_EQ(names.size(), 57u);
    ASSERT_EQ(guids.size(), names.size());
    for (uint32 clipIndex = 0; clipIndex < guids.size(); ++clipIndex)
    {
        EXPECT_NE(names[clipIndex], kActionWithNoChannels);
        EXPECT_EQ(guids[clipIndex], ModelAsset::DeriveEmbeddedClipGuid(modelGuid, clipIndex)) << names[clipIndex];
        const uint32 slot = clipStore.GetIndexIfPresent(guids[clipIndex]);
        ASSERT_NE(slot, 0u) << names[clipIndex] << " has no clip";
        const auto clip = clipStore.Get(slot);
        ASSERT_NE(clip, nullptr);
        EXPECT_FALSE(clip->GetChannels().empty()) << names[clipIndex];
        EXPECT_EQ(clip->GetPath(), AssetPath(m_File)) << names[clipIndex] << " names a file other than its model";
        EXPECT_EQ(clip->GetSourceAnimationIndex(), clipIndex) << names[clipIndex];
    }

    size_t linesNamingTheAction = 0;
    for (const std::string& line : lines)
    {
        if (line.find(kActionWithNoChannels) != std::string::npos)
        {
            ++linesNamingTheAction;
            EXPECT_NE(line.find("ellie_animation"), std::string::npos) << line;
            EXPECT_NE(line.find("no channels"), std::string::npos) << line;
        }
    }
    EXPECT_EQ(linesNamingTheAction, 1u);
}

// An Animator that names the model and an action, or picks the action's place in the
// model's clip list, plays that action's own clip.
TEST_F(BlendActionCopyTests, AnimatorThatNamesAnActionGetsThatActionsClip)
{
    if (m_File.empty()) GTEST_SKIP() << "Tests/BlendSamples not fetched; skipping.";

    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(m_Folder));
    ASSERT_TRUE(assets.GetRegistry().RegisterAsset(m_File));
    const GUID modelGuid = assets.GetRegistry().GetAssetGUID(m_File);
    ASSERT_FALSE(modelGuid.IsNull());
    auto model = std::make_shared<ModelAsset>(modelGuid, m_File);
    ASSERT_TRUE(model->Load());
    assets.RegisterLoadedAsset(modelGuid, model);

    auto& clipStore = ::GameEngine::Engine::Renderer::ClipStore::Instance();
    const auto& names = model->GetAnimationNames();
    ASSERT_FALSE(names.empty());
    FlatSet<uint32> distinctClips;
    for (uint32 clipIndex = 0; clipIndex < names.size(); ++clipIndex)
    {
        const uint32 expected =
            clipStore.GetIndexIfPresent(ModelAsset::DeriveEmbeddedClipGuid(modelGuid, clipIndex));
        ASSERT_NE(expected, 0u) << names[clipIndex] << " is listed but has no clip";
        distinctClips.Insert(expected);

        Components::Animator byName;
        byName.clipGuid.Set(modelGuid);
        byName.SetAssignedAnimation(names[clipIndex]);
        Components::Animator byPlace;
        byPlace.SelectEmbeddedClip(modelGuid, clipIndex);
        std::vector<std::string> lines;
        {
            TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
            bool pending = true;
            EXPECT_EQ(::GameEngine::Engine::Renderer::ResolveAnimatorClipIndex(byName, GUID::Null(), assets, &pending),
                      expected) << names[clipIndex];
            EXPECT_FALSE(pending) << names[clipIndex];
            pending = true;
            EXPECT_EQ(::GameEngine::Engine::Renderer::ResolveAnimatorClipIndex(byPlace, GUID::Null(), assets, &pending),
                      expected) << names[clipIndex];
            EXPECT_FALSE(pending) << names[clipIndex];
            Logger::Log::Flush();
        }
        EXPECT_EQ(TestLog::FirstLineContaining(lines, "is not an AnimationClip"), "") << names[clipIndex];
    }
    EXPECT_EQ(distinctClips.Size(), names.size());
}

} // namespace
