// The embedded clips of an FBX model as its load reads them: one parse of the file serves every clip,
// and each clip holds the keys of its own animation stack.

#include <gtest/gtest.h>

#include "Animation/AnimationClip.h"
#include "Animation/AnimationPose.h"
#include "Animation/EvaluationContext.h"
#include "Animation/Nodes/ClipPlayerNode.h"
#include "AssetCore/GUID.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Assets/FbxLoaderOptions.h"
#include "Assets/ModelAsset.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "EngineLogCapture.h"
#include "ModelAssetFbxTestAccess.h"
#include "TestTempDir.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using GameEngine::Animation::AnimChannel;
using GameEngine::Animation::AnimPath;
using GameEngine::Engine::Renderer::ClipStore;

// Centimeters, Y up, Z front, three animation stacks. Stack k (1 to 3) lasts k seconds. In stack k the Null
// "Mover" moves along +X to 10 * k, the bone "Hip" along +Y to 5 * k and its child bone "Knee" along +Y
// to 2 * k. The blend channel "Smile" of the mesh "Face" goes to 50 percent in stack 1 and to 80 percent in
// stack 2; stack 3 does not key it.
constexpr std::string_view kThreeStacks = R"(; FBX 7.5.0 project file
FBXHeaderExtension:  {
	FBXHeaderVersion: 1003
	FBXVersion: 7500
}
GlobalSettings:  {
	Version: 1000
	Properties70:  {
		P: "UpAxis", "int", "Integer", "",1
		P: "UpAxisSign", "int", "Integer", "",1
		P: "FrontAxis", "int", "Integer", "",2
		P: "FrontAxisSign", "int", "Integer", "",1
		P: "CoordAxis", "int", "Integer", "",0
		P: "CoordAxisSign", "int", "Integer", "",1
		P: "UnitScaleFactor", "double", "Number", "",1
		P: "OriginalUnitScaleFactor", "double", "Number", "",1
		P: "TimeMode", "enum", "", "",6
	}
}
Objects:  {
	NodeAttribute: 2001, "NodeAttribute::", "Null" {
	}
	Model: 2000, "Model::Mover", "Null" {
		Version: 232
		Properties70:  {
			P: "Lcl Translation", "Lcl Translation", "", "A",0,0,0
		}
	}
	NodeAttribute: 5001, "NodeAttribute::", "LimbNode" {
		TypeFlags: "Skeleton"
	}
	Model: 5000, "Model::Hip", "LimbNode" {
		Version: 232
		Properties70:  {
			P: "Lcl Translation", "Lcl Translation", "", "A",0,0,0
		}
	}
	NodeAttribute: 5003, "NodeAttribute::", "LimbNode" {
		TypeFlags: "Skeleton"
	}
	Model: 5002, "Model::Knee", "LimbNode" {
		Version: 232
		Properties70:  {
			P: "Lcl Translation", "Lcl Translation", "", "A",0,0,0
		}
	}
	Geometry: 4000, "Geometry::Face", "Mesh" {
		Vertices: *12 { a: 0,0,0,10,0,0,10,10,0,0,10,0 }
		PolygonVertexIndex: *4 { a: 0,1,2,-4 }
		GeometryVersion: 124
	}
	Model: 4001, "Model::Face", "Mesh" {
		Version: 232
	}
	Geometry: 4002, "Geometry::Smile", "Shape" {
		Version: 100
		Indexes: *1 { a: 2 }
		Vertices: *3 { a: 0,0,10 }
	}
	Deformer: 4003, "Deformer::Morpher", "BlendShape" {
		Version: 100
	}
	Deformer: 4004, "SubDeformer::Smile", "BlendShapeChannel" {
		Version: 100
		DeformPercent: 0
		FullWeights: *1 { a: 100 }
		Properties70:  {
			P: "DeformPercent", "Number", "", "A",0
		}
	}
	AnimationStack: 3100, "AnimStack::One", "" {
		Properties70:  {
			P: "LocalStart", "KTime", "Time", "",0
			P: "LocalStop", "KTime", "Time", "",46186158000
			P: "ReferenceStart", "KTime", "Time", "",0
			P: "ReferenceStop", "KTime", "Time", "",46186158000
		}
	}
	AnimationLayer: 3101, "AnimLayer::One", "" {
	}
	AnimationCurveNode: 3102, "AnimCurveNode::T", "T" {
		Properties70:  {
			P: "d|X", "Number", "", "A",0
		}
	}
	AnimationCurve: 3103, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *2 { a: 0,46186158000 }
		KeyValueFloat: *2 { a: 0,10 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 2 }
	}
	AnimationCurveNode: 3104, "AnimCurveNode::T", "T" {
		Properties70:  {
			P: "d|Y", "Number", "", "A",0
		}
	}
	AnimationCurve: 3105, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *2 { a: 0,46186158000 }
		KeyValueFloat: *2 { a: 0,5 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 2 }
	}
	AnimationCurveNode: 3106, "AnimCurveNode::T", "T" {
		Properties70:  {
			P: "d|Y", "Number", "", "A",0
		}
	}
	AnimationCurve: 3107, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *2 { a: 0,46186158000 }
		KeyValueFloat: *2 { a: 0,2 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 2 }
	}
	AnimationCurveNode: 3108, "AnimCurveNode::DeformPercent", "" {
		Properties70:  {
			P: "d|DeformPercent", "Number", "", "A",0
		}
	}
	AnimationCurve: 3109, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *2 { a: 0,46186158000 }
		KeyValueFloat: *2 { a: 0,50 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 2 }
	}
	AnimationStack: 3200, "AnimStack::Two", "" {
		Properties70:  {
			P: "LocalStart", "KTime", "Time", "",0
			P: "LocalStop", "KTime", "Time", "",92372316000
			P: "ReferenceStart", "KTime", "Time", "",0
			P: "ReferenceStop", "KTime", "Time", "",92372316000
		}
	}
	AnimationLayer: 3201, "AnimLayer::Two", "" {
	}
	AnimationCurveNode: 3202, "AnimCurveNode::T", "T" {
		Properties70:  {
			P: "d|X", "Number", "", "A",0
		}
	}
	AnimationCurve: 3203, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *2 { a: 0,92372316000 }
		KeyValueFloat: *2 { a: 0,20 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 2 }
	}
	AnimationCurveNode: 3204, "AnimCurveNode::T", "T" {
		Properties70:  {
			P: "d|Y", "Number", "", "A",0
		}
	}
	AnimationCurve: 3205, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *2 { a: 0,92372316000 }
		KeyValueFloat: *2 { a: 0,10 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 2 }
	}
	AnimationCurveNode: 3206, "AnimCurveNode::T", "T" {
		Properties70:  {
			P: "d|Y", "Number", "", "A",0
		}
	}
	AnimationCurve: 3207, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *2 { a: 0,92372316000 }
		KeyValueFloat: *2 { a: 0,4 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 2 }
	}
	AnimationCurveNode: 3208, "AnimCurveNode::DeformPercent", "" {
		Properties70:  {
			P: "d|DeformPercent", "Number", "", "A",0
		}
	}
	AnimationCurve: 3209, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *2 { a: 0,92372316000 }
		KeyValueFloat: *2 { a: 0,80 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 2 }
	}
	AnimationStack: 3300, "AnimStack::Three", "" {
		Properties70:  {
			P: "LocalStart", "KTime", "Time", "",0
			P: "LocalStop", "KTime", "Time", "",138558474000
			P: "ReferenceStart", "KTime", "Time", "",0
			P: "ReferenceStop", "KTime", "Time", "",138558474000
		}
	}
	AnimationLayer: 3301, "AnimLayer::Three", "" {
	}
	AnimationCurveNode: 3302, "AnimCurveNode::T", "T" {
		Properties70:  {
			P: "d|X", "Number", "", "A",0
		}
	}
	AnimationCurve: 3303, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *2 { a: 0,138558474000 }
		KeyValueFloat: *2 { a: 0,30 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 2 }
	}
	AnimationCurveNode: 3304, "AnimCurveNode::T", "T" {
		Properties70:  {
			P: "d|Y", "Number", "", "A",0
		}
	}
	AnimationCurve: 3305, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *2 { a: 0,138558474000 }
		KeyValueFloat: *2 { a: 0,15 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 2 }
	}
	AnimationCurveNode: 3306, "AnimCurveNode::T", "T" {
		Properties70:  {
			P: "d|Y", "Number", "", "A",0
		}
	}
	AnimationCurve: 3307, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *2 { a: 0,138558474000 }
		KeyValueFloat: *2 { a: 0,6 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 2 }
	}
}
Connections:  {
	C: "OO",2000,0
	C: "OO",2001,2000
	C: "OO",5000,0
	C: "OO",5001,5000
	C: "OO",5002,5000
	C: "OO",5003,5002
	C: "OO",4001,0
	C: "OO",4000,4001
	C: "OO",4003,4000
	C: "OO",4004,4003
	C: "OO",4002,4004
	C: "OO",3101,3100
	C: "OO",3102,3101
	C: "OP",3102,2000, "Lcl Translation"
	C: "OP",3103,3102, "d|X"
	C: "OO",3104,3101
	C: "OP",3104,5000, "Lcl Translation"
	C: "OP",3105,3104, "d|Y"
	C: "OO",3106,3101
	C: "OP",3106,5002, "Lcl Translation"
	C: "OP",3107,3106, "d|Y"
	C: "OO",3108,3101
	C: "OP",3108,4004, "DeformPercent"
	C: "OP",3109,3108, "d|DeformPercent"
	C: "OO",3201,3200
	C: "OO",3202,3201
	C: "OP",3202,2000, "Lcl Translation"
	C: "OP",3203,3202, "d|X"
	C: "OO",3204,3201
	C: "OP",3204,5000, "Lcl Translation"
	C: "OP",3205,3204, "d|Y"
	C: "OO",3206,3201
	C: "OP",3206,5002, "Lcl Translation"
	C: "OP",3207,3206, "d|Y"
	C: "OO",3208,3201
	C: "OP",3208,4004, "DeformPercent"
	C: "OP",3209,3208, "d|DeformPercent"
	C: "OO",3301,3300
	C: "OO",3302,3301
	C: "OP",3302,2000, "Lcl Translation"
	C: "OP",3303,3302, "d|X"
	C: "OO",3304,3301
	C: "OP",3304,5000, "Lcl Translation"
	C: "OP",3305,3304, "d|Y"
	C: "OO",3306,3301
	C: "OP",3306,5002, "Lcl Translation"
	C: "OP",3307,3306, "d|Y"
}
)";

constexpr GameEngine::uint32 kStackCount = 3;

// Logged by the clip path once for each parse of an FBX file.
constexpr std::string_view kClipParseLine = "AnimationClip: loading FBX";

// The last value of the blend channel "Smile" in each stack, as a weight from 0 to 1; a negative value means
// that the stack does not key the channel.
constexpr float kSmileWeights[kStackCount] = {0.5f, 0.8f, -1.0f};

constexpr float kTolerance = 1.0e-4f;

const AnimChannel* FindChannel(const std::vector<AnimChannel>& channels, std::string_view target, AnimPath path)
{
    for (const AnimChannel& channel : channels)
        if (channel.path == path && channel.targetName == target && !channel.keys.empty())
            return &channel;
    return nullptr;
}

std::shared_ptr<GameEngine::Animation::AnimationClip> LoadedClip(const GameEngine::GUID& modelGuid,
                                                                 GameEngine::uint32 stack)
{
    auto& store = ClipStore::Instance();
    const GameEngine::uint32 index =
        store.GetIndexIfPresent(GameEngine::ModelAsset::DeriveEmbeddedClipGuid(modelGuid, stack));
    if (index == 0)
        return nullptr;
    return store.Get(index);
}

class FbxEmbeddedClip : public testing::Test
{
  protected:
    void SetUp() override
    {
        m_Bytes.resize(kThreeStacks.size());
        std::memcpy(m_Bytes.data(), kThreeStacks.data(), m_Bytes.size());
    }
    void TearDown() override { ClipStore::Instance().ClearForTest(); }

    GameEngine::Vector<GameEngine::uint8> m_Bytes;
};

} // namespace

TEST_F(FbxEmbeddedClip, AModelLoadParsesItsFileOnceForAllClips)
{
    GameEngine::ModelAsset asset(GameEngine::GUID::Generate(), "three_clips.fbx");

    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines);
        Logger::Log::Info("capture live");
        ASSERT_TRUE(GameEngine::ModelAssetFbxTestAccess::Load(asset, m_Bytes, GameEngine::FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    ASSERT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "capture live"), 1u) << "the log capture saw nothing";
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, kClipParseLine), 1u)
        << "the clips of one model load parsed the file more than once";
}

// The Animation window opens an FBX file as a clip and lists the file's takes from these names.
TEST_F(FbxEmbeddedClip, AClipOpenedFromTheFileNamesEachTake)
{
    const std::filesystem::path path = std::filesystem::temp_directory_path() /
                                       ("ge_fbx_take_names_" + GameEngine::GUID::Generate().ToString() + ".fbx");
    std::ofstream(path, std::ios::binary).write(kThreeStacks.data(), static_cast<std::streamsize>(kThreeStacks.size()));
    GameEngine::Animation::AnimationClip clip(GameEngine::GUID::Null(), path);
    clip.SetSelectedAnimationIndex(1);

    const bool loaded = clip.Load();
    std::filesystem::remove(path);

    ASSERT_TRUE(loaded);
    EXPECT_EQ(clip.EnumerateAnimationNames(), (std::vector<std::string>{"One", "Two", "Three"}));
    EXPECT_EQ(clip.GetSelectedAnimationIndex(), 1u);
}

TEST_F(FbxEmbeddedClip, ANullEntryRefusesTheCallWithAnError)
{
    const auto clip = std::make_shared<GameEngine::Animation::AnimationClip>(GameEngine::GUID::Generate(),
                                                                             "three_clips.fbx");
    const std::vector<std::shared_ptr<GameEngine::Animation::AnimationClip>> clips = {clip, nullptr};

    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines);
        GameEngine::Animation::AnimationClip::LoadFbxClipsFromData(m_Bytes, clips);
        Logger::Log::Flush();
    }
    EXPECT_NE(clip->GetState(), GameEngine::AssetState::Loaded);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "an entry is null"), 1u);
}

// The quad "Face" splits into two triangles that share two corners: the vertex dedup keeps four vertices.
TEST_F(FbxEmbeddedClip, TheQuadKeepsOneVertexForEachCorner)
{
    GameEngine::ModelAsset asset(GameEngine::GUID::Generate(), "three_clips.fbx");
    ASSERT_TRUE(GameEngine::ModelAssetFbxTestAccess::Load(asset, m_Bytes, GameEngine::FbxLoaderOptions{}));
    ASSERT_EQ(asset.GetMeshCount(), 1u);
    EXPECT_EQ(asset.GetMesh(0).Vertices.size(), 4u);
    EXPECT_EQ(asset.GetMesh(0).Indices.size(), 6u);
}

// Stack k: duration k seconds, last key 10 * k centimeters along +X, which the default X mirror
// imports as -0.1 * k meters.
TEST_F(FbxEmbeddedClip, EachClipHoldsTheKeysOfItsOwnStack)
{
    const GameEngine::GUID modelGuid = GameEngine::GUID::Generate();
    GameEngine::ModelAsset asset(modelGuid, "three_clips.fbx");
    ASSERT_TRUE(GameEngine::ModelAssetFbxTestAccess::Load(asset, m_Bytes, GameEngine::FbxLoaderOptions{}));

    for (GameEngine::uint32 stack = 0; stack < kStackCount; ++stack)
    {
        const auto clip = LoadedClip(modelGuid, stack);
        ASSERT_NE(clip, nullptr) << "stack " << stack << " registered no clip";
        const float seconds = static_cast<float>(stack + 1);
        EXPECT_NEAR(clip->GetDuration(), seconds, kTolerance) << "stack " << stack;
        const AnimChannel* translation = FindChannel(clip->GetChannels(), "Mover", AnimPath::Translation);
        ASSERT_NE(translation, nullptr) << "stack " << stack;
        EXPECT_NEAR(translation->keys.back().translation[0], -0.1f * seconds, kTolerance) << "stack " << stack;
    }
}

// Stack k: the bone "Hip" ends at 0.05 * k meters along +Y and "Knee" at 0.02 * k; the blend channel
// "Smile" ends at the weight of kSmileWeights and is absent from the stack that does not key it.
TEST_F(FbxEmbeddedClip, EachClipHoldsTheBoneAndBlendKeysOfItsOwnStack)
{
    const GameEngine::GUID modelGuid = GameEngine::GUID::Generate();
    GameEngine::ModelAsset asset(modelGuid, "three_clips.fbx");
    ASSERT_TRUE(GameEngine::ModelAssetFbxTestAccess::Load(asset, m_Bytes, GameEngine::FbxLoaderOptions{}));

    for (GameEngine::uint32 stack = 0; stack < kStackCount; ++stack)
    {
        const auto clip = LoadedClip(modelGuid, stack);
        ASSERT_NE(clip, nullptr) << "stack " << stack << " registered no clip";
        const float seconds = static_cast<float>(stack + 1);

        const AnimChannel* hip = FindChannel(clip->GetChannels(), "Hip", AnimPath::Translation);
        ASSERT_NE(hip, nullptr) << "stack " << stack;
        EXPECT_NEAR(hip->keys.back().time, seconds, kTolerance) << "stack " << stack;
        EXPECT_NEAR(hip->keys.back().translation[1], 0.05f * seconds, kTolerance) << "stack " << stack;

        const AnimChannel* knee = FindChannel(clip->GetChannels(), "Knee", AnimPath::Translation);
        ASSERT_NE(knee, nullptr) << "stack " << stack;
        EXPECT_NEAR(knee->keys.back().translation[1], 0.02f * seconds, kTolerance) << "stack " << stack;

        const AnimChannel* smile = FindChannel(clip->GetChannels(), "Smile", AnimPath::MorphWeight);
        if (kSmileWeights[stack] < 0.0f)
        {
            EXPECT_EQ(smile, nullptr) << "stack " << stack << " holds a blend channel that it does not key";
            continue;
        }
        ASSERT_NE(smile, nullptr) << "stack " << stack;
        EXPECT_NEAR(smile->keys.back().time, seconds, kTolerance) << "stack " << stack;
        EXPECT_NEAR(smile->keys.back().translation[0], kSmileWeights[stack], kTolerance) << "stack " << stack;
    }
}

namespace
{

// A quad "Face" with three blend channels and no animation: "Full" at DeformPercent 100, "Half" at 50 and
// "Past" at 1e41, which is a finite double but not a finite float. Each moves vertex 2 by 10 cm along +Z.
constexpr std::string_view kBlendDefaults = R"(; FBX 7.5.0 project file
FBXHeaderExtension:  {
	FBXHeaderVersion: 1003
	FBXVersion: 7500
}
Objects:  {
	Geometry: 4000, "Geometry::Face", "Mesh" {
		Vertices: *12 { a: 0,0,0,10,0,0,10,10,0,0,10,0 }
		PolygonVertexIndex: *4 { a: 0,1,2,-4 }
		GeometryVersion: 124
	}
	Model: 4001, "Model::Face", "Mesh" {
		Version: 232
	}
	Deformer: 4003, "Deformer::Morpher", "BlendShape" {
		Version: 100
	}
	Geometry: 4010, "Geometry::Full", "Shape" {
		Version: 100
		Indexes: *1 { a: 2 }
		Vertices: *3 { a: 0,0,10 }
	}
	Deformer: 4011, "SubDeformer::Full", "BlendShapeChannel" {
		Version: 100
		DeformPercent: 100
		FullWeights: *1 { a: 100 }
	}
	Geometry: 4020, "Geometry::Half", "Shape" {
		Version: 100
		Indexes: *1 { a: 2 }
		Vertices: *3 { a: 0,0,10 }
	}
	Deformer: 4021, "SubDeformer::Half", "BlendShapeChannel" {
		Version: 100
		DeformPercent: 50
		FullWeights: *1 { a: 100 }
	}
	Geometry: 4030, "Geometry::Past", "Shape" {
		Version: 100
		Indexes: *1 { a: 2 }
		Vertices: *3 { a: 0,0,10 }
	}
	Deformer: 4031, "SubDeformer::Past", "BlendShapeChannel" {
		Version: 100
		DeformPercent: 1e41
		FullWeights: *1 { a: 100 }
	}
}
Connections:  {
	C: "OO",4001,0
	C: "OO",4000,4001
	C: "OO",4003,4000
	C: "OO",4011,4003
	C: "OO",4010,4011
	C: "OO",4021,4003
	C: "OO",4020,4021
	C: "OO",4031,4003
	C: "OO",4030,4031
}
)";

} // namespace

// The default weight of a blend shape is its DeformPercent as a fraction; one that is not a finite float imports
// as 0 with one warning that names the mesh and the shape.
TEST(FbxBlendDefaults, AShapeAtItsPercentImportsAtThatFraction)
{
    GameEngine::Vector<GameEngine::uint8> bytes(kBlendDefaults.size());
    std::memcpy(bytes.data(), kBlendDefaults.data(), bytes.size());
    GameEngine::ModelAsset asset(GameEngine::GUID::Generate(), "blend_defaults.fbx");
    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines);
        Logger::Log::Info("capture live");
        ASSERT_TRUE(GameEngine::ModelAssetFbxTestAccess::Load(asset, bytes, GameEngine::FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    ASSERT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "capture live"), 1u) << "the log capture saw nothing";
    ASSERT_EQ(asset.GetMeshCount(), 1u);
    const GameEngine::Mesh& mesh = asset.GetMesh(0);
    ASSERT_EQ(mesh.MorphTargets.size(), 3u);
    EXPECT_EQ(mesh.MorphTargets[0].Name, "Full");
    EXPECT_EQ(mesh.MorphTargets[1].Name, "Half");
    EXPECT_EQ(mesh.MorphTargets[2].Name, "Past");
    EXPECT_EQ(mesh.MorphTargetDefaultWeights, (GameEngine::Vector<float>{1.0f, 0.5f, 0.0f}));
    ASSERT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "not a finite number"), 1u);
    const std::string warning = GameEngine::TestLog::FirstLineContaining(lines, "not a finite number");
    EXPECT_NE(warning.find("mesh 'Face' gives 1 blend shape"), std::string::npos) << warning;
    EXPECT_NE(warning.find("The first: 'Past'"), std::string::npos) << warning;
}

namespace
{

// Two quads, "Face" and "Brow", each with one blend channel that names neither itself nor its shape. One stack
// keys the channel of "Face" to 50 percent and the channel of "Brow" to 80 percent.
constexpr std::string_view kTwoMeshesWithUnnamedShapes = R"(; FBX 7.5.0 project file
FBXHeaderExtension:  {
	FBXHeaderVersion: 1003
	FBXVersion: 7500
}
GlobalSettings:  {
	Version: 1000
	Properties70:  {
		P: "TimeMode", "enum", "", "",6
	}
}
Objects:  {
	Geometry: 4000, "Geometry::Face", "Mesh" {
		Vertices: *12 { a: 0,0,0,10,0,0,10,10,0,0,10,0 }
		PolygonVertexIndex: *4 { a: 0,1,2,-4 }
		GeometryVersion: 124
	}
	Model: 4001, "Model::Face", "Mesh" {
		Version: 232
	}
	Geometry: 4002, "Geometry::", "Shape" {
		Version: 100
		Indexes: *1 { a: 2 }
		Vertices: *3 { a: 0,0,10 }
	}
	Deformer: 4003, "Deformer::", "BlendShape" {
		Version: 100
	}
	Deformer: 4004, "SubDeformer::", "BlendShapeChannel" {
		Version: 100
		DeformPercent: 0
		FullWeights: *1 { a: 100 }
		Properties70:  {
			P: "DeformPercent", "Number", "", "A",0
		}
	}
	Geometry: 4010, "Geometry::Brow", "Mesh" {
		Vertices: *12 { a: 0,20,0,10,20,0,10,30,0,0,30,0 }
		PolygonVertexIndex: *4 { a: 0,1,2,-4 }
		GeometryVersion: 124
	}
	Model: 4011, "Model::Brow", "Mesh" {
		Version: 232
	}
	Geometry: 4012, "Geometry::", "Shape" {
		Version: 100
		Indexes: *1 { a: 2 }
		Vertices: *3 { a: 0,0,10 }
	}
	Deformer: 4013, "Deformer::", "BlendShape" {
		Version: 100
	}
	Deformer: 4014, "SubDeformer::", "BlendShapeChannel" {
		Version: 100
		DeformPercent: 0
		FullWeights: *1 { a: 100 }
		Properties70:  {
			P: "DeformPercent", "Number", "", "A",0
		}
	}
	AnimationStack: 3100, "AnimStack::Take", "" {
		Properties70:  {
			P: "LocalStart", "KTime", "Time", "",0
			P: "LocalStop", "KTime", "Time", "",46186158000
			P: "ReferenceStart", "KTime", "Time", "",0
			P: "ReferenceStop", "KTime", "Time", "",46186158000
		}
	}
	AnimationLayer: 3101, "AnimLayer::Take", "" {
	}
	AnimationCurveNode: 3102, "AnimCurveNode::DeformPercent", "" {
		Properties70:  {
			P: "d|DeformPercent", "Number", "", "A",0
		}
	}
	AnimationCurve: 3103, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *2 { a: 0,46186158000 }
		KeyValueFloat: *2 { a: 0,50 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 2 }
	}
	AnimationCurveNode: 3104, "AnimCurveNode::DeformPercent", "" {
		Properties70:  {
			P: "d|DeformPercent", "Number", "", "A",0
		}
	}
	AnimationCurve: 3105, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *2 { a: 0,46186158000 }
		KeyValueFloat: *2 { a: 0,80 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 2 }
	}
}
Connections:  {
	C: "OO",4001,0
	C: "OO",4000,4001
	C: "OO",4003,4000
	C: "OO",4004,4003
	C: "OO",4002,4004
	C: "OO",4011,0
	C: "OO",4010,4011
	C: "OO",4013,4010
	C: "OO",4014,4013
	C: "OO",4012,4014
	C: "OO",3101,3100
	C: "OO",3102,3101
	C: "OP",3102,4004, "DeformPercent"
	C: "OP",3103,3102, "d|DeformPercent"
	C: "OO",3104,3101
	C: "OP",3104,4014, "DeformPercent"
	C: "OP",3105,3104, "d|DeformPercent"
}
)";

} // namespace

// A take of a face can hold its last pose: it has its last key at 1 s and ends at 2 s. Its editable copy keeps that time in its
// file and after an undo, and it loops at that end. A take with bones has a key at its end, in each part that does not move.
TEST(FbxBlendCurves, AnEditableCopyKeepsTheTimeThatHoldsTheLastPose)
{
    std::string text(kTwoMeshesWithUnnamedShapes);
    constexpr std::string_view kOneSecond = "46186158000"; // its first place is the LocalStop
    text.replace(text.find(kOneSecond), kOneSecond.size(), "92372316000");
    const GameEngine::TestUtils::ScopedTempDir dir{GameEngine::TestUtils::MakeUniqueTempDirectory("held_last_pose")};
    const std::filesystem::path model = dir.Path() / "Wave.fbx";
    const std::filesystem::path path = dir.Path() / "Wave.anim";
    std::ofstream(model, std::ios::binary) << text;
    GameEngine::Animation::AnimationClip take(GameEngine::GUID::Null(), model);
    ASSERT_TRUE(take.Load());
    ASSERT_NEAR(take.GetDuration(), 2.0f, kTolerance);
    ASSERT_EQ(take.GetChannels().size(), 2u);
    for (const AnimChannel& channel : take.GetChannels())
        ASSERT_NEAR(channel.keys.back().time, 1.0f, kTolerance) << "the take holds no pose";

    GameEngine::Animation::AnimationClip copy(GameEngine::GUID::Generate(), path);
    copy.CopyFrom(take);
    ASSERT_TRUE(copy.SaveToPath(path));
    GameEngine::Vector<GameEngine::uint8> undoStep;
    ASSERT_TRUE(copy.SaveToData(undoStep));
    ASSERT_TRUE(copy.RestoreFromData(undoStep));
    EXPECT_NEAR(copy.GetDuration(), 2.0f, kTolerance) << "an undo made the clip shorter";

    const auto opened = std::make_shared<GameEngine::Animation::AnimationClip>(GameEngine::GUID::Generate(), path);
    ASSERT_TRUE(opened->Load());
    EXPECT_NEAR(opened->GetDuration(), 2.0f, kTolerance) << "the saved copy is shorter";
    GameEngine::Animation::ClipPlayerNode player;
    player.SetClip(opened);
    GameEngine::Animation::EvaluationContext context;
    context.DeltaTime = 1.5f;
    GameEngine::Animation::AnimationPose pose;
    player.Evaluate(context, pose);
    EXPECT_NEAR(player.GetTime(), 1.5f, kTolerance) << "it began again before its end";
}

// A blend shape that has no name of its own is named by its place among the shapes of its mesh, the same in the
// model and in its clip, so the clip moves the shape of each mesh.
TEST_F(FbxEmbeddedClip, AnUnnamedShapeHasTheSameNameInTheModelAndInTheClip)
{
    GameEngine::Vector<GameEngine::uint8> bytes(kTwoMeshesWithUnnamedShapes.size());
    std::memcpy(bytes.data(), kTwoMeshesWithUnnamedShapes.data(), bytes.size());
    const GameEngine::GUID modelGuid = GameEngine::GUID::Generate();
    GameEngine::ModelAsset asset(modelGuid, "two_unnamed_shapes.fbx");
    ASSERT_TRUE(GameEngine::ModelAssetFbxTestAccess::Load(asset, bytes, GameEngine::FbxLoaderOptions{}));
    ASSERT_EQ(asset.GetMeshCount(), 2u);
    for (GameEngine::uint32 meshIndex = 0; meshIndex < 2u; ++meshIndex)
    {
        const GameEngine::Mesh& mesh = asset.GetMesh(meshIndex);
        ASSERT_EQ(mesh.MorphTargets.size(), 1u) << "mesh " << meshIndex;
        EXPECT_EQ(mesh.MorphTargets[0].Name, "morph_0") << "mesh " << meshIndex;
    }

    const auto clip = LoadedClip(modelGuid, 0);
    ASSERT_NE(clip, nullptr);
    std::vector<std::string> keyedNodes;
    for (const AnimChannel& channel : clip->GetChannels())
    {
        if (channel.path != AnimPath::MorphWeight)
            continue;
        keyedNodes.push_back(channel.nodeName);
        EXPECT_EQ(channel.targetName, "morph_0") << "the shape of '" << channel.nodeName << "'";
    }
    std::sort(keyedNodes.begin(), keyedNodes.end());
    EXPECT_EQ(keyedNodes, (std::vector<std::string>{"Brow", "Face"}));
}

namespace
{

// A quad "Face" with `shapeCount` blend channels "Shape<i>", each moving vertex 2 by 10 cm along +Z. Channel
// `setShape` has DeformPercent `percent`, every other channel 0.
std::string FaceWithBlendShapes(size_t shapeCount, size_t setShape, int percent)
{
    std::string objects;
    std::string connections;
    for (size_t shape = 0; shape < shapeCount; ++shape)
    {
        const size_t geometryId = 5000u + 2u * shape;
        const size_t channelId = geometryId + 1u;
        objects += std::format("\tGeometry: {0}, \"Geometry::Shape{1}\", \"Shape\" {{\n\t\tVersion: 100\n"
                               "\t\tIndexes: *1 {{ a: 2 }}\n\t\tVertices: *3 {{ a: 0,0,10 }}\n\t}}\n"
                               "\tDeformer: {2}, \"SubDeformer::Shape{1}\", \"BlendShapeChannel\" {{\n"
                               "\t\tVersion: 100\n\t\tDeformPercent: {3}\n\t\tFullWeights: *1 {{ a: 100 }}\n\t}}\n",
                               geometryId, shape, channelId, shape == setShape ? percent : 0);
        connections += std::format("\tC: \"OO\",{0},4003\n\tC: \"OO\",{1},{0}\n", channelId, geometryId);
    }
    return std::format(R"(; FBX 7.5.0 project file
FBXHeaderExtension:  {{
	FBXHeaderVersion: 1003
	FBXVersion: 7500
}}
Objects:  {{
	Geometry: 4000, "Geometry::Face", "Mesh" {{
		Vertices: *12 {{ a: 0,0,0,10,0,0,10,10,0,0,10,0 }}
		PolygonVertexIndex: *4 {{ a: 0,1,2,-4 }}
		GeometryVersion: 124
	}}
	Model: 4001, "Model::Face", "Mesh" {{
		Version: 232
	}}
	Deformer: 4003, "Deformer::Morpher", "BlendShape" {{
		Version: 100
	}}
{}}}
Connections:  {{
	C: "OO",4001,0
	C: "OO",4000,4001
	C: "OO",4003,4000
{}}}
)",
                       objects, connections);
}

// Loads `text` as the FBX file `name` with default options, capturing the engine's log into `lines` when given.
void LoadFbxText(GameEngine::ModelAsset& asset, const std::string& text, std::vector<std::string>* lines = nullptr)
{
    GameEngine::Vector<GameEngine::uint8> bytes(text.size());
    std::memcpy(bytes.data(), text.data(), bytes.size());
    std::optional<GameEngine::TestLog::ScopedEngineLogCapture> capture;
    if (lines)
        capture.emplace(lines);
    ASSERT_TRUE(GameEngine::ModelAssetFbxTestAccess::Load(asset, bytes, GameEngine::FbxLoaderOptions{}));
    Logger::Log::Flush();
}

} // namespace

// A shape past the ones an entity drives shows its default weight through the base shape, as the glTF import
// does: the import looks as the file sets it, the shape keeps a default of 0, and one warning names the file.
TEST(FbxBlendDefaults, ADefaultWeightPastTheDrivenShapesIsInTheBaseShape)
{
    constexpr size_t kPast = GameEngine::Components::MorphTargetWeights::kMaxWeights;
    constexpr size_t kShapes = kPast + 1u;
    GameEngine::ModelAsset plain(GameEngine::GUID::Generate(), "shapes_at_zero.fbx");
    LoadFbxText(plain, FaceWithBlendShapes(kShapes, kPast, 0));
    GameEngine::ModelAsset set(GameEngine::GUID::Generate(), "shape_past_the_driven.fbx");
    std::vector<std::string> lines;
    LoadFbxText(set, FaceWithBlendShapes(kShapes, kPast, 100), &lines);
    ASSERT_EQ(plain.GetMeshCount(), 1u);
    ASSERT_EQ(set.GetMeshCount(), 1u);
    const GameEngine::Mesh& base = plain.GetMesh(0);
    const GameEngine::Mesh& baked = set.GetMesh(0);
    ASSERT_EQ(baked.MorphTargets.size(), kShapes);
    EXPECT_EQ(baked.MorphTargetDefaultWeights[kPast], 0.0f);

    GameEngine::Vector<float> weights(kShapes, 0.0f);
    weights[kPast] = 1.0f;
    const GameEngine::Mesh shown = GameEngine::CreateMorphedMesh(base, weights.data(), weights.size());
    ASSERT_EQ(baked.Vertices.size(), shown.Vertices.size());
    bool moved = false;
    for (size_t vertex = 0; vertex < shown.Vertices.size(); ++vertex)
    {
        for (int axis = 0; axis < 3; ++axis)
        {
            EXPECT_NEAR(baked.Vertices[vertex].Position[axis], shown.Vertices[vertex].Position[axis], 1e-6f)
                << "vertex " << vertex << " axis " << axis;
            moved = moved || base.Vertices[vertex].Position[axis] != shown.Vertices[vertex].Position[axis];
        }
    }
    EXPECT_TRUE(moved) << "the shape moves no vertex: the test proves nothing";
    EXPECT_NE(GameEngine::ModelAssetFbxTestAccess::ParseOptionsHash(set),
              GameEngine::ModelAssetFbxTestAccess::ParseOptionsHash(plain));

    ASSERT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "1 mesh holds"), 1u);
    const std::string warning = GameEngine::TestLog::FirstLineContaining(lines, "1 mesh holds");
    EXPECT_NE(warning.find("FBX 'shape_past_the_driven.fbx'"), std::string::npos) << warning;
    EXPECT_NE(warning.find("The first of them: 'Shape64'"), std::string::npos) << warning;
}
