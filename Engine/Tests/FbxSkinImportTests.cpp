// An FBX text file with a skin deformer and clusters loads as a skinned mesh: each written bone keeps its name and
// parent, each vertex keeps its written weights, and each inverse bind undoes its bone's rest world. The walk's clip
// keeps its length and its swings. The loader runs with its default options (X mirrored), with no GPU.

#include <gtest/gtest.h>

#include "Animation/AnimationClip.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "AssetCore/GUID.h"
#include "Assets/FbxLoaderOptions.h"
#include "Assets/ModelAsset.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "FbxTestFiles.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Matrix4x4.h"
#include "ModelAssetFbxTestAccess.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <string_view>

namespace
{

using GameEngine::GUID;
using GameEngine::ModelAsset;
using GameEngine::uint32;
using GameEngine::Animation::AnimChannel;
using GameEngine::Animation::AnimPath;
using GameEngine::Animation::SkeletonData;
using GameEngine::Mathematics::Matrix4x4;
using GameEngine::Mathematics::Vector3;
namespace TestFiles = GameEngine::TestFiles;

constexpr float kMeters = 1.0e-4f;
constexpr float kWeight = 1.0e-5f;
constexpr float kDegrees = 1.0e-2f;
constexpr uint32 kNoBone = ~0u;

// The rest position the loader gives a written bone: meters, with X mirrored by the default options.
Vector3 EnginePosition(const TestFiles::FbxHumanoid& humanoid, int bone)
{
    const Vector3 position = TestFiles::FbxHumanoidRestPosition(humanoid, bone);
    return Vector3(-position.x, position.y, position.z);
}

uint32 BoneIndex(const SkeletonData& skeleton, std::string_view name)
{
    const auto found = std::find(skeleton.BoneNames.begin(), skeleton.BoneNames.end(), name);
    return found == skeleton.BoneNames.end() ? kNoBone : static_cast<uint32>(found - skeleton.BoneNames.begin());
}

// The index of the vertex at `at`, or the vertex count when no vertex is there.
size_t VertexAt(const GameEngine::Mesh& mesh, const Vector3& at)
{
    for (size_t vertex = 0; vertex < mesh.Vertices.size(); ++vertex)
    {
        const float* position = mesh.Vertices[vertex].Position;
        if (std::fabs(position[0] - at.x) < kMeters && std::fabs(position[1] - at.y) < kMeters &&
            std::fabs(position[2] - at.z) < kMeters)
            return vertex;
    }
    return mesh.Vertices.size();
}

const AnimChannel* ChannelOf(const GameEngine::Animation::AnimationClip& clip, std::string_view bone, AnimPath path)
{
    for (const AnimChannel& channel : clip.GetChannels())
        if (channel.path == path && channel.targetName == bone && !channel.keys.empty())
            return &channel;
    return nullptr;
}

const GameEngine::Animation::AnimKeyframe* KeyAt(const AnimChannel& channel, float time)
{
    constexpr float kSeconds = 1.0e-3f;
    for (const auto& key : channel.keys)
        if (std::fabs(key.time - time) < kSeconds)
            return &key;
    return nullptr;
}

Matrix4x4 RestWorld(const SkeletonData& skeleton, uint32 bone)
{
    Matrix4x4 world = Matrix4x4::Identity();
    for (int32_t at = static_cast<int32_t>(bone); at >= 0; at = skeleton.Parent[static_cast<size_t>(at)])
        world = Matrix4x4::FromColumnMajor(&skeleton.RestLocalMatrix[static_cast<size_t>(at) * 16u]) * world;
    return world;
}

class FbxSkinImport : public testing::Test
{
  protected:
    void TearDown() override { GameEngine::Engine::Renderer::ClipStore::Instance().ClearForTest(); }

    const SkeletonData& Load(ModelAsset& model, const GameEngine::Vector<GameEngine::uint8>& bytes)
    {
        static const SkeletonData kEmpty;
        if (!GameEngine::ModelAssetFbxTestAccess::Load(model, bytes, GameEngine::FbxLoaderOptions{}))
        {
            ADD_FAILURE() << "the written FBX did not load";
            return kEmpty;
        }
        const SkeletonData* skeleton = GameEngine::Engine::Renderer::SkeletonStore::Instance().Get(model.GetSkeletonId());
        if (!skeleton)
        {
            ADD_FAILURE() << "the written FBX gave no skeleton";
            return kEmpty;
        }
        return *skeleton;
    }
};

} // namespace

TEST_F(FbxSkinImport, EachBoneKeepsItsNameParentAndRestPosition)
{
    const TestFiles::FbxHumanoid humanoid = TestFiles::kFbxTargetHumanoid;
    ModelAsset model(GUID::Generate(), "target.fbx");
    const SkeletonData& skeleton = Load(model, TestFiles::SkinnedHumanoidFbx(humanoid));
    ASSERT_GT(skeleton.BoneCount, 0u);

    for (int bone = 0; bone < static_cast<int>(TestFiles::FbxHumanoidBones().size()); ++bone)
    {
        const char* name = TestFiles::FbxHumanoidBoneName(humanoid.Naming, bone);
        const uint32 index = BoneIndex(skeleton, name);
        ASSERT_NE(index, kNoBone) << name;
        const int32_t parent = skeleton.Parent[index];
        ASSERT_GE(parent, 0) << name;
        const int parentRow = TestFiles::FbxHumanoidBones()[static_cast<size_t>(bone)].Parent;
        if (parentRow < 0)
            EXPECT_LT(skeleton.Parent[static_cast<size_t>(parent)], 0) << name << " does not hang from the scene root";
        else
            EXPECT_EQ(skeleton.BoneNames[static_cast<size_t>(parent)],
                      TestFiles::FbxHumanoidBoneName(humanoid.Naming, parentRow))
                << name;

        const Matrix4x4 world = RestWorld(skeleton, index);
        const Vector3 expected = EnginePosition(humanoid, bone);
        EXPECT_NEAR(world[3].x, expected.x, kMeters) << name;
        EXPECT_NEAR(world[3].y, expected.y, kMeters) << name;
        EXPECT_NEAR(world[3].z, expected.z, kMeters) << name;
    }
}

// The hip of the source carries a baked turn, so its inverse bind holds a rotation as well as a translation.
TEST_F(FbxSkinImport, EachInverseBindUndoesItsBoneRestWorld)
{
    for (const TestFiles::FbxHumanoid& humanoid : {TestFiles::kFbxTargetHumanoid, TestFiles::kFbxSourceHumanoid})
    {
        ModelAsset model(GUID::Generate(), "character.fbx");
        const SkeletonData& skeleton = Load(model, TestFiles::SkinnedHumanoidFbx(humanoid));
        ASSERT_EQ(skeleton.InverseBind.size(), static_cast<size_t>(skeleton.BoneCount) * 16u);

        for (int bone = 0; bone < static_cast<int>(TestFiles::FbxHumanoidBones().size()); ++bone)
        {
            const char* name = TestFiles::FbxHumanoidBoneName(humanoid.Naming, bone);
            const uint32 index = BoneIndex(skeleton, name);
            ASSERT_NE(index, kNoBone) << name;
            const Matrix4x4 inverseBind = Matrix4x4::FromColumnMajor(&skeleton.InverseBind[index * 16u]);
            const Matrix4x4 product = inverseBind * RestWorld(skeleton, index);
            for (int column = 0; column < 4; ++column)
                for (int row = 0; row < 4; ++row)
                    EXPECT_NEAR(product[column][row], column == row ? 1.0f : 0.0f, kMeters)
                        << name << " [" << column << "][" << row << "]";
        }
    }
}

TEST_F(FbxSkinImport, EachVertexKeepsItsWrittenWeights)
{
    const TestFiles::FbxHumanoid humanoid = TestFiles::kFbxTargetHumanoid;
    ModelAsset model(GUID::Generate(), "target.fbx");
    const SkeletonData& skeleton = Load(model, TestFiles::SkinnedHumanoidFbx(humanoid));
    ASSERT_EQ(model.GetMeshCount(), 1u);
    const GameEngine::Mesh& mesh = model.GetMesh(0);
    ASSERT_TRUE(mesh.IsSkinned());
    const auto& bones = TestFiles::FbxHumanoidBones();
    ASSERT_EQ(mesh.Vertices.size(), bones.size() * 3u);
    ASSERT_EQ(mesh.Joints0.size(), mesh.Vertices.size() * 4u);
    ASSERT_EQ(mesh.Weights0.size(), mesh.Vertices.size() * 4u);

    const float side = TestFiles::FbxText::kTriangleSide;
    const Vector3 cornerOffsets[3] = {Vector3(0.0f, 0.0f, 0.0f), Vector3(-side, 0.0f, 0.0f), Vector3(0.0f, 0.0f, side)};
    for (int bone = 0; bone < static_cast<int>(bones.size()); ++bone)
    {
        const char* name = TestFiles::FbxHumanoidBoneName(humanoid.Naming, bone);
        const int parentRow = bones[static_cast<size_t>(bone)].Parent;
        for (int corner = 0; corner < 3; ++corner)
        {
            const Vector3 at = EnginePosition(humanoid, bone) + cornerOffsets[corner];
            const size_t vertex = VertexAt(mesh, at);
            ASSERT_LT(vertex, mesh.Vertices.size()) << name << " corner " << corner;

            std::map<std::string, float> expected{{name, 1.0f}};
            if (corner == 2 && parentRow >= 0)
            {
                expected[name] = 1.0f - TestFiles::FbxText::kParentShare;
                expected[TestFiles::FbxHumanoidBoneName(humanoid.Naming, parentRow)] = TestFiles::FbxText::kParentShare;
            }
            std::map<std::string, float> loaded;
            for (size_t slot = 0; slot < 4u; ++slot)
            {
                const float weight = mesh.Weights0[vertex * 4u + slot];
                if (weight > 0.0f)
                    loaded[skeleton.BoneNames.at(mesh.Joints0[vertex * 4u + slot])] += weight;
            }
            ASSERT_EQ(loaded.size(), expected.size()) << name << " corner " << corner;
            for (const auto& [boneName, weight] : expected)
                EXPECT_NEAR(loaded[boneName], weight, kWeight) << name << " corner " << corner << " to " << boneName;
        }
    }
}

TEST_F(FbxSkinImport, TheWalkClipKeepsItsLengthAndSwings)
{
    const TestFiles::FbxHumanoid humanoid = TestFiles::kFbxSourceHumanoid;
    ModelAsset model(GUID::Generate(), "walk.fbx");
    Load(model, TestFiles::WalkingHumanoidFbx(humanoid));
    EXPECT_EQ(model.GetMeshCount(), 0u);
    auto& clips = GameEngine::Engine::Renderer::ClipStore::Instance();
    const auto clip = clips.Get(clips.GetIndexIfPresent(ModelAsset::DeriveEmbeddedClipGuid(model.GetGUID(), 0)));
    ASSERT_TRUE(clip);
    EXPECT_NEAR(clip->GetDuration(), TestFiles::kFbxWalkSeconds, kMeters);

    const struct
    {
        int Bone;
        float Degrees;
    } swings[] = {{TestFiles::kFbxLeftShoulder, TestFiles::kFbxWalkShoulderSwingDegrees},
                  {TestFiles::kFbxLeftUpperLeg, TestFiles::kFbxWalkUpperLegSwingDegrees},
                  {TestFiles::kFbxSpine, TestFiles::kFbxWalkSpineSwingDegrees}};
    for (const auto& swing : swings)
    {
        const char* name = TestFiles::FbxHumanoidBoneName(humanoid.Naming, swing.Bone);
        const AnimChannel* channel = ChannelOf(*clip, name, AnimPath::Rotation);
        ASSERT_NE(channel, nullptr) << name;
        const auto* first = KeyAt(*channel, 0.0f);
        const auto* peak = KeyAt(*channel, 0.5f * TestFiles::kFbxWalkSeconds);
        ASSERT_NE(first, nullptr) << name;
        ASSERT_NE(peak, nullptr) << name;
        float dot = 0.0f;
        for (int i = 0; i < 4; ++i)
            dot += first->rotation[i] * peak->rotation[i];
        const float degrees = GameEngine::Mathematics::ToDegrees(2.0f * std::acos(std::min(std::fabs(dot), 1.0f)));
        EXPECT_NEAR(degrees, swing.Degrees, kDegrees) << name;
    }

    const AnimChannel* hips =
        ChannelOf(*clip, TestFiles::FbxHumanoidBoneName(humanoid.Naming, TestFiles::kFbxHips), AnimPath::Translation);
    ASSERT_NE(hips, nullptr);
    const auto* last = KeyAt(*hips, TestFiles::kFbxWalkSeconds);
    ASSERT_NE(last, nullptr);
    const Vector3 end = EnginePosition(humanoid, TestFiles::kFbxHips) + Vector3(0.0f, 0.0f, TestFiles::kFbxWalkStrideMeters);
    EXPECT_NEAR(last->translation[0], end.x, kMeters);
    EXPECT_NEAR(last->translation[1], end.y, kMeters);
    EXPECT_NEAR(last->translation[2], end.z, kMeters);
}

TEST_F(FbxSkinImport, AReloadSetsANewSkeletonWriteStamp)
{
    auto& store = GameEngine::Engine::Renderer::SkeletonStore::Instance();
    ModelAsset model(GUID::Generate(), "target.fbx");
    const GameEngine::Vector<GameEngine::uint8> bytes = TestFiles::SkinnedHumanoidFbx(TestFiles::kFbxTargetHumanoid);
    Load(model, bytes);
    const uint32 skeletonId = model.GetSkeletonId();
    ASSERT_NE(skeletonId, 0u);
    const GameEngine::uint64 loaded = store.GetSkeletonWriteStamp(skeletonId);

    Load(model, bytes);
    ASSERT_EQ(model.GetSkeletonId(), skeletonId) << "a reload in place keeps the skeleton id";
    EXPECT_NE(store.GetSkeletonWriteStamp(skeletonId), loaded);
}
