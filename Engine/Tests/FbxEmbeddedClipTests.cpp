// The embedded clips of an FBX model as its load reads them: one parse of the file serves every clip,
// and each clip holds the keys of its own animation stack.

#include <gtest/gtest.h>

#include "Animation/AnimationClip.h"
#include "AssetCore/GUID.h"
#include "Assets/FbxLoaderOptions.h"
#include "Assets/ModelAsset.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "EngineLogCapture.h"
#include "ModelAssetFbxTestAccess.h"

#include <cstring>
#include <memory>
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
